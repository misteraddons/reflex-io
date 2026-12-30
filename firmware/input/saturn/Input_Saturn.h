#pragma once

#include "saturnlib_features.h"

#include "../base/RZInputModule.h"
#include "input_saturn_runtime_state.h"
#include "m30_identity_latch.h"
#include "megadrive_pce_alias.h"
#include "saturnlib_transport.h"
#include "saturn_mouse_reader.h"
#include "xe1ap_reader.h"

typedef struct {
  uint8_t d0;
  uint8_t d1;
  uint8_t d2;
  uint8_t d3;
  uint8_t th;
  uint8_t tr;
  uint8_t tl;
} input_saturn_config_t;

const input_saturn_config_t input_saturn_config[] = {
  { .d0 = HDMI_1_01, .d1 = HDMI_1_02, .d2 = HDMI_1_03, .d3 = HDMI_1_04, .th = HDMI_1_06, .tr = HDMI_1_07, .tl = HDMI_1_05 },
  { .d0 = HDMI_2_01, .d1 = HDMI_2_02, .d2 = HDMI_2_03, .d3 = HDMI_2_04, .th = HDMI_2_06, .tr = HDMI_2_07, .tl = HDMI_2_05 },
};

class RZInputSaturn : public RZInputModule {
  private:
    static const uint8_t input_ports { sizeof(input_saturn_config) / sizeof(input_saturn_config_t) };
    static constexpr uint32_t MEGADRIVE_CONNECTED_POLL_INTERVAL_US = 2500;
    static constexpr uint32_t MEGADRIVE_MIN_TH_HIGH_US = 2100;
    // Wireless Saturn receivers need recovery time between complete bus transactions.
    static constexpr uint32_t SATURN_CONNECTED_POLL_INTERVAL_US = 1000;
    SaturnPort* saturn[input_ports] = {};
    SaturnController saturn_mouse[input_ports] = {};
    bool saturn_mouse_active[input_ports] = {};
    int16_t saturn_mouse_dx[input_ports] = {}, saturn_mouse_dy[input_ports] = {};
    xe1ap::PortState xe1ap_port[input_ports] = {};
    uint8_t portSlotCapacity[input_ports] = {};
    uint8_t lastTapPorts[input_ports] = {};
    uint32_t tapLastSeenMs[input_ports] = {};
    bool tapLatchedFromAutoDetect[input_ports] = {};
    SatDeviceType_Enum dtype[MAX_USB_OUT] = {};
    SatDeviceType_Enum stableMegadriveType[MAX_USB_OUT] = {};
    MegadrivePceAliasTimer megadrivePceAlias[MAX_USB_OUT] = {};
    M30IdentityLatch m30Identity[MAX_USB_OUT] = {};
    uint32_t lastMegadriveTransactionFinishedUs = 0;
    uint32_t slotLastSeenMs[MAX_USB_OUT] = {};
    static const uint16_t SLOT_DISCONNECT_DEBOUNCE_MS = 120;
    static const uint16_t TAP_DISCONNECT_DEBOUNCE_MS = 1000;
    static const uint16_t HOTSWAP_RECENT_SLOT_GRACE_MS = 1500;

    bool usesSinglePhysicalPort() const;
    bool isMegadriveType(SatDeviceType_Enum type) const;
    bool recentControllerSlotPresent() const;
    void updateTapPresence(uint8_t port, uint8_t tap_ports, uint32_t now_ms);
    uint8_t refreshTapPresence(uint8_t port, uint8_t observed_tap_ports, uint32_t now_ms);
    void resetMegadriveTypeStability(uint8_t slot);
    SatDeviceType_Enum stabilizeMegadriveType(uint8_t slot, SatDeviceType_Enum detectedType);
    bool tryPollSaturnMouse(uint8_t port);
    bool serviceXe1ap(uint8_t port, uint8_t slot);
    void publishXe1ap(uint8_t port, uint8_t slot);
    void releaseXe1ap();

  public:
    RZInputSaturn();
    ~RZInputSaturn() override;

    uint8_t getInternalMode();
    const char* getUsbId() override;
    void configureBcdDeviceVersion() override;
    const char* getDescription() override;
    void setup() override;
    void setup2() override;
    bool poll() override;
    void setPhysicalPortMask(uint8_t mask) override;
    bool hasPhysicalConnectionForHotSwap() const override;
    const char* physicalConnectionDisplayName() const override;
};
