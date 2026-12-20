#pragma once

#include <stddef.h>
#include <stdint.h>

enum AdaptPortalRpcOperation : uint8_t {
  ADAPT_PORTAL_RPC_SET_REPORT = 1,
  ADAPT_PORTAL_RPC_GET_REPORT = 2,
};

using AdaptPortalRpcHandler = bool (*)(
    AdaptPortalRpcOperation operation,
    uint8_t reportId,
    const uint8_t* request,
    size_t requestLength,
    uint8_t* response,
    size_t* responseLength,
    uint32_t timeoutMs);

struct AdaptPortalStatus {
  bool active;
  bool wifi_configured;
  bool provisioning;
  bool station_connected;
  bool candidate_connecting;
  bool provisioning_error;
  uint16_t provisioning_error_reason;
  char ssid[33];
  char hostname[33];
  uint8_t display_token[6];
  uint8_t station_ip[4];
  uint32_t requests;
  uint32_t rpc_successes;
  uint32_t rpc_failures;
  uint32_t started_at_ms;
  uint32_t last_activity_ms;
};

void adaptPortalInit(AdaptPortalRpcHandler rpcHandler);
bool adaptPortalStart();
bool adaptPortalBeginProvisioning();
// Queue credentials through the normal candidate validation/commit state
// machine without starting the captive AP. This is the non-HTTP entry point
// used by trusted local management transports.
bool adaptPortalSubmitCredentials(const char* ssid, const char* password);
bool adaptPortalForgetWifi();
void adaptPortalStop();
// RP2040 recovery without the session code (rules in adapt_portal_policy.h;
// builds with ADAPT_ESP32_RP2040_UPDATE). Start opens home-network Web
// Config marked as a recovery portal; it never starts the setup hotspot or
// takes over a running session. The coordinator sets every loop whether
// requests without a session may change anything; End turns the session
// back into an ordinary one.
bool adaptPortalStartRecovery();
void adaptPortalSetRecoveryWritable(bool writable);
bool adaptPortalRecoveryOpen();
void adaptPortalEndRecovery();
void adaptPortalService(bool bluetoothActive, bool bluetoothTransitionBusy,
                        bool bluetoothOutputExclusive);
bool adaptPortalActive();
AdaptPortalStatus adaptPortalStatus();
uint32_t adaptPortalUptimeMs();

#if ADAPT_ESP32_TEST_HOOKS
// Test images only (gate row U4, HW-09): true while POST
// /api/v1/test/spi-stall holds the RP2040's SPI link silent.
bool adaptTestSpiStallActive();
#endif
