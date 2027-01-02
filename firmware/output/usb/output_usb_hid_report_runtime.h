#pragma once

// Internal HID get/set report handlers for the USB device output stack.
// This stays header-only so it can reuse the existing output report state,
// auth helpers, and autodetect hooks that still live in out_usb.h.

#include "../auth/auth_status.h"
#include "../auth/ps_auth_dongle_runtime.h"
#include "output_usb_product_association.h"
#if defined(ADAPT_FEATURE_HOST_CAPTURE)
#include "../../features/host_capture/host_capture.h"
#endif
inline uint8_t stadiaRumbleMagnitudeToU8(uint16_t magnitude) {
  if (magnitude == 0) {
    return 0;
  }
  if (magnitude >= 65534u) {
    return 255u;
  }
  const uint8_t scaled =
      (uint8_t)(((uint32_t)magnitude * 255u + 32767u) / 65534u);
  return scaled == 0 ? 1 : scaled;
}


uint16_t hid_device_get_report_callback(uint8_t itf, uint8_t report_id, hid_report_type_t report_type, uint8_t* buffer, uint16_t reqlen) {
  // Debug tracking
  webhid_get_report_count++;
  webhid_last_report_id = report_id;
  webhid_last_report_type = (uint8_t)report_type;

#if defined(ADAPT_FEATURE_NATIVE_PS3_OUTPUT)
  if (ps3NativeRuntimeActive()) {
    if (itf != 0) return 0;
    const uint16_t length = ps3_native_usb.getReport(
        report_id, report_type, buffer, reqlen, ps3_data);
    // TinyUSB counts a prepended nonzero report ID before calling us. Cancel
    // that byte to stall unsupported normal requests, including EE/WebHID.
    return length != 0 || report_id == 0 || reqlen <= 1
        ? length : (uint16_t)-1;
  }
#endif

  uint16_t autodetect_response = 0;
  if (handle_output_autodetect_hid_get_report(report_id, report_type, buffer, reqlen, &autodetect_response)) {
    return autodetect_response;
  }

  const outputMode_t effectiveOutputMode = get_effective_output_mode();
  switch (effectiveOutputMode) {
    case OUTPUT_PS4:
      if (report_type == HID_REPORT_TYPE_FEATURE) {
        bool useStoredPs4Keys = ps4OutputAllowsStoredKeys() && ps4Auth.isReady();
#if defined(ADAPT_FEATURE_PS4_ARCADE_SIDECAR)
        if (useStoredPs4Keys && ps_auth_dongle_arcade_session()) useStoredPs4Keys = false;
#endif
        // The donor-only benchmark holds the gamepad definition constant.
        if (!useStoredPs4Keys && (ps4OutputAllowsStoredKeys() || report_id != 0x03)) {
          const uint16_t dongleResponse =
            ps_auth_dongle_handle_get_report(report_id, buffer, reqlen);
          if (dongleResponse != 0) {
            return dongleResponse;
          }
        }
        switch (report_id) {
          case 0x03: {
            memset(buffer, 0, reqlen);
            memcpy(buffer, ps4_gamepad_definition_report,
                   min(reqlen,
                       (uint16_t)sizeof(ps4_gamepad_definition_report)));
            return reqlen;
          }
          case 0xF0:
            memset(buffer, 0, reqlen);
            return reqlen;
          case 0xF1:
            return useStoredPs4Keys ? ps4Auth.getAuthPage(buffer, reqlen) : 0;
          case 0xF2:
            return useStoredPs4Keys ? ps4Auth.getSigningState(buffer, reqlen) : 0;
          case 0xF3:
            return useStoredPs4Keys ? ps4Auth.getResetConfig(buffer, reqlen) : 0;
        }
      }
      break;

    #ifdef ENABLE_OUTPUT_PS5
    case OUTPUT_PS5:
      if (report_type == HID_REPORT_TYPE_FEATURE) {
        return ps_auth_dongle_handle_get_report(report_id, buffer, reqlen);
      }
      break;
    #endif

    case OUTPUT_SWITCHPRO:
      break;

    case OUTPUT_PANTHERLORD:
      break;

    case OUTPUT_GCWIIU:
      break;

    case OUTPUT_MDMINI:
      break;

    default:
      break;
  }
  return 0;
}

void hid_device_set_report_callback(uint8_t itf, uint8_t report_id, hid_report_type_t report_type, uint8_t const *buffer, uint16_t bufsize) {
#if defined(ADAPT_FEATURE_HOST_CAPTURE)
  hostCaptureHidReport(itf, report_id, (uint8_t)report_type, buffer, bufsize);
#endif
#if defined(ADAPT_FEATURE_NATIVE_PS3_OUTPUT)
  if (ps3NativeRuntimeActive()) {
    if (itf != 0) return;
    ps3_native_usb.setHostAddress(report_id, report_type, buffer, bufsize);
    uint8_t large = 0, small = 0, largeDuration = 0, smallDuration = 0;
    if (report_type == HID_REPORT_TYPE_OUTPUT &&
        ps3_native_usb.output(report_id, buffer, bufsize, large, small,
                              &largeDuration, &smallDuration)) {
      rumble_callback(0, large, small);
      rumbleRuntimeSetHostFeedbackDurations(
          0, Ps3NativeUsbState::rumbleDurationMs(largeDuration),
          Ps3NativeUsbState::rumbleDurationMs(smallDuration));
    }
    // Native EF/EE are DS3 requests, never management writes or AUTO signals.
    return;
  }
#endif

  // Capture before AUTO handles and returns from the same feature report.
  productCaptureSonyUsbAssociationSetReport(
      report_id, report_type, buffer, bufsize,
      get_effective_output_mode(), can_run_usb_detection());
  if (handle_output_autodetect_hid_set_report(report_id, report_type, buffer, bufsize)) {
    return;
  }

  switch (get_effective_output_mode()) {
    case OUTPUT_HID:
    case OUTPUT_MISTER:
      if (report_type == HID_REPORT_TYPE_OUTPUT) {
        const uint8_t sourcePort = output_usb_source_port_for_hid_interface(itf);
        const uint8_t* rumblePayload = nullptr;
        uint16_t rumblePayloadSize = 0;
        if (report_id == 5) {
          rumblePayload = buffer;
          rumblePayloadSize = bufsize;
          // Some HID transports retain the report ID in the payload even
          // though TinyUSB also supplies it separately.
          if (rumblePayloadSize >= 5 && rumblePayload[0] == 5) {
            rumblePayload++;
            rumblePayloadSize--;
          }
        } else if (report_id == 0 && bufsize >= 1 && buffer[0] == 5) {
          // Interrupt OUT endpoints do not provide a separate report ID.
          // The first payload byte is the report ID instead.
          rumblePayload = buffer + 1;
          rumblePayloadSize = bufsize - 1;
        }
        if (rumblePayload != nullptr && rumblePayloadSize >= 4) {
          const uint16_t strong = (uint16_t)rumblePayload[0] |
                                  ((uint16_t)rumblePayload[1] << 8);
          const uint16_t weak = (uint16_t)rumblePayload[2] |
                                ((uint16_t)rumblePayload[3] << 8);
          rumble_callback(sourcePort,
                          stadiaRumbleMagnitudeToU8(strong),
                          stadiaRumbleMagnitudeToU8(weak));
        }
      }
      break;
    case OUTPUT_MISTER_PADDLE:
    case OUTPUT_MISTER_SPINNER:
    case OUTPUT_ROTARY_MOUSE:
    case OUTPUT_REMOTE:
    case OUTPUT_KEYBOARD:
      // These descriptor variants retain Stadia output report 5 so MiSTer's
      // Stadia driver completes probe. These modes do not route generic
      // rumble; JogCon's configured force policy remains separate.
      break;
    case OUTPUT_PS4:
      if (report_type == HID_REPORT_TYPE_FEATURE && report_id == 0xF0) {
        bool useStoredPs4Keys = ps4OutputAllowsStoredKeys() && ps4Auth.isReady();
#if defined(ADAPT_FEATURE_PS4_ARCADE_SIDECAR)
        // The first SET can precede the host's definition read.
        if (ps_auth_dongle_arcade_session()) useStoredPs4Keys = false;
#endif
        if (useStoredPs4Keys) {
          ps4Auth.receiveNoncePage(buffer, bufsize);
        } else {
          ps_auth_dongle_handle_set_report(report_id, buffer, bufsize);
        }
      } else if (report_type == HID_REPORT_TYPE_OUTPUT && report_id == 0 &&
                 bufsize >= 6 && buffer[0] == 0x05) {
        rumble_callback(0, buffer[5], buffer[4]);
      } else if (report_type == HID_REPORT_TYPE_OUTPUT && report_id == 0x05 &&
                 bufsize >= 5) {
        // The same report as a control request arrives without its ID byte.
        rumble_callback(0, buffer[4], buffer[3]);
      }
      break;

    #ifdef ENABLE_OUTPUT_PS5
    case OUTPUT_PS5:
      if (report_type == HID_REPORT_TYPE_FEATURE) {
        ps_auth_dongle_handle_set_report(report_id, buffer, bufsize);
      }
      break;
    #endif

    case OUTPUT_SWITCHPRO:
      if (bufsize > 0) {
        requestControllerFrameDelivery(itf);
        hid_report_data_callback(itf, switchpro[itf]->switchCommon, report_id, (uint8_t *)buffer, bufsize);
      }
      break;

    case OUTPUT_PANTHERLORD:
      if (report_type == HID_REPORT_TYPE_OUTPUT && bufsize == 4) {
        uint8_t left = buffer[2];
        uint8_t right = buffer[3];
        rumble_callback(itf, left, right);
      }
      break;

    case OUTPUT_GCWIIU:
      if (report_type == HID_REPORT_TYPE_OUTPUT) {
        if ((report_id == 0 && bufsize >= 1 && buffer[0] == 0x13) || (report_id == 0x13)) {
          gcwiiu_initialized = true;
        }
        const uint8_t* rumbleData = nullptr;
        if (report_id == 0 && bufsize >= 5 && buffer[0] == 0x11) {
          rumbleData = &buffer[1];
        } else if (report_id == 0x11 && bufsize >= 4) {
          rumbleData = buffer;
        }
        if (rumbleData != nullptr) {
          rumble_callback(0, 0, rumbleData[0] ? 1 : 0);
          rumble_callback(1, 0, rumbleData[1] ? 1 : 0);
          rumble_callback(2, 0, rumbleData[2] ? 1 : 0);
          rumble_callback(3, 0, rumbleData[3] ? 1 : 0);
        }
      }
      break;

    default:
      break;
  }
}
