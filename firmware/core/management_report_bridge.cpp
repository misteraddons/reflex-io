#include "../product_config.h"

#include "management_report_bridge.h"

#if defined(ADAPT_OUTPUT_USB_DEVICE)
#include "../output/usb/webhid/webhid_report_dispatch.h"
#endif

bool adaptManagementSetReport(uint8_t reportId, const uint8_t* data,
                              uint16_t length) {
#if defined(ADAPT_OUTPUT_USB_DEVICE)
  webhid_set_report(reportId, data, length);
  return true;
#else
  (void)reportId;
  (void)data;
  (void)length;
  return false;
#endif
}

bool adaptManagementGetReport(uint8_t reportId, uint8_t* data,
                              uint16_t requestedLength,
                              uint16_t* responseLength) {
  if (responseLength == nullptr) {
    return false;
  }
#if defined(ADAPT_OUTPUT_USB_DEVICE)
  *responseLength = webhid_get_report(reportId, data, requestedLength);
  return true;
#else
  (void)reportId;
  (void)data;
  (void)requestedLength;
  *responseLength = 0;
  return false;
#endif
}
