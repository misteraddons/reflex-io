#include "adapt_portal.h"

#include <stdio.h>
#include <string.h>

#include "esp_coexist.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "adapt_checksum.h"
#include "adapt_nvs_scrub.h"
#include "../../bluedroid/main/adapt_portal_policy.h"

#ifndef ADAPT_ESP32_SELF_UPDATE
#define ADAPT_ESP32_SELF_UPDATE 0
#endif

#if ADAPT_ESP32_SELF_UPDATE
#include "adapt_esp32_update.h"
#endif

#ifndef ADAPT_ESP32_RP2040_UPDATE
#define ADAPT_ESP32_RP2040_UPDATE 0
#endif

#if ADAPT_ESP32_RP2040_UPDATE
#include "adapt_rp2040_update.h"
#include "adapt_link_health.h"
#include "adapt_rp2040_swd.h"
#endif

namespace {

constexpr const char* kTag = "adapt_portal";
constexpr const char* kPortalUrl = "http://10.77.0.1/";
constexpr const char* kWifiNamespace = "adapt_wifi";
constexpr const char* kWifiCredentialKey = "credentials";
constexpr uint32_t kRpcTimeoutMs = 1500;
constexpr size_t kReportSize = 63;
// A dead upload holds the portal's only HTTP task. One kHttpSocketWaitSeconds
// receive wait already outlasts a sender's retransmissions (Windows resets
// the connection within about 100 s without an ACK), so give up after the
// first; three retries held the portal for eight minutes (2026-11-13). A
// 10 s upload socket wait was tried instead and slowed healthy uploads.
constexpr uint8_t kUploadReceiveTimeoutLimit = 0;
constexpr uint32_t kHttpSocketWaitSeconds = 120;
// Wi-Fi setup sockets give up on a send or receive after this long; see
// configureHttpSocket.
constexpr uint32_t kSetupSocketWaitSeconds = 5;
constexpr size_t kEsp32UploadYieldBytes = 8192;
constexpr uint32_t kStationReconnectMs = 10000;
constexpr uint32_t kStationPollMs = 250;
constexpr uint32_t kCandidateTimeoutMs = 30000;
constexpr uint32_t kProvisioningHandoffMs = 5000;
constexpr uint16_t kWifiScanLimit = 20;
constexpr uint32_t kWifiScanTimeoutMs = 8000;
constexpr uint32_t kWifiScanAbortTimeoutMs = 1000;
constexpr uint32_t kWifiScanMinIntervalMs = 2000;
constexpr uint32_t kWifiApStartTimeoutMs = 2000;
constexpr uint32_t kWifiApStopTimeoutMs = 2000;
constexpr uint32_t kDnsReadyTimeoutMs = 1000;
constexpr uint32_t kLoginAttemptIntervalMs = 750;
constexpr uint8_t kLoginFailureLimit = 5;
constexpr uint32_t kWifiCredentialMagic = 0x46495752u;  // "RWIF"
constexpr uint8_t kWifiCredentialVersion = 1;
constexpr const char* kSessionCookieName = "adapt_session";
constexpr const char* kProvisioningCookieName = "adapt_setup";

struct __attribute__((packed)) WifiCredentialBlob {
  uint32_t magic;
  uint8_t version;
  uint8_t ssid_length;
  uint8_t password_length;
  uint8_t flags;
  char ssid[33];
  char password[64];
  uint32_t crc32;
};

struct PortalWifiNetwork {
  uint8_t ssid[33];
  int8_t rssi;
  uint8_t channel;
  wifi_auth_mode_t auth_mode;
};

struct ResponseCookieHeader {
  char value[128];
};

static_assert(sizeof(WifiCredentialBlob) == 109,
              "Unexpected Adapt Wi-Fi credential record size");

extern const uint8_t adaptHtmlGzipStart[] asm("adapt_html_gzip_start");
extern const uint8_t adaptHtmlGzipEnd[] asm("adapt_html_gzip_end");

AdaptPortalRpcHandler rpcHandler = nullptr;
httpd_handle_t server = nullptr;
SemaphoreHandle_t stateMutex = nullptr;
bool wifiInitialized = false;
esp_netif_t* wifiApNetif = nullptr;
esp_netif_t* wifiStaNetif = nullptr;
bool wifiStarted = false;
bool wifiApStarted = false;
uint32_t wifiApStartSequence = 0;
uint32_t wifiApStopSequence = 0;
bool wifiApStopPending = false;
uint32_t wifiApStopPendingSequence = 0;
wifi_mode_t activeWifiMode = WIFI_MODE_NULL;
bool savedCredentialsValid = false;
char savedSsid[33] = {};
char savedPassword[65] = {};
char candidateSsid[33] = {};
char candidatePassword[65] = {};
bool candidateStartRequested = false;
// A requested candidate waiting for memory, and when it began waiting.
bool candidateWaiting = false;
uint32_t candidateRequestedAtMs = 0;
bool headlessProvisioning = false;
uint32_t candidateStartedAtMs = 0;
uint32_t candidateConnectedAtMs = 0;
uint32_t lastStationConnectAttemptMs = 0;
bool stationConnectAttempted = false;
uint32_t lastStationPollMs = 0;
bool stationStartPending = false;
bool wifiSuspendedForBluetoothOutput = false;
bool wifiScanStartRequested = false;
bool wifiScanInProgress = false;
bool wifiScanDriverStarted = false;
bool wifiScanDonePending = false;
bool wifiScanAbortRequested = false;
bool wifiScanCompletionQuarantined = false;
uint32_t wifiScanGeneration = 0;
uint32_t wifiScanRequestedGeneration = 0;
uint32_t wifiScanActiveGeneration = 0;
uint32_t wifiScanDoneGeneration = 0;
esp_err_t wifiScanDoneResult = ESP_OK;
uint8_t wifiScanDoneId = 0;
bool wifiScanReady = false;
esp_err_t wifiScanError = ESP_OK;
uint32_t wifiScanStartedAtMs = 0;
uint32_t wifiScanAbortStartedAtMs = 0;
uint32_t lastWifiScanRequestMs = 0;
uint16_t wifiScanCount = 0;
PortalWifiNetwork wifiScanNetworks[kWifiScanLimit] = {};
wifi_ap_record_t wifiScanDriverRecords[kWifiScanLimit] = {};
PortalWifiNetwork wifiScanUniqueNetworks[kWifiScanLimit] = {};
uint16_t lastWifiDisconnectReason = 0;
uint16_t wifiDisconnectCount = 0;
esp_event_handler_instance_t wifiEventInstance = nullptr;
TaskHandle_t dnsTaskHandle = nullptr;
volatile bool dnsResponderRunning = false;
bool dnsResponderBound = false;
SemaphoreHandle_t dnsReadySemaphore = nullptr;
int lastCoexistencePreference = -1;
int lastWifiPowerSaveMode = -1;
uint8_t stationAccessCode[2] = {};
char stationSessionToken[33] = {};
char provisioningSessionToken[33] = {};
uint8_t stationLoginFailures = 0;
bool stationLoginLocked = false;
uint32_t stationLastLoginAttemptMs = 0;
// This home-LAN session was opened by adaptPortalStartRecovery(); requests
// without a session may read the RP2040 update and SWD status, and change
// them while recoveryWritable (adapt_portal_policy.h).
bool recoveryLatched = false;
bool recoveryWritable = false;
AdaptPortalStatus statusSnapshot{};

void lockState() {
  if (stateMutex != nullptr) {
    xSemaphoreTake(stateMutex, portMAX_DELAY);
  }
}

void unlockState() {
  if (stateMutex != nullptr) {
    xSemaphoreGive(stateMutex);
  }
}

uint32_t crc32(const uint8_t* data, size_t length) {
  return adapt_checksum::crc32IsoHdlc(data, length);
}

bool validCredentialLengths(size_t ssidLength, size_t passwordLength) {
  return ssidLength >= 1 && ssidLength <= 32 &&
         (passwordLength == 0 ||
          (passwordLength >= 8 && passwordLength <= 64));
}

bool validCredentialEncoding(const char* password, size_t passwordLength) {
  if (passwordLength != 64) return true;
  for (size_t index = 0; index < passwordLength; ++index) {
    const char value = password[index];
    if (!((value >= '0' && value <= '9') ||
          (value >= 'a' && value <= 'f') ||
          (value >= 'A' && value <= 'F'))) {
      return false;
    }
  }
  return true;
}

const char* wifiAuthName(wifi_auth_mode_t authMode) {
  switch (authMode) {
    case WIFI_AUTH_OPEN: return "Open";
    case WIFI_AUTH_WEP: return "WEP";
    case WIFI_AUTH_WPA_PSK: return "WPA";
    case WIFI_AUTH_WPA2_PSK: return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK: return "WPA/WPA2";
    case WIFI_AUTH_ENTERPRISE: return "Enterprise";
    case WIFI_AUTH_WPA3_PSK: return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2/WPA3";
    case WIFI_AUTH_WAPI_PSK: return "WAPI";
    case WIFI_AUTH_OWE: return "OWE";
    case WIFI_AUTH_WPA3_ENT_192: return "WPA3-Enterprise";
    case WIFI_AUTH_WPA3_EXT_PSK: return "WPA3";
    case WIFI_AUTH_WPA3_EXT_PSK_MIXED_MODE: return "WPA2/WPA3";
    case WIFI_AUTH_DPP: return "DPP";
    case WIFI_AUTH_WPA3_ENTERPRISE: return "WPA3-Enterprise";
    case WIFI_AUTH_WPA2_WPA3_ENTERPRISE: return "WPA2/WPA3-Enterprise";
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 0)
    case WIFI_AUTH_WPA_ENTERPRISE: return "WPA-Enterprise";
#endif
    default: return "Unknown";
  }
}

bool wifiAuthSupported(wifi_auth_mode_t authMode) {
  switch (authMode) {
    case WIFI_AUTH_OPEN:
    case WIFI_AUTH_WPA2_PSK:
    case WIFI_AUTH_WPA_WPA2_PSK:
    case WIFI_AUTH_WPA3_PSK:
    case WIFI_AUTH_WPA2_WPA3_PSK:
    case WIFI_AUTH_WPA3_EXT_PSK:
    case WIFI_AUTH_WPA3_EXT_PSK_MIXED_MODE:
      return true;
    default:
      return false;
  }
}

const char* wifiFailureName(uint16_t reason) {
  switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
      return "Network not found. Select a nearby 2.4 GHz network.";
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
      // A blank password for a secured network ends here too (bench).
      return "The network turned the connection down before login. "
             "Check the Wi-Fi password.";
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
      return "The network security mode is not supported.";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
      return "Authentication failed. Check the Wi-Fi password.";
    case WIFI_REASON_ASSOC_FAIL:
    case WIFI_REASON_CONNECTION_FAIL:
      return "The access point refused the connection.";
    case WIFI_REASON_BEACON_TIMEOUT:
      return "The access point signal was lost.";
    default:
      return "Connection timed out. Check the network and password.";
  }
}

// The last setup scan's entry for this SSID, if it listed one.
bool findScannedNetwork(const char* ssid, PortalWifiNetwork* entry) {
  const size_t length = strnlen(ssid, 33);
  bool found = false;
  lockState();
  for (uint16_t index = 0; index < wifiScanCount && !found; ++index) {
    const size_t scannedLength = strnlen(
        reinterpret_cast<const char*>(wifiScanNetworks[index].ssid),
        sizeof(wifiScanNetworks[index].ssid));
    if (scannedLength == length &&
        memcmp(wifiScanNetworks[index].ssid, ssid, length) == 0) {
      *entry = wifiScanNetworks[index];
      found = true;
    }
  }
  unlockState();
  return found;
}

bool appendJsonEscapedSsid(const uint8_t* input, size_t length,
                           char* output, size_t capacity) {
  size_t write = 0;
  static constexpr char kHex[] = "0123456789ABCDEF";
  for (size_t index = 0; index < length; ++index) {
    const uint8_t value = input[index];
    if (value == '"' || value == '\\') {
      if (write + 2 >= capacity) return false;
      output[write++] = '\\';
      output[write++] = static_cast<char>(value);
    } else if (value < 0x20) {
      if (write + 6 >= capacity) return false;
      output[write++] = '\\';
      output[write++] = 'u';
      output[write++] = '0';
      output[write++] = '0';
      output[write++] = kHex[value >> 4];
      output[write++] = kHex[value & 0x0Fu];
    } else {
      if (write + 1 >= capacity) return false;
      output[write++] = static_cast<char>(value);
    }
  }
  output[write] = '\0';
  return true;
}

void wifiEventHandler(void*, esp_event_base_t eventBase, int32_t eventId,
                      void* eventData) {
  if (eventBase != WIFI_EVENT) {
    return;
  }
  lockState();
  if (eventId == WIFI_EVENT_SCAN_DONE) {
    const auto* scanDone =
        static_cast<const wifi_event_sta_scan_done_t*>(eventData);
    if (scanDone != nullptr) {
      if (wifiScanCompletionQuarantined) {
        // A scan-stop completion arrived after its bounded abort wait. It
        // belongs to the prior generation and must not complete a later scan.
        wifiScanCompletionQuarantined = false;
        unlockState();
        return;
      }
      const bool duplicate =
          wifiScanDonePending &&
          wifiScanDoneGeneration == wifiScanActiveGeneration &&
          wifiScanDoneId == scanDone->scan_id;
      if (!duplicate && wifiScanInProgress && wifiScanDriverStarted &&
          wifiScanActiveGeneration != 0) {
        wifiScanDonePending = true;
        wifiScanDoneGeneration = wifiScanActiveGeneration;
        wifiScanDoneResult =
            scanDone->status == 0 ? ESP_OK : ESP_FAIL;
        wifiScanDoneId = scanDone->scan_id;
      }
    }
  } else if (eventId == WIFI_EVENT_AP_START) {
    wifiApStarted = true;
    wifiApStartSequence++;
  } else if (eventId == WIFI_EVENT_AP_STOP) {
    wifiApStarted = false;
    wifiApStopSequence++;
  } else if (eventId == WIFI_EVENT_STA_DISCONNECTED &&
             eventData != nullptr) {
    const auto* disconnected =
        static_cast<const wifi_event_sta_disconnected_t*>(eventData);
    lastWifiDisconnectReason = disconnected->reason;
    wifiDisconnectCount++;
  }
  unlockState();
}

bool loadWifiCredentials() {
  WifiCredentialBlob record = {};
  size_t size = sizeof(record);
  nvs_handle_t handle = 0;
  if (nvs_open(kWifiNamespace, NVS_READONLY, &handle) != ESP_OK) {
    return false;
  }
  const esp_err_t result =
      nvs_get_blob(handle, kWifiCredentialKey, &record, &size);
  nvs_close(handle);
  if (result != ESP_OK || size != sizeof(record) ||
      record.magic != kWifiCredentialMagic ||
      record.version != kWifiCredentialVersion ||
      !validCredentialLengths(record.ssid_length, record.password_length) ||
      !validCredentialEncoding(record.password, record.password_length) ||
      (record.flags & ~1u) != 0 ||
      ((record.flags & 1u) != 0) != (record.password_length == 0) ||
      record.ssid[record.ssid_length] != '\0' ||
      (record.password_length < sizeof(record.password) &&
       record.password[record.password_length] != '\0') ||
      record.crc32 !=
          crc32(reinterpret_cast<const uint8_t*>(&record),
                offsetof(WifiCredentialBlob, crc32))) {
    return false;
  }
  memcpy(savedSsid, record.ssid, sizeof(savedSsid));
  memcpy(savedPassword, record.password, sizeof(record.password));
  savedPassword[record.password_length] = '\0';
  return true;
}

bool saveWifiCredentials(const char* ssid, const char* password) {
  const size_t ssidLength = strlen(ssid);
  const size_t passwordLength = strlen(password);
  if (!validCredentialLengths(ssidLength, passwordLength) ||
      !validCredentialEncoding(password, passwordLength)) {
    return false;
  }

  WifiCredentialBlob record = {};
  record.magic = kWifiCredentialMagic;
  record.version = kWifiCredentialVersion;
  record.ssid_length = static_cast<uint8_t>(ssidLength);
  record.password_length = static_cast<uint8_t>(passwordLength);
  record.flags = passwordLength == 0 ? 1u : 0u;
  memcpy(record.ssid, ssid, ssidLength + 1);
  memcpy(record.password, password, passwordLength);
  record.crc32 =
      crc32(reinterpret_cast<const uint8_t*>(&record),
            offsetof(WifiCredentialBlob, crc32));

  nvs_handle_t handle = 0;
  esp_err_t result =
      nvs_open(kWifiNamespace, NVS_READWRITE, &handle);
  if (result == ESP_OK) {
    result = nvs_set_blob(
        handle, kWifiCredentialKey, &record, sizeof(record));
  }
  if (result == ESP_OK) {
    result = nvs_commit(handle);
  }
  if (handle != 0) {
    nvs_close(handle);
  }
  return result == ESP_OK;
}

// The ESP-IDF side of adapt_nvs_scrub::scrub(): every entry of the default
// NVS partition with its value, the partition erase, and the write-back.
class IdfNvsStore {
 public:
  bool readAll(std::vector<adapt_nvs_scrub::Entry>& entries) {
    nvs_iterator_t iterator = nullptr;
    esp_err_t result = nvs_entry_find(NVS_DEFAULT_PART_NAME, nullptr,
                                      NVS_TYPE_ANY, &iterator);
    while (result == ESP_OK) {
      nvs_entry_info_t info = {};
      result = nvs_entry_info(iterator, &info);
      if (result != ESP_OK) break;
      adapt_nvs_scrub::Entry entry;
      entry.name_space = info.namespace_name;
      entry.key = info.key;
      entry.type = static_cast<uint8_t>(info.type);
      result = readValue(entry);
      if (result != ESP_OK) break;
      entries.push_back(std::move(entry));
      result = nvs_entry_next(&iterator);
    }
    nvs_release_iterator(iterator);
    // nvs_entry_find and nvs_entry_next end with NOT_FOUND.
    return result == ESP_ERR_NVS_NOT_FOUND;
  }

  bool erase() {
    return nvs_flash_erase_partition(NVS_DEFAULT_PART_NAME) == ESP_OK &&
           nvs_flash_init_partition(NVS_DEFAULT_PART_NAME) == ESP_OK;
  }

  bool write(const adapt_nvs_scrub::Entry& entry) {
    nvs_handle_t handle = 0;
    esp_err_t result =
        nvs_open(entry.name_space.c_str(), NVS_READWRITE, &handle);
    if (result != ESP_OK) return false;
    const char* key = entry.key.c_str();
    switch (entry.type) {
      case NVS_TYPE_U8: result = setInteger<uint8_t>(nvs_set_u8, handle, entry); break;
      case NVS_TYPE_I8: result = setInteger<int8_t>(nvs_set_i8, handle, entry); break;
      case NVS_TYPE_U16: result = setInteger<uint16_t>(nvs_set_u16, handle, entry); break;
      case NVS_TYPE_I16: result = setInteger<int16_t>(nvs_set_i16, handle, entry); break;
      case NVS_TYPE_U32: result = setInteger<uint32_t>(nvs_set_u32, handle, entry); break;
      case NVS_TYPE_I32: result = setInteger<int32_t>(nvs_set_i32, handle, entry); break;
      case NVS_TYPE_U64: result = setInteger<uint64_t>(nvs_set_u64, handle, entry); break;
      case NVS_TYPE_I64: result = setInteger<int64_t>(nvs_set_i64, handle, entry); break;
      case NVS_TYPE_STR:
        result = !entry.value.empty() && entry.value.back() == '\0'
                     ? nvs_set_str(handle, key,
                                   reinterpret_cast<const char*>(entry.value.data()))
                     : ESP_ERR_INVALID_SIZE;
        break;
      case NVS_TYPE_BLOB: {
        static const uint8_t kEmpty = 0;
        result = nvs_set_blob(handle, key,
                              entry.value.empty() ? &kEmpty : entry.value.data(),
                              entry.value.size());
        break;
      }
      default:
        result = ESP_ERR_NOT_SUPPORTED;
        break;
    }
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
    return result == ESP_OK;
  }

 private:
  template <typename T>
  static esp_err_t getInteger(esp_err_t (*get)(nvs_handle_t, const char*, T*),
                              nvs_handle_t handle,
                              adapt_nvs_scrub::Entry& entry) {
    T value = 0;
    const esp_err_t result = get(handle, entry.key.c_str(), &value);
    if (result == ESP_OK) {
      entry.value.resize(sizeof(value));
      memcpy(entry.value.data(), &value, sizeof(value));
    }
    return result;
  }

  template <typename T>
  static esp_err_t setInteger(esp_err_t (*set)(nvs_handle_t, const char*, T),
                              nvs_handle_t handle,
                              const adapt_nvs_scrub::Entry& entry) {
    if (entry.value.size() != sizeof(T)) return ESP_ERR_INVALID_SIZE;
    T value;
    memcpy(&value, entry.value.data(), sizeof(value));
    return set(handle, entry.key.c_str(), value);
  }

  static esp_err_t readSized(nvs_handle_t handle,
                             adapt_nvs_scrub::Entry& entry) {
    const bool text = entry.type == NVS_TYPE_STR;
    const char* key = entry.key.c_str();
    size_t length = 0;
    esp_err_t result = text ? nvs_get_str(handle, key, nullptr, &length)
                            : nvs_get_blob(handle, key, nullptr, &length);
    if (result != ESP_OK || length == 0) return result;
    entry.value.resize(length);
    result = text ? nvs_get_str(handle, key,
                                reinterpret_cast<char*>(entry.value.data()),
                                &length)
                  : nvs_get_blob(handle, key, entry.value.data(), &length);
    if (result == ESP_OK) entry.value.resize(length);
    return result;
  }

  static esp_err_t readValue(adapt_nvs_scrub::Entry& entry) {
    nvs_handle_t handle = 0;
    esp_err_t result =
        nvs_open(entry.name_space.c_str(), NVS_READONLY, &handle);
    if (result != ESP_OK) return result;
    switch (entry.type) {
      case NVS_TYPE_U8: result = getInteger<uint8_t>(nvs_get_u8, handle, entry); break;
      case NVS_TYPE_I8: result = getInteger<int8_t>(nvs_get_i8, handle, entry); break;
      case NVS_TYPE_U16: result = getInteger<uint16_t>(nvs_get_u16, handle, entry); break;
      case NVS_TYPE_I16: result = getInteger<int16_t>(nvs_get_i16, handle, entry); break;
      case NVS_TYPE_U32: result = getInteger<uint32_t>(nvs_get_u32, handle, entry); break;
      case NVS_TYPE_I32: result = getInteger<int32_t>(nvs_get_i32, handle, entry); break;
      case NVS_TYPE_U64: result = getInteger<uint64_t>(nvs_get_u64, handle, entry); break;
      case NVS_TYPE_I64: result = getInteger<int64_t>(nvs_get_i64, handle, entry); break;
      case NVS_TYPE_STR:
      case NVS_TYPE_BLOB: result = readSized(handle, entry); break;
      default: result = ESP_ERR_NOT_SUPPORTED; break;
    }
    nvs_close(handle);
    return result;
  }
};

// nvs_erase_all only marks the record deleted (adapt_nvs_scrub.h), so the
// forget rewrites the partition without it.
void scrubForgottenWifiCredentials() {
  IdfNvsStore store;
  size_t restored = 0;
  const adapt_nvs_scrub::Result result =
      adapt_nvs_scrub::scrub(store, &restored);
  if (result == adapt_nvs_scrub::Result::kScrubbed) {
    ESP_LOGI(kTag, "NVS rewritten without Wi-Fi credentials, %u entries kept",
             static_cast<unsigned>(restored));
  } else {
    ESP_LOGW(kTag, "NVS rewrite after Wi-Fi forget failed: %u, %u entries kept",
             static_cast<unsigned>(result), static_cast<unsigned>(restored));
  }
}

bool eraseWifiCredentials() {
  nvs_handle_t handle = 0;
  esp_err_t result =
      nvs_open(kWifiNamespace, NVS_READWRITE, &handle);
  if (result == ESP_OK) {
    result = nvs_erase_all(handle);
  }
  if (result == ESP_OK) {
    result = nvs_commit(handle);
  }
  if (handle != 0) {
    nvs_close(handle);
  }
  if (result != ESP_OK) return false;
  scrubForgottenWifiCredentials();
  return true;
}

void setCoexistencePreference(esp_coex_prefer_t preference) {
  if (lastCoexistencePreference == static_cast<int>(preference)) {
    return;
  }
  const esp_err_t result = esp_coex_preference_set(preference);
  if (result == ESP_OK) {
    lastCoexistencePreference = static_cast<int>(preference);
  } else {
    ESP_LOGW(kTag, "Could not set RF coexistence preference: %s",
             esp_err_to_name(result));
  }
}

// Free memory at a Wi-Fi setup step. Turning on the station interface
// mid-setup once failed with ESP_ERR_NO_MEM, and a WPA3 Connect failed with
// DRAM nearly gone (bench, 2026-11-10), so each step that allocates in the
// Wi-Fi driver records what it had. Internal RAM also counts the IRAM heap,
// which takes only 32-bit accesses; the Wi-Fi stack, lwIP and WPA3 allocate
// from byte-addressable DRAM, so that is what the log leads with.
void logWifiHeap(const char* stage) {
  constexpr uint32_t kDram = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
  ESP_LOGI(kTag,
           "Wi-Fi %s: dram=%u largest=%u min=%u heap_internal=%u",
           stage,
           static_cast<unsigned>(heap_caps_get_free_size(kDram)),
           static_cast<unsigned>(heap_caps_get_largest_free_block(kDram)),
           static_cast<unsigned>(heap_caps_get_minimum_free_size(kDram)),
           static_cast<unsigned>(
               heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
}

void applyWifiPowerSavePolicy() {
  if (!wifiStarted ||
      (activeWifiMode != WIFI_MODE_STA &&
       activeWifiMode != WIFI_MODE_APSTA)) {
    return;
  }
  const wifi_ps_type_t desired =
      server != nullptr ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM;
  if (lastWifiPowerSaveMode == static_cast<int>(desired)) {
    return;
  }
  const esp_err_t result = esp_wifi_set_ps(desired);
  if (result == ESP_OK) {
    lastWifiPowerSaveMode = static_cast<int>(desired);
  } else {
    ESP_LOGW(kTag, "Could not set Wi-Fi power save mode %d: %s",
             static_cast<int>(desired), esp_err_to_name(result));
  }
}

bool readStationIp(uint8_t ip[4]) {
  if (!wifiStarted ||
      (activeWifiMode != WIFI_MODE_STA &&
       activeWifiMode != WIFI_MODE_APSTA) ||
      wifiStaNetif == nullptr) {
    return false;
  }
  wifi_ap_record_t ap = {};
  esp_netif_ip_info_t info = {};
  // Address first: the netif clears it on disconnect, and asking the driver
  // for AP info while unassociated logs "Haven't to connect to a suitable AP
  // now!" on every 250 ms poll.
  if (esp_netif_get_ip_info(wifiStaNetif, &info) != ESP_OK ||
      info.ip.addr == 0 ||
      esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
    return false;
  }
  ip[0] = esp_ip4_addr1(&info.ip);
  ip[1] = esp_ip4_addr2(&info.ip);
  ip[2] = esp_ip4_addr3(&info.ip);
  ip[3] = esp_ip4_addr4(&info.ip);
  return true;
}

void countRequest() {
  lockState();
  statusSnapshot.requests++;
  unlockState();
}

void markSessionActivity() {
  lockState();
  statusSnapshot.last_activity_ms =
      xTaskGetTickCount() * portTICK_PERIOD_MS;
  unlockState();
}

void countRpc(bool success) {
  lockState();
  if (success) {
    statusSnapshot.rpc_successes++;
  } else {
    statusSnapshot.rpc_failures++;
  }
  unlockState();
}

esp_err_t sendText(httpd_req_t* request, const char* status,
                   const char* type, const char* body) {
  httpd_resp_set_status(request, status);
  httpd_resp_set_type(request, type);
  httpd_resp_set_hdr(request, "Connection", "close");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  httpd_resp_set_hdr(request, "X-Content-Type-Options", "nosniff");
  httpd_resp_set_hdr(request, "X-Frame-Options", "DENY");
  httpd_resp_set_hdr(request, "Referrer-Policy", "no-referrer");
  return httpd_resp_sendstr(request, body);
}

bool constantTimeEqual(const uint8_t* left, const uint8_t* right,
                       size_t length) {
  uint8_t difference = 0;
  for (size_t index = 0; index < length; ++index) {
    difference |= left[index] ^ right[index];
  }
  return difference == 0;
}

void clearStationSessionAuth() {
  lockState();
  memset(stationAccessCode, 0, sizeof(stationAccessCode));
  memset(stationSessionToken, 0, sizeof(stationSessionToken));
  stationLoginFailures = 0;
  stationLoginLocked = false;
  stationLastLoginAttemptMs = 0;
  statusSnapshot.display_token[4] = 0;
  statusSnapshot.display_token[5] = 0;
  unlockState();
}

void startStationSessionAuth() {
  uint8_t randomBytes[18] = {};
  esp_fill_random(randomBytes, sizeof(randomBytes));
  if (randomBytes[0] == 0 && randomBytes[1] == 0) {
    randomBytes[1] = 1;
  }
  static constexpr char kHex[] = "0123456789ABCDEF";

  lockState();
  stationAccessCode[0] = randomBytes[0];
  stationAccessCode[1] = randomBytes[1];
  for (size_t index = 0; index < 16; ++index) {
    const uint8_t value = randomBytes[index + 2];
    stationSessionToken[index * 2] = kHex[value >> 4];
    stationSessionToken[index * 2 + 1] = kHex[value & 0x0Fu];
  }
  stationSessionToken[32] = '\0';
  stationLoginFailures = 0;
  stationLoginLocked = false;
  stationLastLoginAttemptMs = 0;
  statusSnapshot.display_token[4] = stationAccessCode[0];
  statusSnapshot.display_token[5] = stationAccessCode[1];
  unlockState();
}

void startProvisioningSessionAuth() {
  uint8_t randomBytes[16] = {};
  esp_fill_random(randomBytes, sizeof(randomBytes));
  static constexpr char kHex[] = "0123456789ABCDEF";
  lockState();
  for (size_t index = 0; index < sizeof(randomBytes); ++index) {
    provisioningSessionToken[index * 2] = kHex[randomBytes[index] >> 4];
    provisioningSessionToken[index * 2 + 1] =
        kHex[randomBytes[index] & 0x0Fu];
  }
  provisioningSessionToken[32] = '\0';
  unlockState();
}

void clearProvisioningSessionAuth() {
  lockState();
  memset(provisioningSessionToken, 0, sizeof(provisioningSessionToken));
  unlockState();
}

void setStationSessionCookie(httpd_req_t* request,
                             ResponseCookieHeader& header);
void setProvisioningSessionCookie(httpd_req_t* request,
                                  ResponseCookieHeader& header);

bool requestHasCookieToken(httpd_req_t* request, const char* cookieName,
                           const char expected[33]) {
  if (expected[0] == '\0') {
    return false;
  }

  const size_t cookieLength =
      httpd_req_get_hdr_value_len(request, "Cookie");
  if (cookieLength == 0 || cookieLength >= 512) {
    return false;
  }
  char cookie[512] = {};
  if (httpd_req_get_hdr_value_str(
          request, "Cookie", cookie, sizeof(cookie)) != ESP_OK) {
    return false;
  }

  const size_t nameLength = strlen(cookieName);
  size_t position = 0;
  while (position < cookieLength) {
    while (position < cookieLength &&
           (cookie[position] == ' ' || cookie[position] == ';')) {
      position++;
    }
    const size_t segmentStart = position;
    while (position < cookieLength && cookie[position] != ';') {
      position++;
    }
    size_t segmentEnd = position;
    while (segmentEnd > segmentStart &&
           cookie[segmentEnd - 1] == ' ') {
      segmentEnd--;
    }
    const char* equals = static_cast<const char*>(
        memchr(cookie + segmentStart, '=',
               segmentEnd - segmentStart));
    if (equals == nullptr) {
      continue;
    }
    const size_t candidateNameLength =
        static_cast<size_t>(equals - (cookie + segmentStart));
    const char* value = equals + 1;
    const size_t valueLength =
        static_cast<size_t>((cookie + segmentEnd) - value);
    if (candidateNameLength == nameLength &&
        memcmp(cookie + segmentStart, cookieName,
               nameLength) == 0 &&
        valueLength == 32 &&
        constantTimeEqual(
            reinterpret_cast<const uint8_t*>(value),
            reinterpret_cast<const uint8_t*>(expected), 32)) {
      return true;
    }
  }
  return false;
}

bool requestHasStationSession(httpd_req_t* request,
                              ResponseCookieHeader& header) {
  char expected[33] = {};
  lockState();
  memcpy(expected, stationSessionToken, sizeof(expected));
  unlockState();
  const bool valid = requestHasCookieToken(
      request, kSessionCookieName, expected);
  if (valid) {
    markSessionActivity();
    setStationSessionCookie(request, header);
  }
  return valid;
}

bool requestHasProvisioningSession(httpd_req_t* request,
                                   ResponseCookieHeader& header) {
  char expected[33] = {};
  lockState();
  memcpy(expected, provisioningSessionToken, sizeof(expected));
  unlockState();
  const bool valid = requestHasCookieToken(
      request, kProvisioningCookieName, expected);
  if (valid) {
    markSessionActivity();
    setProvisioningSessionCookie(request, header);
  }
  return valid;
}

bool requireStationSession(httpd_req_t* request,
                           ResponseCookieHeader& header) {
  if (requestHasStationSession(request, header)) {
    return true;
  }
  sendText(request, "401 Unauthorized", "text/plain",
           "Web Config session code required");
  return false;
}

void clearRecoveryLatch() {
  lockState();
  recoveryLatched = false;
  recoveryWritable = false;
  unlockState();
}

#if ADAPT_ESP32_RP2040_UPDATE
// A request without a session to a recovery portal. Writes also need the
// coordinator's current permission and the X-Adapt-Recovery header, which a
// cross-site form cannot send; every request must name this unit in Host
// (adaptRecoveryHostAllowed), so a rebound public domain cannot use it.
bool requestHasRecoveryAccess(httpd_req_t* request, bool write) {
  char hostname[sizeof(statusSnapshot.hostname)] = {};
  lockState();
  const bool latched = recoveryLatched && statusSnapshot.active &&
                       !statusSnapshot.provisioning;
  const bool writable = recoveryWritable;
  memcpy(hostname, statusSnapshot.hostname, sizeof(hostname));
  unlockState();
  if (!latched || (write && !writable)) {
    return false;
  }
  char host[96] = {};
  if (httpd_req_get_hdr_value_str(request, "Host", host, sizeof(host)) !=
          ESP_OK ||
      !adaptRecoveryHostAllowed(host, hostname)) {
    return false;
  }
  if (write) {
    char marker[4] = {};
    if (httpd_req_get_hdr_value_str(request, "X-Adapt-Recovery", marker,
                                    sizeof(marker)) != ESP_OK ||
        strcmp(marker, "1") != 0) {
      return false;
    }
  }
  return true;
}

bool requireStationOrRecovery(httpd_req_t* request,
                              ResponseCookieHeader& header, bool write) {
  if (requestHasStationSession(request, header)) {
    return true;
  }
  if (requestHasRecoveryAccess(request, write)) {
    markSessionActivity();
    return true;
  }
  sendText(request, "401 Unauthorized", "text/plain",
           "Web Config session code required");
  return false;
}
#endif

enum class LoginAttemptResult : uint8_t {
  Accepted,
  Rejected,
  RateLimited,
  Locked,
};

LoginAttemptResult verifyStationAccessCode(const uint8_t candidate[2]) {
  const uint32_t nowMs =
      xTaskGetTickCount() * portTICK_PERIOD_MS;
  lockState();
  if (stationLoginLocked || stationSessionToken[0] == '\0') {
    unlockState();
    return LoginAttemptResult::Locked;
  }
  if (stationLastLoginAttemptMs != 0 &&
      (uint32_t)(nowMs - stationLastLoginAttemptMs) <
          kLoginAttemptIntervalMs) {
    unlockState();
    return LoginAttemptResult::RateLimited;
  }
  stationLastLoginAttemptMs = nowMs;
  const bool accepted =
      constantTimeEqual(candidate, stationAccessCode,
                        sizeof(stationAccessCode));
  if (accepted) {
    stationLoginFailures = 0;
    unlockState();
    return LoginAttemptResult::Accepted;
  }
  if (++stationLoginFailures >= kLoginFailureLimit) {
    stationLoginLocked = true;
    unlockState();
    return LoginAttemptResult::Locked;
  }
  unlockState();
  return LoginAttemptResult::Rejected;
}

void setStationSessionCookie(httpd_req_t* request,
                             ResponseCookieHeader& header) {
  char token[33] = {};
  lockState();
  memcpy(token, stationSessionToken, sizeof(token));
  unlockState();
  snprintf(header.value, sizeof(header.value),
           "%s=%s; Max-Age=900; Path=/; HttpOnly; SameSite=Strict",
           kSessionCookieName, token);
  httpd_resp_set_hdr(request, "Set-Cookie", header.value);
}

void setProvisioningSessionCookie(httpd_req_t* request,
                                  ResponseCookieHeader& header) {
  char token[33] = {};
  lockState();
  memcpy(token, provisioningSessionToken, sizeof(token));
  unlockState();
  snprintf(header.value, sizeof(header.value),
           "%s=%s; Max-Age=900; Path=/; HttpOnly; SameSite=Strict",
           kProvisioningCookieName, token);
  httpd_resp_set_hdr(request, "Set-Cookie", header.value);
}

// Head of the ESP32's own pages (Wi-Fi setup, the Web Config code login and
// recovery), in the colours of web/reflex.css: dark, or its gray light theme
// when the browser asks for light. These pages are served offline, so the
// font stacks fall back to system fonts. Each page appends its title and its
// own rules, then closes the head.
#define ADAPT_PORTAL_PAGE_HEAD \
  "\n<!doctype html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n" \
  "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">\n" \
  "<style>\n" \
  ":root{color-scheme:dark;--bg:#0d0820;--surface:#171033;--soft:#120c2a;" \
  "--line:rgba(223,255,0,.14);--line2:rgba(255,255,255,.16);--text:#f7f4ff;" \
  "--muted:#c5baff;--accent:#dfff00;--primary:#5000dc;--primary2:#7b4dff;" \
  "--focus:#dfff00;--on-primary:#fff}\n" \
  "@media(prefers-color-scheme:light){:root{color-scheme:light;--bg:#c6c5cf;" \
  "--surface:#dedde5;--soft:#d5d3de;--line:#978ea8;--line2:#6e6280;" \
  "--text:#1c1430;--muted:#3a3150;--accent:#5000dc;--primary2:#6b32f0;" \
  "--focus:#5000dc}}\n" \
  "*{box-sizing:border-box}\n" \
  "body{margin:0;min-height:100vh;background:var(--bg);color:var(--text);" \
  "font:16px/1.5 'IBM Plex Sans','Segoe UI',system-ui,sans-serif}\n" \
  "main{max-width:32rem;margin:0 auto;padding:32px 16px 48px}\n" \
  "section{background:var(--surface);border:1px solid var(--line);" \
  "border-radius:12px;padding:24px}\n" \
  ".brand{margin:0 0 10px;color:var(--accent);font:700 .75rem/1.2 " \
  "'JetBrains Mono',Consolas,monospace;letter-spacing:.08em;" \
  "text-transform:uppercase}\n" \
  "h1{margin:0 0 12px;font:700 1.6rem/1.15 'Space Grotesk','Segoe UI'," \
  "system-ui,sans-serif}\n" \
  "p{margin:12px 0}\n" \
  "label{display:block;margin:18px 0 6px;color:var(--muted);" \
  "font-size:.75rem;font-weight:600;line-height:1.2;letter-spacing:.06em;" \
  "text-transform:uppercase}\n" \
  "input,select,button{width:100%;min-height:44px;font:inherit;" \
  "border-radius:8px}\n" \
  "input,select{padding:10px 12px;background:var(--soft);color:var(--text);" \
  "border:1px solid var(--line2)}\n" \
  "input:focus,select:focus,button:focus-visible{outline:2px solid " \
  "var(--focus);outline-offset:2px}\n" \
  "button{margin-top:20px;padding:11px 18px;background:var(--primary);" \
  "color:var(--on-primary);border:1px solid rgba(144,111,255,.35);" \
  "font-weight:600;cursor:pointer}\n" \
  "button:hover:not(:disabled){background:var(--primary2)}\n" \
  "button:disabled{background:var(--soft);color:var(--muted);" \
  "border-color:var(--line);cursor:not-allowed}\n" \
  ".muted{color:var(--muted);font-size:.9rem}\n" \
  "#status{margin-top:20px;padding:12px 14px;border:1px solid var(--line);" \
  "border-radius:10px;background:var(--soft);color:var(--muted)}\n" \
  "#status:empty{display:none}\n" \
  "[hidden]{display:none!important}\n" \
  "</style>\n"

constexpr const char kProvisioningHtml[] = ADAPT_PORTAL_PAGE_HEAD R"ADAPTWIFI(
<title>Reflex Adapt Wi-Fi Setup</title>
<style>
#status{min-height:3rem}
.row{display:grid;grid-template-columns:1fr auto;gap:8px;align-items:center}
.row button{width:auto;margin:0;background:transparent;color:var(--text);
border-color:var(--line2)}
.row button:hover:not(:disabled){background:var(--soft);
border-color:var(--primary2)}
label.check{display:flex;gap:10px;align-items:center;margin:12px 0;
color:var(--text);font-size:1rem;font-weight:400;letter-spacing:0;
text-transform:none}
.check input{width:20px;min-height:20px;height:20px;margin:0;
accent-color:var(--primary)}
</style>
</head>
<body><main><section>
<p class="brand">Modern2USB</p>
<h1>Reflex Adapt Wi-Fi</h1>
<p>Connect Modern2USB to a 2.4 GHz home network. The temporary setup network
turns off after the connection succeeds.</p>
<form id="wifi">
<label for="network">2.4 GHz network</label>
<div class="row">
<select id="network" aria-describedby="scanStatus">
<option value="__other__">Enter network name manually...</option>
</select>
<button id="refresh" type="button">Scan</button>
</div>
<p class="muted" id="scanStatus">Enter the network name, or scan for nearby
2.4 GHz networks.</p>
<div id="manual">
<label for="manualSsid">Network name (SSID)</label>
<input id="manualSsid" maxlength="32" autocomplete="off" required>
</div>
<input id="ssid" name="ssid" type="hidden">
<label for="password">Wi-Fi password</label>
<input id="password" name="password" type="password" maxlength="64"
autocomplete="new-password">
<label class="check"><input id="showPassword" type="checkbox"> Show password</label>
<p class="muted">Use 8-63 characters, a 64-hex PSK, or leave blank for an open network.
Enterprise Wi-Fi is not supported.</p>
<button type="submit">Connect to home network</button>
</form>
<p id="status">Ready.</p>
</section></main>
<script>
const form=document.getElementById('wifi');
const status=document.getElementById('status');
const network=document.getElementById('network');
const refresh=document.getElementById('refresh');
const scanStatus=document.getElementById('scanStatus');
const manual=document.getElementById('manual');
const manualSsid=document.getElementById('manualSsid');
const ssid=document.getElementById('ssid');
const password=document.getElementById('password');
const submit=form.querySelector('button[type="submit"]');
let polling=false;
let sawStationLink=false;
let lostPolls=0;
let unconfirmed=false;
let idlePolls=0;
function wait(ms){return new Promise(resolve=>setTimeout(resolve,ms))}
async function requestWithTimeout(url,options={},timeoutMs=5000){
  const controller=new AbortController();
  const timer=setTimeout(()=>controller.abort(),timeoutMs);
  try{
    const response=await fetch(url,{...options,signal:controller.signal});
    const text=await response.text();
    return {ok:response.ok,status:response.status,text};
  }finally{
    clearTimeout(timer);
  }
}
function chooseNetwork(){
  const option=network.options[network.selectedIndex];
  const useManual=!option||option.value==='__other__';
  manual.hidden=!useManual;
  manualSsid.required=useManual;
  ssid.value=useManual?manualSsid.value:option.value;
  const open=!useManual&&option.dataset.open==='1';
  if(open)password.value='';
  password.readOnly=open;
}
manualSsid.addEventListener('input',()=>{ssid.value=manualSsid.value});
network.addEventListener('change',chooseNetwork);
document.getElementById('showPassword').addEventListener('change',event=>{
  password.type=event.target.checked?'text':'password';
});
async function loadNetworks(){
  refresh.disabled=true;
  network.disabled=true;
  submit.disabled=true;
  scanStatus.textContent='Scanning 2.4 GHz networks...';
  try{
    // The adapter leaves its channel while it scans and is short of memory
    // around a scan, so replies can come late (owner's phone, 2026-11-12: the
    // scan found 5 networks and the page still gave up). A late reply is not
    // a failed scan; the polls below show whether it ran.
    let start=null;
    try{
      start=await requestWithTimeout('/api/v1/wifi/scan',{
        method:'POST',credentials:'same-origin'
      },4000);
    }catch(e){}
    if(start&&!start.ok)throw new Error(start.text);
    let result=null;
    for(let attempt=0;attempt<14;attempt++){
      let r=null;
      try{
        r=await requestWithTimeout('/api/v1/wifi/networks',{
          cache:'no-store',credentials:'same-origin'
        },3000);
      }catch(e){
        await wait(750);
        continue;
      }
      if(!r.ok)throw new Error(r.text);
      result=JSON.parse(r.text);
      if(result.error||(!result.scanning&&result.ready))break;
      await wait(750);
    }
    if(!result||!result.ready||result.scanning||result.error)
      throw new Error('scan did not complete');
    network.replaceChildren();
    let selectable=0;
    for(const item of result.networks){
      const option=document.createElement('option');
      option.value=item.ssid;
      const quality=Math.max(0,Math.min(100,2*(item.rssi+100)));
      option.textContent=item.ssid+' ('+quality+'%, '+item.security+
        (item.supported?'':', unsupported')+')';
      option.disabled=!item.supported;
      option.dataset.open=item.security==='Open'?'1':'0';
      network.append(option);
      if(item.supported)selectable++;
    }
    const other=document.createElement('option');
    other.value='__other__';
    other.textContent='Other or hidden network...';
    network.append(other);
    const first=[...network.options].find(option=>!option.disabled);
    network.value=first?first.value:'__other__';
    scanStatus.textContent=result.networks.length?
      'Found '+result.networks.length+' network'+
        (result.networks.length===1?'':'s')+'.':
      'No broadcast networks found; enter one manually.';
    chooseNetwork();
  }catch(e){
    network.replaceChildren(new Option('Other or hidden network...','__other__'));
    network.value='__other__';
    scanStatus.textContent='Scan unavailable; enter the network name manually.'+
      ' ('+(e&&e.message?e.message:'no reply')+')';
    chooseNetwork();
  }finally{
    refresh.disabled=false;
    network.disabled=false;
    if(!polling)submit.disabled=false;
  }
}
refresh.addEventListener('click',loadNetworks);
async function poll(){
  if(!polling)return;
  try{
    const r=await requestWithTimeout('/api/v1/wifi/status',{
      cache:'no-store',credentials:'same-origin'
    },3000);
    if(!r.ok)throw new Error(r.text);
    const s=JSON.parse(r.text);
    lostPolls=0;
    if(s.configured&&!s.provisioning&&!s.connecting&&s.stationConnected){
      status.textContent='Connected. Rejoin your home Wi-Fi, then open http://'+
        s.ip+'/ as shown on the Modern2USB display.';
      polling=false;
      submit.disabled=false;
      return;
    }
    if(s.error){
      status.textContent='Could not connect: '+(s.detail||
        'check the network name and password, then retry.');
      polling=false;
      submit.disabled=false;
      return;
    }
    if(unconfirmed&&!s.connecting){
      // The Connect reply was lost and the adapter is not logging in, so the
      // request never arrived.
      if(++idlePolls>=3){
        status.textContent='The adapter did not get the Connect request. '+
          'Press Connect again.';
        unconfirmed=false;
        polling=false;
        submit.disabled=false;
        return;
      }
    }else if(s.stationConnected&&s.connecting){
      unconfirmed=false;
      sawStationLink=true;
      status.textContent='Connected; validating for 5 seconds before saving...';
    }else{
      unconfirmed=false;
      status.textContent='Connecting to the home network...';
    }
  }catch(e){
    if(sawStationLink&&++lostPolls>=3){
      status.textContent='The setup network closed after validation. Rejoin '+
        'your home Wi-Fi and check the Modern2USB display for its LAN address.';
      polling=false;
      submit.disabled=false;
      return;
    }
    if(!sawStationLink&&++lostPolls>=4){
      // Setup closes its network once the home network is saved, which can
      // happen before a poll sees the link.
      status.textContent='Lost contact with the adapter. If its display '+
        'shows a home-network address, setup worked: rejoin your home Wi-Fi. '+
        'Otherwise reconnect to the setup network and press Connect again.';
      polling=false;
      submit.disabled=false;
      return;
    }
  }
  if(polling)setTimeout(poll,1500);
}
form.addEventListener('submit',async event=>{
  event.preventDefault();
  if(polling)return;
  chooseNetwork();
  const picked=network.options[network.selectedIndex];
  if(picked&&picked.value!=='__other__'&&picked.dataset.open!=='1'&&
      !password.value){
    status.textContent='Enter the Wi-Fi password for this network.';
    password.focus();
    return;
  }
  submit.disabled=true;
  sawStationLink=false;
  lostPolls=0;
  unconfirmed=false;
  idlePolls=0;
  status.textContent='Checking credentials...';
  try{
    const body=new URLSearchParams(new FormData(form));
    let r=null;
    try{
      r=await requestWithTimeout('/api/v1/wifi/config',{
        method:'POST',
        headers:{'Content-Type':'application/x-www-form-urlencoded'},
        credentials:'same-origin',
        body
      },5000);
    }catch(e){
      // No reply is not a refusal. On the owner's phone (2026-11-12) this
      // request timed out ("Fetch is aborted") while the adapter went on to
      // join and save the network, so ask the adapter what happened.
      unconfirmed=true;
      polling=true;
      status.textContent='Waiting for the adapter to answer...';
      setTimeout(poll,4000);
      return;
    }
    if(!r.ok){
      const message=r.text;
      if(r.status===409&&message.includes('connection test')){
        polling=true;
        poll();
        return;
      }
      throw new Error(message);
    }
    polling=true;
    status.textContent='Connecting to the home network...';
    // Stay quiet while the adapter logs in: page requests use the memory a
    // WPA3 login needs (adapt_portal_policy.h).
    setTimeout(poll,4000);
  }catch(e){
    status.textContent='Setup failed: '+e.message;
    submit.disabled=false;
  }
});
chooseNetwork();
</script></body></html>
)ADAPTWIFI";

constexpr const char kStationLoginHtml[] = ADAPT_PORTAL_PAGE_HEAD R"ADAPTAUTH(
<title>Reflex Adapt Web Config</title>
<style>
main{max-width:28rem}
#code{font:700 1.5rem/1.2 'JetBrains Mono',Consolas,monospace;
letter-spacing:.35em;text-align:center;text-transform:uppercase}
</style>
</head>
<body><main><section>
<p class="brand">Modern2USB</p>
<h1>Reflex Adapt Web Config</h1>
<p>Enter the four-character code shown on the Modern2USB display.</p>
<form method="post" action="/login">
<label for="code">Session code</label>
<input id="code" name="code" maxlength="4" minlength="4"
pattern="[0-9A-Fa-f]{4}" inputmode="text" autocomplete="one-time-code"
required autofocus>
<button type="submit">Open Adapt</button>
</form>
<p class="muted">The code changes whenever Web Config is restarted.</p>
</section></main></body></html>
)ADAPTAUTH";

esp_err_t sendStationLoginPage(httpd_req_t* request) {
  httpd_resp_set_hdr(
      request, "Content-Security-Policy",
      "default-src 'none'; style-src 'unsafe-inline'; "
      "form-action 'self'; base-uri 'none'");
  return sendText(request, "200 OK", "text/html; charset=utf-8",
                  kStationLoginHtml);
}

#if ADAPT_ESP32_RP2040_UPDATE
// Served at / by a recovery portal (adaptPortalStartRecovery) to a browser
// without a session: stage an RP2040 updater package and write it over SWD.
constexpr const char kRecoveryHtml[] = ADAPT_PORTAL_PAGE_HEAD R"ADAPTRECOVER(
<title>Modern2USB recovery</title>
<style>
#package{padding:8px}
#package::file-selector-button{margin-right:12px;padding:8px 14px;
border:1px solid var(--line2);border-radius:6px;background:var(--surface);
color:var(--text);font:inherit;font-weight:600;cursor:pointer}
</style>
</head>
<body><main><section>
<p class="brand">Reflex Adapt</p>
<h1>Modern2USB recovery</h1>
<p>The adapter's main chip is not answering. Choose
the Modern2USB RP2040 updater file and press Restore. Settings, remaps
and pairings are kept.</p>
<input id="package" type="file">
<button id="restore" type="button">Restore firmware</button>
<p id="status" role="status"></p>
<p class="muted">Recovery stays available for 30 minutes after the adapter
is plugged in. Unplug it and plug it back in to open it again.</p>
</section></main>
<script>
const statusText=document.getElementById('status');
const button=document.getElementById('restore');
const input=document.getElementById('package');
const wait=ms=>new Promise(resolve=>setTimeout(resolve,ms));
function say(text){statusText.textContent=text;}
async function call(path,options={}){
const response=await fetch(path,{...options,cache:'no-store',
credentials:'same-origin',
headers:{'X-Adapt-Recovery':'1',...(options.headers||{})}});
let body={};
try{body=await response.json();}catch(_){}
if(!response.ok){throw new Error((typeof body.error==='string'&&body.error)||
body.detail||('HTTP '+response.status));}
return body;
}
async function restore(){
const file=input.files[0];
if(!file){say('Choose the firmware package first.');return;}
button.disabled=true;
try{
say('Uploading the package...');
let update=await call('/api/v1/rp2040/update');
if(update.state!=='empty'){
await call('/api/v1/rp2040/update',{method:'DELETE'});}
update=await call('/api/v1/rp2040/update',{method:'PUT',
headers:{'Content-Type':'application/octet-stream'},body:file});
if(update.state!=='staged'){
throw new Error(update.detail||'the package was not accepted');}
say('Writing the firmware...');
let swd=await call('/api/v1/rp2040/swd?action=flash',{method:'POST'});
let misses=0;
while(swd.state==='running'){
await wait(1000);
try{swd=await call('/api/v1/rp2040/swd');misses=0;}
catch(error){if(++misses>10)throw error;continue;}
if(swd.totalBytes){say('Writing the firmware... '+
Math.floor(100*swd.doneBytes/swd.totalBytes)+'%');}
}
if(swd.state!=='done'){throw new Error(swd.detail||'the write failed');}
say('Firmware restored. The adapter is restarting.');
}catch(error){
say('Restore failed: '+error.message);
button.disabled=false;
}
}
button.addEventListener('click',restore);
</script></body></html>
)ADAPTRECOVER";

esp_err_t sendRecoveryPage(httpd_req_t* request) {
  httpd_resp_set_hdr(
      request, "Content-Security-Policy",
      "default-src 'none'; style-src 'unsafe-inline'; "
      "script-src 'unsafe-inline'; connect-src 'self'; "
      "form-action 'none'; base-uri 'none'");
  return sendText(request, "200 OK", "text/html; charset=utf-8",
                  kRecoveryHtml);
}

// Sent to a browser without a session: the recovery page while this is a
// recovery portal, the session-code login otherwise.
esp_err_t sendSessionlessPage(httpd_req_t* request) {
  lockState();
  const bool recovery = recoveryLatched;
  unlockState();
  return recovery ? sendRecoveryPage(request)
                  : sendStationLoginPage(request);
}
#else
esp_err_t sendSessionlessPage(httpd_req_t* request) {
  return sendStationLoginPage(request);
}
#endif

#if ADAPT_ESP32_RP2040_UPDATE
esp_err_t sendRp2040UpdateJson(
    httpd_req_t* request, const char* httpStatus = "200 OK",
    const char* detailOverride = nullptr) {
  const AdaptRp2040UpdateStatus update =
      adaptRp2040UpdateStatus();
  char md5[33] = {};
  static constexpr char kHex[] = "0123456789abcdef";
  for (size_t i = 0; i < sizeof(update.md5); ++i) {
    md5[i * 2] = kHex[update.md5[i] >> 4];
    md5[i * 2 + 1] = kHex[update.md5[i] & 0x0Fu];
  }
  char json[512] = {};
  snprintf(
      json, sizeof(json),
      "{\"supported\":%s,\"state\":\"%s\","
      "\"imageSize\":%lu,\"bytesReceived\":%lu,\"bytesServed\":%lu,"
      "\"version\":\"%u.%u.%u\",\"md5\":\"%s\","
      "\"error\":%u,\"detail\":\"%s\"}",
      adaptRp2040UpdateAvailable() ? "true" : "false",
      adaptRp2040UpdateStateName(update.state),
      static_cast<unsigned long>(update.image_size),
      static_cast<unsigned long>(update.bytes_received),
      static_cast<unsigned long>(update.bytes_served),
      update.version_major, update.version_minor, update.version_patch,
      md5, update.error,
      detailOverride != nullptr ? detailOverride : update.detail);
  httpd_resp_set_status(request, httpStatus);
  httpd_resp_set_type(request, "application/json");
  httpd_resp_set_hdr(request, "Connection", "close");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  return httpd_resp_sendstr(request, json);
}
#endif

#if ADAPT_ESP32_SELF_UPDATE
esp_err_t sendEsp32UpdateJson(
    httpd_req_t* request, const char* httpStatus = "200 OK",
    const char* detailOverride = nullptr) {
  const AdaptEsp32UpdateStatus update =
      adaptEsp32UpdateStatus();
  char sha256[65] = {};
  static constexpr char kHex[] = "0123456789abcdef";
  for (size_t i = 0; i < sizeof(update.image_sha256); ++i) {
    sha256[i * 2] = kHex[update.image_sha256[i] >> 4];
    sha256[i * 2 + 1] =
        kHex[update.image_sha256[i] & 0x0Fu];
  }
  char json[768] = {};
  snprintf(
      json, sizeof(json),
      "{\"supported\":true,\"state\":\"%s\","
      "\"packageSize\":%lu,\"imageSize\":%lu,\"bytesReceived\":%lu,"
      "\"sha256\":\"%s\",\"error\":%u,\"detail\":\"%s\","
      "\"rollbackSupported\":%s,\"rollbackPending\":%s,"
      "\"runningPartition\":\"%s\",\"targetPartition\":\"%s\","
      "\"runningVersion\":\"%s\",\"targetVersion\":\"%s\"}",
      adaptEsp32UpdateStateName(update.state),
      static_cast<unsigned long>(update.package_size),
      static_cast<unsigned long>(update.image_size),
      static_cast<unsigned long>(update.bytes_received),
      sha256, update.error,
      detailOverride != nullptr ? detailOverride : update.detail,
      update.rollback_supported ? "true" : "false",
      update.rollback_pending ? "true" : "false",
      update.running_partition, update.target_partition,
      update.running_version, update.target_version);
  httpd_resp_set_status(request, httpStatus);
  httpd_resp_set_type(request, "application/json");
  httpd_resp_set_hdr(request, "Connection", "close");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  return httpd_resp_sendstr(request, json);
}

bool esp32UpdateBlocksRp2040() {
  const AdaptEsp32UpdateStatus update =
      adaptEsp32UpdateStatus();
  // A pending ESP32 health trial also blocks: an RP2040 install restarts the
  // RP2040 and stops SPI, which could fail the trial of a good ESP32 image.
  return update.state == ADAPT_ESP_UPDATE_RECEIVING ||
         update.state == ADAPT_ESP_UPDATE_VERIFYING ||
         update.state == ADAPT_ESP_UPDATE_STAGED ||
         update.state == ADAPT_ESP_UPDATE_APPLYING ||
         update.rollback_pending;
}
#else
bool esp32UpdateBlocksRp2040() {
  return false;
}
#endif

#if ADAPT_ESP32_SELF_UPDATE && ADAPT_ESP32_RP2040_UPDATE
bool rp2040UpdateBlocksEsp32() {
  const AdaptRp2040UpdateStatus update =
      adaptRp2040UpdateStatus();
  // COMPLETE is not the end: the RP2040 then reboots, copies the image in
  // stage 3 and trials it. Hold ESP32 uploads until a heartbeat shows the
  // RP2040 settled, or the install lease runs out (D2-08).
  return update.state == ADAPT_RP_UPDATE_RECEIVING ||
         update.state == ADAPT_RP_UPDATE_VERIFYING ||
         update.state == ADAPT_RP_UPDATE_STAGED ||
         update.state == ADAPT_RP_UPDATE_ARMED ||
         update.state == ADAPT_RP_UPDATE_SERVING ||
         adaptLinkRp2040InstallLeaseActive(
             update.state == ADAPT_RP_UPDATE_COMPLETE,
             update.completed_at_ms);
}
#endif

bool firmwareUpdateMaintenanceActive() {
  bool active = false;
#if ADAPT_ESP32_SELF_UPDATE
  active = adaptEsp32UpdateMaintenanceActive();
#endif
#if ADAPT_ESP32_RP2040_UPDATE
  active = active || adaptRp2040UpdatePortalProtected();
#endif
  return active;
}

void formatIp(const uint8_t ip[4], char* output, size_t capacity) {
  snprintf(output, capacity, "%u.%u.%u.%u",
           ip[0], ip[1], ip[2], ip[3]);
}

esp_err_t provisioningHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  markSessionActivity();
  setProvisioningSessionCookie(request, responseCookie);
  httpd_resp_set_hdr(
      request, "Content-Security-Policy",
      "default-src 'none'; style-src 'unsafe-inline'; "
      "script-src 'unsafe-inline'; connect-src 'self'; "
      "form-action 'self'; base-uri 'none'");
  return sendText(request, "200 OK", "text/html; charset=utf-8",
                  kProvisioningHtml);
}

esp_err_t indexHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  const AdaptPortalStatus snapshot = adaptPortalStatus();
  if (snapshot.provisioning) {
    return provisioningHandler(request);
  }
  countRequest();
  if (!requestHasStationSession(request, responseCookie)) {
    return sendSessionlessPage(request);
  }
  const size_t size =
      static_cast<size_t>(adaptHtmlGzipEnd - adaptHtmlGzipStart);
  httpd_resp_set_type(request, "text/html; charset=utf-8");
  httpd_resp_set_hdr(request, "Connection", "close");
  httpd_resp_set_hdr(request, "Content-Encoding", "gzip");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  httpd_resp_set_hdr(request, "X-Content-Type-Options", "nosniff");
  httpd_resp_set_hdr(request, "X-Frame-Options", "DENY");
  httpd_resp_set_hdr(request, "Referrer-Policy", "no-referrer");
  return httpd_resp_send(
      request, reinterpret_cast<const char*>(adaptHtmlGzipStart), size);
}

esp_err_t rootHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  const AdaptPortalStatus snapshot = adaptPortalStatus();
  if (snapshot.provisioning) {
    return provisioningHandler(request);
  }
  countRequest();
  if (!requestHasStationSession(request, responseCookie)) {
    return sendSessionlessPage(request);
  }
  httpd_resp_set_status(request, "302 Found");
  httpd_resp_set_hdr(request, "Connection", "close");
  httpd_resp_set_hdr(request, "Location",
                     "/index.html?transport=esp32");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  return httpd_resp_sendstr(request, "");
}

esp_err_t statusHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  if (!requireStationSession(request, responseCookie)) {
    return ESP_OK;
  }
  const AdaptPortalStatus snapshot = adaptPortalStatus();
  bool espUpdateAvailable = false;
  const char* espUpdateState = "unsupported";
  const char* espRunningVersion = "";
  const char* espRunningPartition = "";
  bool espRollbackSupported = false;
  bool espRollbackPending = false;
  // A recorded automatic rollback, kept until the adapter's notice is
  // acknowledged, so any tab or browser learns that an update was undone.
  bool espRollbackNotice = false;
  const char* espRolledBackVersion = "";
#if ADAPT_ESP32_SELF_UPDATE
  const AdaptEsp32UpdateStatus espUpdate =
      adaptEsp32UpdateStatus();
  espUpdateAvailable = true;
  espUpdateState = adaptEsp32UpdateStateName(espUpdate.state);
  espRunningVersion = espUpdate.running_version;
  espRunningPartition = espUpdate.running_partition;
  espRollbackSupported = espUpdate.rollback_supported;
  espRollbackPending = espUpdate.rollback_pending;
  espRollbackNotice = espUpdate.rollback_notice;
  espRolledBackVersion = espUpdate.rolled_back_version;
#endif
  char ip[16] = {};
  formatIp(snapshot.station_ip, ip, sizeof(ip));
  char json[1024] = {};
#if ADAPT_ESP32_RP2040_UPDATE
  const AdaptRp2040UpdateStatus update =
      adaptRp2040UpdateStatus();
  const bool updateAvailable = adaptRp2040UpdateAvailable();
  const bool rpCompleteKnown = update.state == ADAPT_RP_UPDATE_COMPLETE;
  const bool rpTrialActive = adaptLinkRp2040TrialActive();
  const bool rpInstallLeaseActive = adaptLinkRp2040InstallLeaseActive(
      rpCompleteKnown, update.completed_at_ms);
  const bool rpSettled = rpCompleteKnown &&
      adaptLinkRp2040SettledSince(update.completed_at_ms);
  snprintf(
      json, sizeof(json),
      "{\"portal\":\"adapt-esp32\",\"version\":2,"
      "\"active\":%s,\"wifiConfigured\":%s,\"provisioning\":%s,"
      "\"stationConnected\":%s,\"ssid\":\"%s\",\"hostname\":\"%s\","
      "\"ip\":\"%s\",\"rpc\":%s,"
      "\"rpUpdate\":%s,\"rpUpdateState\":\"%s\","
      "\"rpTrialActive\":%s,\"rpInstallLeaseActive\":%s,\"rpSettled\":%s,"
      "\"espUpdate\":%s,\"espUpdateState\":\"%s\","
      "\"espRunningVersion\":\"%s\",\"espRunningPartition\":\"%s\","
      "\"espRollbackSupported\":%s,\"espRollbackPending\":%s,"
      "\"espRollbackNotice\":%s,\"espRolledBackVersion\":\"%s\","
      "\"requests\":%lu,\"rpcSuccesses\":%lu,\"rpcFailures\":%lu}",
      snapshot.active ? "true" : "false",
      snapshot.wifi_configured ? "true" : "false",
      snapshot.provisioning ? "true" : "false",
      snapshot.station_connected ? "true" : "false",
      snapshot.ssid, snapshot.hostname,
      snapshot.station_connected ? ip : "",
      rpcHandler != nullptr ? "true" : "false",
      updateAvailable ? "true" : "false",
      adaptRp2040UpdateStateName(update.state),
      rpTrialActive ? "true" : "false",
      rpInstallLeaseActive ? "true" : "false",
      rpSettled ? "true" : "false",
      espUpdateAvailable ? "true" : "false",
      espUpdateState, espRunningVersion, espRunningPartition,
      espRollbackSupported ? "true" : "false",
      espRollbackPending ? "true" : "false",
      espRollbackNotice ? "true" : "false", espRolledBackVersion,
      static_cast<unsigned long>(snapshot.requests),
      static_cast<unsigned long>(snapshot.rpc_successes),
      static_cast<unsigned long>(snapshot.rpc_failures));
#else
  snprintf(
      json, sizeof(json),
      "{\"portal\":\"adapt-esp32\",\"version\":2,"
      "\"active\":%s,\"wifiConfigured\":%s,\"provisioning\":%s,"
      "\"stationConnected\":%s,\"ssid\":\"%s\",\"hostname\":\"%s\","
      "\"ip\":\"%s\",\"rpc\":%s,"
      "\"rpUpdate\":false,"
      "\"espUpdate\":%s,\"espUpdateState\":\"%s\","
      "\"espRunningVersion\":\"%s\",\"espRunningPartition\":\"%s\","
      "\"espRollbackSupported\":%s,\"espRollbackPending\":%s,"
      "\"espRollbackNotice\":%s,\"espRolledBackVersion\":\"%s\","
      "\"requests\":%lu,\"rpcSuccesses\":%lu,\"rpcFailures\":%lu}",
      snapshot.active ? "true" : "false",
      snapshot.wifi_configured ? "true" : "false",
      snapshot.provisioning ? "true" : "false",
      snapshot.station_connected ? "true" : "false",
      snapshot.ssid, snapshot.hostname,
      snapshot.station_connected ? ip : "",
      rpcHandler != nullptr ? "true" : "false",
      espUpdateAvailable ? "true" : "false",
      espUpdateState, espRunningVersion, espRunningPartition,
      espRollbackSupported ? "true" : "false",
      espRollbackPending ? "true" : "false",
      espRollbackNotice ? "true" : "false", espRolledBackVersion,
      static_cast<unsigned long>(snapshot.requests),
      static_cast<unsigned long>(snapshot.rpc_successes),
      static_cast<unsigned long>(snapshot.rpc_failures));
#endif
  httpd_resp_set_type(request, "application/json");
  httpd_resp_set_hdr(request, "Connection", "close");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  return httpd_resp_sendstr(request, json);
}

bool receiveBody(httpd_req_t* request, uint8_t* buffer,
                 size_t capacity, size_t* received) {
  if (request->content_len <= 0 ||
      static_cast<size_t>(request->content_len) > capacity) {
    return false;
  }
  size_t total = 0;
  while (total < static_cast<size_t>(request->content_len)) {
    const int result = httpd_req_recv(
        request, reinterpret_cast<char*>(buffer + total),
        static_cast<size_t>(request->content_len) - total);
    if (result <= 0) {
      return false;
    }
    total += static_cast<size_t>(result);
  }
  *received = total;
  return true;
}

int hexValue(char value) {
  if (value >= '0' && value <= '9') return value - '0';
  if (value >= 'a' && value <= 'f') return value - 'a' + 10;
  if (value >= 'A' && value <= 'F') return value - 'A' + 10;
  return -1;
}

bool decodeFormField(const char* body, size_t bodyLength, const char* field,
                     char* output, size_t capacity) {
  const size_t fieldLength = strlen(field);
  size_t position = 0;
  while (position < bodyLength) {
    const size_t segmentStart = position;
    while (position < bodyLength && body[position] != '&') {
      position++;
    }
    const size_t segmentEnd = position;
    if (position < bodyLength) position++;
    const char* equals = static_cast<const char*>(
        memchr(body + segmentStart, '=', segmentEnd - segmentStart));
    if (equals == nullptr ||
        static_cast<size_t>(equals - (body + segmentStart)) != fieldLength ||
        memcmp(body + segmentStart, field, fieldLength) != 0) {
      continue;
    }

    size_t written = 0;
    size_t source =
        static_cast<size_t>(equals - body) + 1;
    while (source < segmentEnd) {
      uint8_t decoded = static_cast<uint8_t>(body[source++]);
      if (decoded == '+') {
        decoded = ' ';
      } else if (decoded == '%') {
        if (source + 1 >= segmentEnd) return false;
        const int high = hexValue(body[source++]);
        const int low = hexValue(body[source++]);
        if (high < 0 || low < 0) return false;
        decoded = static_cast<uint8_t>((high << 4) | low);
      }
      if (decoded == 0 || decoded == '\r' || decoded == '\n' ||
          written + 1 >= capacity) {
        return false;
      }
      output[written++] = static_cast<char>(decoded);
    }
    output[written] = '\0';
    return true;
  }
  return false;
}

esp_err_t loginHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  const AdaptPortalStatus snapshot = adaptPortalStatus();
  if (!snapshot.active || snapshot.provisioning) {
    return sendText(request, "409 Conflict", "text/plain",
                    "Home-network Web Config is not active");
  }
  if (requestHasStationSession(request, responseCookie)) {
    httpd_resp_set_status(request, "303 See Other");
    httpd_resp_set_hdr(request, "Connection", "close");
    httpd_resp_set_hdr(request, "Location",
                       "/index.html?transport=esp32");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_sendstr(request, "");
  }

  uint8_t body[32] = {};
  size_t bodyLength = 0;
  if (!receiveBody(request, body, sizeof(body) - 1, &bodyLength)) {
    return sendText(request, "400 Bad Request", "text/plain",
                    "Invalid session code");
  }
  body[bodyLength] = '\0';
  char code[5] = {};
  if (!decodeFormField(
          reinterpret_cast<const char*>(body), bodyLength,
          "code", code, sizeof(code)) ||
      strlen(code) != 4) {
    return sendText(request, "400 Bad Request", "text/plain",
                    "Enter the four-character session code");
  }
  uint8_t candidate[2] = {};
  for (size_t index = 0; index < 2; ++index) {
    const int high = hexValue(code[index * 2]);
    const int low = hexValue(code[index * 2 + 1]);
    if (high < 0 || low < 0) {
      return sendText(request, "400 Bad Request", "text/plain",
                      "Session code must contain only 0-9 and A-F");
    }
    candidate[index] =
        static_cast<uint8_t>((high << 4) | low);
  }

  const LoginAttemptResult result =
      verifyStationAccessCode(candidate);
  if (result == LoginAttemptResult::RateLimited) {
    httpd_resp_set_hdr(request, "Retry-After", "1");
    return sendText(request, "429 Too Many Requests", "text/plain",
                    "Wait one second before trying again");
  }
  if (result == LoginAttemptResult::Locked) {
    return sendText(
        request, "423 Locked", "text/plain",
        "Too many attempts. Stop and restart Web Config for a new code");
  }
  if (result != LoginAttemptResult::Accepted) {
    return sendText(request, "401 Unauthorized", "text/plain",
                    "Incorrect session code");
  }

  markSessionActivity();
  setStationSessionCookie(request, responseCookie);
  httpd_resp_set_status(request, "303 See Other");
  httpd_resp_set_hdr(request, "Connection", "close");
  httpd_resp_set_hdr(request, "Location",
                     "/index.html?transport=esp32");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  return httpd_resp_sendstr(request, "");
}

esp_err_t wifiStatusHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  const AdaptPortalStatus snapshot = adaptPortalStatus();
  if (snapshot.provisioning &&
      !requestHasProvisioningSession(request, responseCookie)) {
    sendText(request, "401 Unauthorized", "text/plain",
             "Wi-Fi setup session required");
    return ESP_OK;
  }
  if (!snapshot.provisioning &&
      !requireStationSession(request, responseCookie)) {
    return ESP_OK;
  }
  char ip[16] = {};
  formatIp(snapshot.station_ip, ip, sizeof(ip));
  char json[384] = {};
  snprintf(
      json, sizeof(json),
      "{\"configured\":%s,\"provisioning\":%s,\"connecting\":%s,"
      "\"stationConnected\":%s,\"error\":%s,\"reason\":%u,"
      "\"detail\":\"%s\",\"ip\":\"%s\"}",
      snapshot.wifi_configured ? "true" : "false",
      snapshot.provisioning ? "true" : "false",
      snapshot.candidate_connecting ? "true" : "false",
      snapshot.station_connected ? "true" : "false",
      snapshot.provisioning_error ? "true" : "false",
      snapshot.provisioning_error_reason,
      snapshot.provisioning_error
          ? wifiFailureName(snapshot.provisioning_error_reason)
          : "",
      snapshot.station_connected ? ip : "");
  return sendText(request, "200 OK", "application/json", json);
}

esp_err_t wifiNetworksHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  const AdaptPortalStatus snapshot = adaptPortalStatus();
  if (!snapshot.provisioning ||
      !requestHasProvisioningSession(request, responseCookie)) {
    return sendText(request, "401 Unauthorized", "text/plain",
                    "Wi-Fi setup session required");
  }
  PortalWifiNetwork networks[kWifiScanLimit] = {};
  uint16_t count = 0;
  bool scanning = false;
  bool ready = false;
  esp_err_t scanError = ESP_OK;
  lockState();
  scanning = wifiScanStartRequested || wifiScanInProgress;
  ready = wifiScanReady;
  scanError = wifiScanError;
  count = wifiScanCount;
  memcpy(networks, wifiScanNetworks,
         count * sizeof(PortalWifiNetwork));
  unlockState();

  httpd_resp_set_type(request, "application/json");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  // One buffer, one send. A chunked reply cost three TCP segments per network
  // (TCP_NODELAY), each needing DRAM just after a scan, and on the owner's
  // phone (2026-11-12) the reply never arrived. Networks that do not fit are
  // left out; the page always offers manual entry.
  constexpr char kClose[] = "]}";
  char json[1280] = {};
  size_t length = static_cast<size_t>(snprintf(
      json, sizeof(json),
      "{\"scanning\":%s,\"ready\":%s,\"error\":%s,\"networks\":[",
      scanning ? "true" : "false", ready ? "true" : "false",
      scanError == ESP_OK ? "false" : "true"));

  bool first = true;
  for (uint16_t index = 0; index < count; ++index) {
    const size_t ssidLength = strnlen(
        reinterpret_cast<const char*>(networks[index].ssid),
        sizeof(networks[index].ssid));
    if (ssidLength == 0 || ssidLength > 32) {
      continue;
    }

    char escapedSsid[193] = {};
    if (!appendJsonEscapedSsid(networks[index].ssid, ssidLength,
                               escapedSsid, sizeof(escapedSsid))) {
      continue;
    }
    char item[320] = {};
    const int itemLength = snprintf(
        item, sizeof(item),
        "%s{\"ssid\":\"%s\",\"rssi\":%d,\"channel\":%u,"
        "\"security\":\"%s\",\"supported\":%s}",
        first ? "" : ",", escapedSsid, networks[index].rssi,
        networks[index].channel, wifiAuthName(networks[index].auth_mode),
        wifiAuthSupported(networks[index].auth_mode) ? "true" : "false");
    if (itemLength <= 0 || static_cast<size_t>(itemLength) >= sizeof(item)) {
      continue;
    }
    if (length + static_cast<size_t>(itemLength) + sizeof(kClose) >
        sizeof(json)) {
      break;
    }
    memcpy(json + length, item, static_cast<size_t>(itemLength));
    length += static_cast<size_t>(itemLength);
    first = false;
  }
  memcpy(json + length, kClose, sizeof(kClose));
  length += sizeof(kClose) - 1;
  const TickType_t sendStart = xTaskGetTickCount();
  const esp_err_t sent =
      httpd_resp_send(request, json, static_cast<ssize_t>(length));
  // Log the reply that carries results (the page stops polling after it) and
  // any failed send, so a phone that shows no list can be told apart from a
  // reply that never left.
  if (ready || scanError != ESP_OK || sent != ESP_OK) {
    ESP_LOGI(kTag, "Wi-Fi networks reply: %u bytes, %s after %u ms",
             static_cast<unsigned>(length),
             sent == ESP_OK ? "sent" : esp_err_to_name(sent),
             static_cast<unsigned>((xTaskGetTickCount() - sendStart) *
                                   portTICK_PERIOD_MS));
  }
  return sent;
}

esp_err_t wifiScanStartHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  const AdaptPortalStatus snapshot = adaptPortalStatus();
  if (!snapshot.provisioning ||
      !requestHasProvisioningSession(request, responseCookie)) {
    return sendText(request, "401 Unauthorized", "text/plain",
                    "Wi-Fi setup session required");
  }
  if (!snapshot.active || snapshot.candidate_connecting) {
    return sendText(request, "409 Conflict", "text/plain",
                    "Wi-Fi scan is unavailable while connecting");
  }
  lockState();
  const bool scanQuarantined = wifiScanCompletionQuarantined;
  unlockState();
  if (scanQuarantined) {
    return sendText(
        request, "503 Service Unavailable", "text/plain",
        "Prior Wi-Fi scan is still stopping; reconnect to setup");
  }
  const uint32_t nowMs =
      xTaskGetTickCount() * portTICK_PERIOD_MS;
  lockState();
  const bool throttled =
      lastWifiScanRequestMs != 0 &&
      (uint32_t)(nowMs - lastWifiScanRequestMs) <
          kWifiScanMinIntervalMs &&
      !wifiScanStartRequested && !wifiScanInProgress;
  if (throttled) {
    unlockState();
    return sendText(request, "429 Too Many Requests", "text/plain",
                    "Wait before scanning again");
  }
  if (!wifiScanStartRequested && !wifiScanInProgress) {
    lastWifiScanRequestMs = nowMs;
    if (++wifiScanGeneration == 0) {
      wifiScanGeneration = 1;
    }
    wifiScanRequestedGeneration = wifiScanGeneration;
    wifiScanStartRequested = true;
    wifiScanDonePending = false;
    wifiScanDoneGeneration = 0;
    wifiScanDoneResult = ESP_OK;
    wifiScanDoneId = 0;
    wifiScanAbortRequested = false;
    wifiScanAbortStartedAtMs = 0;
    wifiScanReady = false;
    wifiScanError = ESP_OK;
    wifiScanCount = 0;
    memset(wifiScanNetworks, 0, sizeof(wifiScanNetworks));
  }
  unlockState();
  return sendText(request, "202 Accepted", "application/json",
                  "{\"accepted\":true}");
}

esp_err_t wifiConfigHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  const AdaptPortalStatus snapshot = adaptPortalStatus();
  if (snapshot.provisioning &&
      !requestHasProvisioningSession(request, responseCookie)) {
    sendText(request, "401 Unauthorized", "text/plain",
             "Wi-Fi setup session required");
    return ESP_OK;
  }
  if (!snapshot.provisioning &&
      !requireStationSession(request, responseCookie)) {
    return ESP_OK;
  }
  if (!snapshot.active || !snapshot.provisioning) {
    return sendText(request, "409 Conflict", "text/plain",
                    "Wi-Fi provisioning is not active");
  }
  if (snapshot.candidate_connecting) {
    return sendText(request, "409 Conflict", "text/plain",
                    "Wi-Fi connection test is already running");
  }
  lockState();
  const bool scanBusy = wifiScanStartRequested || wifiScanInProgress;
  unlockState();
  if (scanBusy) {
    return sendText(request, "409 Conflict", "text/plain",
                    "Wait for the Wi-Fi scan to finish");
  }

  uint8_t body[384] = {};
  size_t bodyLength = 0;
  if (!receiveBody(request, body, sizeof(body) - 1, &bodyLength)) {
    return sendText(request, "400 Bad Request", "text/plain",
                    "invalid Wi-Fi setup request");
  }
  body[bodyLength] = '\0';

  char ssid[33] = {};
  char password[65] = {};
  if (!decodeFormField(
          reinterpret_cast<const char*>(body), bodyLength,
          "ssid", ssid, sizeof(ssid)) ||
      !decodeFormField(
          reinterpret_cast<const char*>(body), bodyLength,
          "password", password, sizeof(password)) ||
      !validCredentialLengths(strlen(ssid), strlen(password)) ||
      !validCredentialEncoding(password, strlen(password))) {
    return sendText(
        request, "400 Bad Request", "text/plain",
        "SSID must be 1-32 bytes; password must be blank, 8-63 bytes, or a 64-hex PSK");
  }
  // A blank password for a secured network fails before login with reason
  // 210, which read as an unsupported security mode (owner, 2026-11-10).
  PortalWifiNetwork scanned = {};
  if (password[0] == '\0' && findScannedNetwork(ssid, &scanned) &&
      scanned.auth_mode != WIFI_AUTH_OPEN &&
      scanned.auth_mode != WIFI_AUTH_OWE) {
    return sendText(request, "400 Bad Request", "text/plain",
                    "This network needs its Wi-Fi password");
  }

  lockState();
  memcpy(candidateSsid, ssid, sizeof(candidateSsid));
  memcpy(candidatePassword, password, sizeof(candidatePassword));
  candidateStartRequested = true;
  // Reserve the candidate slot before returning HTTP 202 so a second form
  // submission cannot replace credentials while the service task starts STA.
  statusSnapshot.candidate_connecting = true;
  statusSnapshot.provisioning_error = false;
  statusSnapshot.provisioning_error_reason = 0;
  lastWifiDisconnectReason = 0;
  unlockState();
  return sendText(request, "202 Accepted", "application/json",
                  "{\"accepted\":true}");
}

esp_err_t setReportHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  if (!requireStationSession(request, responseCookie)) {
    return ESP_OK;
  }
  if (firmwareUpdateMaintenanceActive()) {
    return sendText(request, "409 Conflict", "text/plain",
                    "firmware update maintenance is active");
  }
  uint8_t body[kReportSize + 1] = {};
  size_t length = 0;
  if (!receiveBody(request, body, sizeof(body), &length) || length < 2) {
    countRpc(false);
    return sendText(request, "400 Bad Request", "text/plain",
                    "report id and payload required");
  }

  size_t responseLength = 0;
  const bool ok = rpcHandler != nullptr &&
      rpcHandler(ADAPT_PORTAL_RPC_SET_REPORT, body[0], body + 1, length - 1,
                 nullptr, &responseLength, kRpcTimeoutMs);
  countRpc(ok);
  if (!ok) {
    return sendText(request, "504 Gateway Timeout", "text/plain",
                    "RP2040 report bridge timeout");
  }
  return sendText(request, "204 No Content", "text/plain", "");
}

esp_err_t getReportHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  if (!requireStationSession(request, responseCookie)) {
    return ESP_OK;
  }
  if (firmwareUpdateMaintenanceActive()) {
    return sendText(request, "409 Conflict", "text/plain",
                    "firmware update maintenance is active");
  }
  uint8_t body[1] = {};
  size_t length = 0;
  if (!receiveBody(request, body, sizeof(body), &length) || length != 1) {
    countRpc(false);
    return sendText(request, "400 Bad Request", "text/plain",
                    "report id required");
  }

  uint8_t response[kReportSize] = {};
  size_t responseLength = sizeof(response);
  const bool ok = rpcHandler != nullptr &&
      rpcHandler(ADAPT_PORTAL_RPC_GET_REPORT, body[0], nullptr, 0,
                 response, &responseLength, kRpcTimeoutMs);
  countRpc(ok);
  if (!ok) {
    return sendText(request, "504 Gateway Timeout", "text/plain",
                    "RP2040 report bridge timeout");
  }

  httpd_resp_set_type(request, "application/octet-stream");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  return httpd_resp_send(
      request, reinterpret_cast<const char*>(response), responseLength);
}

#if ADAPT_ESP32_RP2040_UPDATE
esp_err_t rp2040UpdateStatusHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  if (!requireStationOrRecovery(request, responseCookie, false)) {
    return ESP_OK;
  }
  return sendRp2040UpdateJson(request);
}

esp_err_t rp2040UpdateUploadHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  if (!requireStationOrRecovery(request, responseCookie, true)) {
    return ESP_OK;
  }
  if (esp32UpdateBlocksRp2040()) {
    return sendRp2040UpdateJson(
        request, "409 Conflict",
        "ESP32 firmware update is staged or active");
  }
  if (!adaptRp2040UpdateAvailable()) {
    return sendRp2040UpdateJson(request, "503 Service Unavailable");
  }
  if (request->content_len <= 0 ||
      !adaptRp2040UpdateBeginUpload(
          static_cast<size_t>(request->content_len))) {
    return sendRp2040UpdateJson(request, "409 Conflict");
  }

  uint8_t buffer[2048] = {};
  size_t remaining = static_cast<size_t>(request->content_len);
  uint8_t receiveTimeouts = 0;
  while (remaining != 0) {
    const size_t requested =
        remaining < sizeof(buffer) ? remaining : sizeof(buffer);
    const int received = httpd_req_recv(
        request, reinterpret_cast<char*>(buffer), requested);
    if (received == HTTPD_SOCK_ERR_TIMEOUT &&
        receiveTimeouts++ < kUploadReceiveTimeoutLimit) {
      continue;
    }
    if (received <= 0) {
      adaptRp2040UpdateAbortUpload("HTTP upload was interrupted");
      // ESP_FAIL closes the socket. Returning ESP_OK makes the server discard
      // the rest of the body first, another receive wait on a dead sender.
      sendRp2040UpdateJson(request, "400 Bad Request");
      return ESP_FAIL;
    }
    receiveTimeouts = 0;
    if (!adaptRp2040UpdateWriteUpload(
            buffer, static_cast<size_t>(received))) {
      adaptRp2040UpdateAbortUpload("HTTP upload was interrupted");
      return sendRp2040UpdateJson(request, "400 Bad Request");
    }
    remaining -= static_cast<size_t>(received);
    // The production BlueRetro target is unicore. A 2 KiB write can invoke
    // several SPIFFS garbage-collection passes near capacity; yield after each
    // bounded write so network and watchdog service remain responsive.
    vTaskDelay(1);
  }

  if (!adaptRp2040UpdateFinishUpload()) {
    return sendRp2040UpdateJson(request, "422 Unprocessable Entity");
  }
  return sendRp2040UpdateJson(request, "201 Created");
}

esp_err_t rp2040UpdateApplyHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  if (!requireStationSession(request, responseCookie)) {
    return ESP_OK;
  }
  if (esp32UpdateBlocksRp2040()) {
    return sendRp2040UpdateJson(
        request, "409 Conflict",
        "ESP32 firmware update is staged or active");
  }
  if (!adaptRp2040UpdateAvailable()) {
    return sendRp2040UpdateJson(request, "503 Service Unavailable");
  }
  if (!adaptRp2040UpdateArm()) {
    return sendRp2040UpdateJson(request, "409 Conflict");
  }
  return sendRp2040UpdateJson(request, "202 Accepted");
}

esp_err_t rp2040UpdateClearHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  if (!requireStationOrRecovery(request, responseCookie, true)) {
    return ESP_OK;
  }
  if (esp32UpdateBlocksRp2040()) {
    return sendRp2040UpdateJson(
        request, "409 Conflict",
        "ESP32 firmware update is staged or active");
  }
  if (!adaptRp2040UpdateAvailable()) {
    return sendRp2040UpdateJson(request, "503 Service Unavailable");
  }
  if (!adaptRp2040UpdateClear()) {
    return sendRp2040UpdateJson(request, "409 Conflict");
  }
  return sendRp2040UpdateJson(request);
}

// RP2040 recovery over SWD. Every text placed in this JSON is a fixed string
// from the firmware, so it needs no escaping.
esp_err_t sendRp2040SwdJson(httpd_req_t* request,
                            const char* httpStatus = "200 OK",
                            const char* error = "") {
  const AdaptRp2040SwdStatus swd = adaptRp2040SwdStatus();
  char json[640] = {};
  snprintf(
      json, sizeof(json),
      "{\"supported\":%s,\"state\":\"%s\",\"action\":\"%s\","
      "\"doneBytes\":%u,\"totalBytes\":%u,\"elapsedMs\":%u,"
      "\"result\":\"%s\",\"stage\":\"%s\",\"detail\":\"%s\","
      "\"dpidr\":\"0x%08X\",\"targetId\":\"0x%08X\",\"cpuid\":\"0x%08X\","
      "\"chipId\":\"0x%08X\",\"dhcsr\":\"0x%08X\",\"ctrlStat\":\"0x%08X\","
      "\"imageSize\":%u,\"imageCrc32\":\"0x%08X\",\"error\":\"%s\"}",
      adaptRp2040SwdSupported() ? "true" : "false",
      adaptRp2040SwdStateName(swd.state),
      adaptRp2040SwdActionName(swd.action),
      static_cast<unsigned>(swd.done_bytes),
      static_cast<unsigned>(swd.total_bytes),
      static_cast<unsigned>(swd.elapsed_ms), swd.result, swd.stage,
      swd.detail, static_cast<unsigned>(swd.dpidr),
      static_cast<unsigned>(swd.target_id),
      static_cast<unsigned>(swd.cpuid), static_cast<unsigned>(swd.chip_id),
      static_cast<unsigned>(swd.dhcsr),
      static_cast<unsigned>(swd.ctrl_stat),
      static_cast<unsigned>(swd.image_size),
      static_cast<unsigned>(swd.image_crc32), error);
  return sendText(request, httpStatus, "application/json", json);
}

esp_err_t rp2040SwdStatusHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  if (!requireStationOrRecovery(request, responseCookie, false)) {
    return ESP_OK;
  }
  return sendRp2040SwdJson(request);
}

// POST /api/v1/rp2040/swd?action=info|reset|bootsel|flash
esp_err_t rp2040SwdActionHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  if (!requireStationOrRecovery(request, responseCookie, true)) {
    return ESP_OK;
  }
  char query[48] = {};
  char actionText[16] = {};
  if (httpd_req_get_url_query_str(request, query, sizeof(query)) != ESP_OK ||
      httpd_query_key_value(query, "action", actionText,
                            sizeof(actionText)) != ESP_OK) {
    return sendRp2040SwdJson(request, "400 Bad Request", "action required");
  }
  const AdaptRp2040SwdAction action = adaptRp2040SwdParseAction(actionText);
  if (action == ADAPT_RP_SWD_ACTION_NONE) {
    return sendRp2040SwdJson(request, "400 Bad Request", "unknown action");
  }
  if (action == ADAPT_RP_SWD_ACTION_FLASH && esp32UpdateBlocksRp2040()) {
    return sendRp2040SwdJson(request, "409 Conflict",
                             "ESP32 firmware update is staged or active");
  }
  char error[48] = {};
  if (!adaptRp2040SwdStart(action, error, sizeof(error))) {
    return sendRp2040SwdJson(request, "409 Conflict", error);
  }
  return sendRp2040SwdJson(request, "202 Accepted");
}

// GET /api/v1/recovery, open to anyone who can reach the portal: whether
// this is a recovery portal and whether it accepts changes now.
esp_err_t recoveryStatusHandler(httpd_req_t* request) {
  countRequest();
  lockState();
  const bool recovery = recoveryLatched && statusSnapshot.active;
  const bool writable = recovery && recoveryWritable;
  unlockState();
  char json[96] = {};
  snprintf(json, sizeof(json),
           "{\"portal\":\"adapt-esp32\",\"recovery\":%s,\"writable\":%s}",
           recovery ? "true" : "false", writable ? "true" : "false");
  return sendText(request, "200 OK", "application/json", json);
}
#endif

#if ADAPT_ESP32_TEST_HOOKS
#include <stdlib.h>

// Test images only (env esp32-wroom-32d-blueretro-spistall, gate row U4,
// HW-09). While the RP2040 pulls an update over SPI it detaches its USB and
// reads no serial port, so nothing outside the unit can disturb the link.
// POST /api/v1/test/spi-stall?ms=N makes the SPI task queue no transaction
// for N ms (1-30000): READY stays inactive and the RP2040 sees a silent link.
volatile uint32_t testSpiStallUntilMs = 0;  // 0: no stall armed

uint32_t testHookNowMs() {
  return xTaskGetTickCount() * portTICK_PERIOD_MS;
}

esp_err_t testSpiStallHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  if (!requireStationSession(request, responseCookie)) {
    return ESP_OK;
  }
  char query[32] = {};
  char msText[8] = {};
  if (httpd_req_get_url_query_str(request, query, sizeof(query)) != ESP_OK ||
      httpd_query_key_value(query, "ms", msText, sizeof(msText)) != ESP_OK) {
    return sendText(request, "400 Bad Request", "text/plain", "ms required");
  }
  char* end = nullptr;
  const unsigned long ms = strtoul(msText, &end, 10);
  if (end == msText || *end != '\0' || ms == 0 || ms > 30000) {
    return sendText(request, "400 Bad Request", "text/plain",
                    "ms must be 1-30000");
  }
  uint32_t until = testHookNowMs() + static_cast<uint32_t>(ms);
  if (until == 0) until = 1;
  testSpiStallUntilMs = until;
  char reply[32] = {};
  snprintf(reply, sizeof(reply), "{\"stallMs\":%lu}", ms);
  return sendText(request, "202 Accepted", "application/json", reply);
}
#endif

#if ADAPT_ESP32_SELF_UPDATE
esp_err_t esp32UpdateStatusHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  if (!requireStationSession(request, responseCookie)) {
    return ESP_OK;
  }
  return sendEsp32UpdateJson(request);
}

esp_err_t esp32UpdateUploadHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  if (!requireStationSession(request, responseCookie)) {
    return ESP_OK;
  }
  if (esp32UpdateBlocksRp2040()) {
    return sendEsp32UpdateJson(
        request, "409 Conflict",
        "ESP32 firmware update is already staged or active");
  }
#if ADAPT_ESP32_RP2040_UPDATE
  if (rp2040UpdateBlocksEsp32()) {
    return sendEsp32UpdateJson(
        request, "409 Conflict",
        "RP2040 firmware update is staged or active");
  }
#endif
  if (request->content_len <= 0 ||
      !adaptEsp32UpdateBeginUpload(
          static_cast<size_t>(request->content_len))) {
    return sendEsp32UpdateJson(request, "409 Conflict");
  }

  uint8_t buffer[2048] = {};
  size_t remaining = static_cast<size_t>(request->content_len);
  size_t bytesSinceYield = 0;
  uint8_t receiveTimeouts = 0;
  while (remaining != 0) {
    const size_t requested =
        remaining < sizeof(buffer) ? remaining : sizeof(buffer);
    const int received = httpd_req_recv(
        request, reinterpret_cast<char*>(buffer), requested);
    if (received == HTTPD_SOCK_ERR_TIMEOUT &&
        receiveTimeouts++ < kUploadReceiveTimeoutLimit) {
      continue;
    }
    if (received <= 0) {
      adaptEsp32UpdateAbortUpload("HTTP upload was interrupted");
      // ESP_FAIL closes the socket instead of discarding the rest of the body.
      sendEsp32UpdateJson(request, "400 Bad Request");
      return ESP_FAIL;
    }
    receiveTimeouts = 0;
    if (!adaptEsp32UpdateWriteUpload(
            buffer, static_cast<size_t>(received))) {
      return sendEsp32UpdateJson(request, "400 Bad Request");
    }
    bytesSinceYield += static_cast<size_t>(received);
    remaining -= static_cast<size_t>(received);
    // ESP-IDF erases and writes the inactive slot synchronously. A scheduler
    // tick is 10 ms in this unicore build, so yielding after every 2 KiB adds
    // more than seven seconds to a production image and increases the chance
    // of a TCP receive timeout. Keep the yield bounded but amortize it across
    // four small flash writes.
    if (bytesSinceYield >= kEsp32UploadYieldBytes || remaining == 0) {
      bytesSinceYield = 0;
      vTaskDelay(1);
    }
  }

  if (!adaptEsp32UpdateFinishUpload()) {
    return sendEsp32UpdateJson(request, "422 Unprocessable Entity");
  }
  return sendEsp32UpdateJson(request, "201 Created");
}

esp_err_t esp32UpdateApplyHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  if (!requireStationSession(request, responseCookie)) {
    return ESP_OK;
  }
#if ADAPT_ESP32_RP2040_UPDATE
  if (rp2040UpdateBlocksEsp32()) {
    return sendEsp32UpdateJson(
        request, "409 Conflict",
        "RP2040 firmware update is staged or active");
  }
#endif
  if (!adaptEsp32UpdateApply()) {
    return sendEsp32UpdateJson(request, "409 Conflict");
  }
  return sendEsp32UpdateJson(request, "202 Accepted");
}

esp_err_t esp32UpdateClearHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  if (!requireStationSession(request, responseCookie)) {
    return ESP_OK;
  }
#if ADAPT_ESP32_RP2040_UPDATE
  if (rp2040UpdateBlocksEsp32()) {
    return sendEsp32UpdateJson(
        request, "409 Conflict",
        "RP2040 firmware update is staged or active");
  }
#endif
  if (!adaptEsp32UpdateClear()) {
    return sendEsp32UpdateJson(request, "409 Conflict");
  }
  return sendEsp32UpdateJson(request);
}

// Clears the ESP32 rollback notice from the page. An RP2040 that predates
// the bridge heartbeat cannot relay the adapter's OK.
esp_err_t esp32UpdateNoticeDismissHandler(httpd_req_t* request) {
  ResponseCookieHeader responseCookie = {};
  countRequest();
  if (!requireStationSession(request, responseCookie)) {
    return ESP_OK;
  }
  if (!adaptEsp32UpdateAcknowledgeRollbackNotice()) {
    return sendEsp32UpdateJson(
        request, "503 Service Unavailable",
        "ESP32 rollback notice could not be cleared");
  }
  return sendEsp32UpdateJson(request);
}
#endif

esp_err_t captiveHandler(httpd_req_t* request) {
  const AdaptPortalStatus snapshot = adaptPortalStatus();
  httpd_resp_set_status(request, "302 Found");
  httpd_resp_set_hdr(
      request, "Location", snapshot.provisioning ? kPortalUrl : "/");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  return httpd_resp_sendstr(request, "");
}

bool registerHandler(const char* uri, httpd_method_t method,
                     esp_err_t (*handler)(httpd_req_t*)) {
  const httpd_uri_t descriptor = {
      .uri = uri,
      .method = method,
      .handler = handler,
      .user_ctx = nullptr,
  };
  return httpd_register_uri_handler(server, &descriptor) == ESP_OK;
}

esp_err_t configureHttpSocket(httpd_handle_t, int socketFd) {
  const int enabled = 1;
  if (setsockopt(socketFd, IPPROTO_TCP, TCP_NODELAY,
                 &enabled, sizeof(enabled)) != 0) {
    ESP_LOGW(kTag, "Could not enable TCP_NODELAY on portal socket");
  }
  // During Wi-Fi setup DRAM can run out, and a blocked send or receive then
  // waits for memory that only this server's other sockets would free. After
  // a scan on the owner's phone (2026-11-12, largest DRAM block 288 bytes) the
  // one server task handled nothing for 39 s, until two sends failed with a
  // reset, so the page's scan and Connect requests timed out; on a later run
  // it went quiet after a send timed out. Setup has no uploads and does not
  // need the 120 s upload allowance: fail the socket instead.
  if (adaptPortalStatus().provisioning) {
    timeval setupWait = {};
    setupWait.tv_sec = kSetupSocketWaitSeconds;
    if (setsockopt(socketFd, SOL_SOCKET, SO_SNDTIMEO,
                   &setupWait, sizeof(setupWait)) != 0 ||
        setsockopt(socketFd, SOL_SOCKET, SO_RCVTIMEO,
                   &setupWait, sizeof(setupWait)) != 0) {
      ESP_LOGW(kTag, "Could not shorten the setup socket timeouts");
    }
  }
  // A transient option failure must not make the whole portal unavailable.
  return ESP_OK;
}

bool startHttpServer() {
  if (server != nullptr) {
    return true;
  }
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  // Three of these are the RP2040 SWD status and action endpoints and the
  // recovery status.
#if ADAPT_ESP32_SELF_UPDATE
  config.max_uri_handlers = 28;
#else
  config.max_uri_handlers = 24;
#endif
#if ADAPT_ESP32_TEST_HOOKS
  config.max_uri_handlers += 1;  // the test images' SPI stall route
#endif
  config.max_open_sockets = 5;
  config.stack_size = 8192;
  // Firmware writes can hold this single-core target in flash operations long
  // enough for an otherwise healthy upload socket to look idle. Never let a
  // background dashboard request evict that active socket; reject the new
  // connection instead, and allow bounded TCP stalls to recover.
  config.lru_purge_enable = false;
  config.recv_wait_timeout = kHttpSocketWaitSeconds;
  config.send_wait_timeout = kHttpSocketWaitSeconds;
  config.open_fn = configureHttpSocket;
  if (httpd_start(&server, &config) != ESP_OK) {
    server = nullptr;
    applyWifiPowerSavePolicy();
    return false;
  }

  const bool ok =
      registerHandler("/", HTTP_GET, rootHandler) &&
      registerHandler("/index.html", HTTP_GET, indexHandler) &&
      registerHandler("/login", HTTP_POST, loginHandler) &&
      registerHandler("/api/v1/status", HTTP_GET, statusHandler) &&
      registerHandler(
          "/api/v1/wifi/status", HTTP_GET, wifiStatusHandler) &&
      registerHandler(
          "/api/v1/wifi/networks", HTTP_GET, wifiNetworksHandler) &&
      registerHandler(
          "/api/v1/wifi/scan", HTTP_POST, wifiScanStartHandler) &&
      registerHandler(
          "/api/v1/wifi/config", HTTP_POST, wifiConfigHandler) &&
      registerHandler("/api/v1/report/set", HTTP_POST, setReportHandler) &&
      registerHandler("/api/v1/report/get", HTTP_POST, getReportHandler) &&
#if ADAPT_ESP32_RP2040_UPDATE
      registerHandler(
          "/api/v1/rp2040/update", HTTP_GET,
          rp2040UpdateStatusHandler) &&
      registerHandler(
          "/api/v1/rp2040/update", HTTP_PUT,
          rp2040UpdateUploadHandler) &&
      registerHandler(
          "/api/v1/rp2040/update/apply", HTTP_POST,
          rp2040UpdateApplyHandler) &&
      registerHandler(
          "/api/v1/rp2040/update", HTTP_DELETE,
          rp2040UpdateClearHandler) &&
      registerHandler(
          "/api/v1/rp2040/swd", HTTP_GET, rp2040SwdStatusHandler) &&
      registerHandler(
          "/api/v1/rp2040/swd", HTTP_POST, rp2040SwdActionHandler) &&
      registerHandler(
          "/api/v1/recovery", HTTP_GET, recoveryStatusHandler) &&
#endif
#if ADAPT_ESP32_TEST_HOOKS
      registerHandler(
          "/api/v1/test/spi-stall", HTTP_POST, testSpiStallHandler) &&
#endif
#if ADAPT_ESP32_SELF_UPDATE
      registerHandler(
          "/api/v1/esp32/update", HTTP_GET,
          esp32UpdateStatusHandler) &&
      registerHandler(
          "/api/v1/esp32/update", HTTP_PUT,
          esp32UpdateUploadHandler) &&
      registerHandler(
          "/api/v1/esp32/update/apply", HTTP_POST,
          esp32UpdateApplyHandler) &&
      registerHandler(
          "/api/v1/esp32/update", HTTP_DELETE,
          esp32UpdateClearHandler) &&
      registerHandler(
          "/api/v1/esp32/update/notice", HTTP_DELETE,
          esp32UpdateNoticeDismissHandler) &&
#endif
      registerHandler("/generate_204", HTTP_GET, captiveHandler) &&
      registerHandler("/hotspot-detect.html", HTTP_GET, captiveHandler) &&
      registerHandler("/ncsi.txt", HTTP_GET, captiveHandler) &&
      registerHandler("/connecttest.txt", HTTP_GET, captiveHandler) &&
      registerHandler("/canonical.html", HTTP_GET, captiveHandler);
  if (!ok) {
    httpd_stop(server);
    server = nullptr;
    applyWifiPowerSavePolicy();
    return false;
  }
  applyWifiPowerSavePolicy();
  return true;
}

bool initializeWifi() {
  if (wifiInitialized) {
    return true;
  }
  const esp_err_t netifResult = esp_netif_init();
  if (netifResult != ESP_OK &&
      netifResult != ESP_ERR_INVALID_STATE) {
    return false;
  }
  const esp_err_t eventResult = esp_event_loop_create_default();
  if (eventResult != ESP_OK && eventResult != ESP_ERR_INVALID_STATE) {
    return false;
  }
  wifiApNetif = esp_netif_create_default_wifi_ap();
  if (wifiApNetif == nullptr) {
    return false;
  }
  wifiStaNetif = esp_netif_create_default_wifi_sta();
  if (wifiStaNetif == nullptr) {
    esp_netif_destroy_default_wifi(wifiApNetif);
    wifiApNetif = nullptr;
    return false;
  }
  if (statusSnapshot.hostname[0] != '\0') {
    const esp_err_t hostnameResult =
        esp_netif_set_hostname(wifiStaNetif, statusSnapshot.hostname);
    if (hostnameResult != ESP_OK) {
      ESP_LOGW(kTag, "Could not set station hostname: %s",
               esp_err_to_name(hostnameResult));
    }
  }
  // The ESP-IDF default 192.168.4.0/24 network commonly collides with an
  // existing LAN/VLAN. When Windows changes route priority, a still-open
  // portal page can otherwise send configuration requests to that LAN host.
  // Use a product-specific private subnet before the AP interface starts.
  esp_netif_ip_info_t ipInfo = {};
  ipInfo.ip.addr = ESP_IP4TOADDR(10, 77, 0, 1);
  ipInfo.gw.addr = ESP_IP4TOADDR(10, 77, 0, 1);
  ipInfo.netmask.addr = ESP_IP4TOADDR(255, 255, 255, 0);
  const esp_err_t dhcpStopResult = esp_netif_dhcps_stop(wifiApNetif);
  if (dhcpStopResult != ESP_OK &&
      dhcpStopResult != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
    ESP_LOGE(kTag, "Could not stop SoftAP DHCP server: %s",
             esp_err_to_name(dhcpStopResult));
    esp_netif_destroy_default_wifi(wifiApNetif);
    esp_netif_destroy_default_wifi(wifiStaNetif);
    wifiApNetif = nullptr;
    wifiStaNetif = nullptr;
    return false;
  }
  const esp_err_t ipResult = esp_netif_set_ip_info(wifiApNetif, &ipInfo);
  if (ipResult != ESP_OK) {
    ESP_LOGE(kTag, "Could not configure SoftAP address: %s",
             esp_err_to_name(ipResult));
    esp_netif_destroy_default_wifi(wifiApNetif);
    esp_netif_destroy_default_wifi(wifiStaNetif);
    wifiApNetif = nullptr;
    wifiStaNetif = nullptr;
    return false;
  }
  const esp_err_t dhcpStartResult = esp_netif_dhcps_start(wifiApNetif);
  if (dhcpStartResult != ESP_OK &&
      dhcpStartResult != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
    ESP_LOGE(kTag, "Could not arm SoftAP DHCP server: %s",
             esp_err_to_name(dhcpStartResult));
    esp_netif_destroy_default_wifi(wifiApNetif);
    esp_netif_destroy_default_wifi(wifiStaNetif);
    wifiApNetif = nullptr;
    wifiStaNetif = nullptr;
    return false;
  }
  const wifi_init_config_t wifiConfig = WIFI_INIT_CONFIG_DEFAULT();
  if (esp_wifi_init(&wifiConfig) != ESP_OK) {
    esp_netif_destroy_default_wifi(wifiApNetif);
    esp_netif_destroy_default_wifi(wifiStaNetif);
    wifiApNetif = nullptr;
    wifiStaNetif = nullptr;
    return false;
  }
  if (esp_event_handler_instance_register(
          WIFI_EVENT, ESP_EVENT_ANY_ID, wifiEventHandler, nullptr,
          &wifiEventInstance) != ESP_OK) {
    esp_wifi_deinit();
    esp_netif_destroy_default_wifi(wifiApNetif);
    esp_netif_destroy_default_wifi(wifiStaNetif);
    wifiApNetif = nullptr;
    wifiStaNetif = nullptr;
    return false;
  }
  esp_wifi_set_storage(WIFI_STORAGE_RAM);
  wifiInitialized = true;
  return true;
}

void buildCredentials(uint8_t displayToken[6], char ssid[33],
                      char password[16]) {
  esp_fill_random(displayToken, 6);
  // Windows caches WPA and DHCP state by SSID. Give every portal session its
  // own independent network identity because every session also receives a
  // fresh PSK. Keep the SSID bytes disjoint from the password bytes so the
  // broadcast name does not disclose any password entropy.
  snprintf(ssid, 33, "Adapt-Modern2USB-%02X%02X",
           displayToken[0], displayToken[1]);
  snprintf(password, 16, "A%02X%02X%02X%02X",
           displayToken[2], displayToken[3],
           displayToken[4], displayToken[5]);
}

void stopHttpServer() {
  if (server != nullptr) {
    httpd_stop(server);
    server = nullptr;
  }
  applyWifiPowerSavePolicy();
}

bool softApNetworkReady() {
  bool apStarted = false;
  lockState();
  apStarted = wifiApStarted;
  unlockState();
  if (!wifiStarted || !apStarted || wifiApNetif == nullptr ||
      (activeWifiMode != WIFI_MODE_AP &&
       activeWifiMode != WIFI_MODE_APSTA)) {
    return false;
  }

  wifi_mode_t driverMode = WIFI_MODE_NULL;
  esp_netif_ip_info_t ipInfo = {};
  esp_netif_dhcp_status_t dhcpStatus = ESP_NETIF_DHCP_INIT;
  return esp_wifi_get_mode(&driverMode) == ESP_OK &&
      (driverMode == WIFI_MODE_AP || driverMode == WIFI_MODE_APSTA) &&
      esp_netif_is_netif_up(wifiApNetif) &&
      esp_netif_get_ip_info(wifiApNetif, &ipInfo) == ESP_OK &&
      ipInfo.ip.addr == ESP_IP4TOADDR(10, 77, 0, 1) &&
      ipInfo.gw.addr == ESP_IP4TOADDR(10, 77, 0, 1) &&
      ipInfo.netmask.addr == ESP_IP4TOADDR(255, 255, 255, 0) &&
      esp_netif_dhcps_get_status(wifiApNetif, &dhcpStatus) == ESP_OK &&
      dhcpStatus == ESP_NETIF_DHCP_STARTED;
}

bool waitForPendingApStop() {
  lockState();
  const bool pending = wifiApStopPending;
  const uint32_t pendingSequence = wifiApStopPendingSequence;
  unlockState();
  if (!pending) {
    return true;
  }

  const TickType_t started = xTaskGetTickCount();
  while (xTaskGetTickCount() - started <
         pdMS_TO_TICKS(kWifiApStopTimeoutMs)) {
    lockState();
    const bool stopped =
        !wifiApStarted && wifiApStopSequence != pendingSequence;
    if (stopped) {
      wifiApStopPending = false;
    }
    unlockState();
    if (stopped) {
      return true;
    }
    vTaskDelay(1);
  }
  ESP_LOGE(kTag, "SoftAP stop event timed out");
  return false;
}

bool stopWifi() {
  if (!wifiInitialized) {
    activeWifiMode = WIFI_MODE_NULL;
    lastWifiPowerSaveMode = -1;
    lockState();
    wifiApStarted = false;
    wifiApStopPending = false;
    unlockState();
    return true;
  }
  if (!waitForPendingApStop()) {
    return false;
  }
  if (!wifiStarted) {
    activeWifiMode = WIFI_MODE_NULL;
    lastWifiPowerSaveMode = -1;
    lockState();
    wifiApStarted = false;
    wifiScanCompletionQuarantined = false;
    unlockState();
    return true;
  }

  bool waitForApStop = false;
  uint32_t apStopSequence = 0;
  lockState();
  waitForApStop = wifiApStarted;
  apStopSequence = wifiApStopSequence;
  unlockState();

  esp_wifi_disconnect();
  const esp_err_t stopResult = esp_wifi_stop();
  if (stopResult != ESP_OK) {
    ESP_LOGE(kTag, "Wi-Fi stop failed: %s",
             esp_err_to_name(stopResult));
    return false;
  }
  wifiStarted = false;
  activeWifiMode = WIFI_MODE_NULL;
  lastWifiPowerSaveMode = -1;
  if (waitForApStop) {
    lockState();
    wifiApStopPending = true;
    wifiApStopPendingSequence = apStopSequence;
    unlockState();
    if (!waitForPendingApStop()) return false;
  }

  lockState();
  wifiApStarted = false;
  wifiScanCompletionQuarantined = false;
  unlockState();
  return true;
}

bool configureStation(const char* ssid, const char* password) {
  wifi_config_t config = {};
  const size_t ssidLength = strlen(ssid);
  const size_t passwordLength = strlen(password);
  if (!validCredentialLengths(ssidLength, passwordLength) ||
      !validCredentialEncoding(password, passwordLength)) {
    return false;
  }
  memcpy(config.sta.ssid, ssid, ssidLength);
  memcpy(config.sta.password, password, passwordLength);
  config.sta.threshold.authmode =
      passwordLength == 0 ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
  config.sta.pmf_cfg.capable = true;
  config.sta.pmf_cfg.required = false;
  // Join the strongest access point carrying this network. The default fast
  // scan joins the first one it meets stepping up from channel 1, which on a
  // home network with several access points kept the adapter on a weak one
  // that it then kept leaving and rejoining (known issue 9, 2026-11-15).
  config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
  config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
  return esp_wifi_set_config(WIFI_IF_STA, &config) == ESP_OK;
}

bool startSavedStation() {
  if (!savedCredentialsValid || !initializeWifi()) {
    return false;
  }
  if (wifiStarted && activeWifiMode == WIFI_MODE_STA) {
    if ((uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS -
                   lastStationConnectAttemptMs) >= kStationReconnectMs) {
      esp_wifi_connect();
      lastStationConnectAttemptMs =
          xTaskGetTickCount() * portTICK_PERIOD_MS;
    }
    applyWifiPowerSavePolicy();
    return true;
  }

  if (!stopWifi()) {
    return false;
  }
  if (esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK ||
      !configureStation(savedSsid, savedPassword) ||
      esp_wifi_start() != ESP_OK) {
    stopWifi();
    return false;
  }
  wifiStarted = true;
  activeWifiMode = WIFI_MODE_STA;
  esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
  applyWifiPowerSavePolicy();
  const esp_err_t connectResult = esp_wifi_connect();
  lastStationConnectAttemptMs =
      xTaskGetTickCount() * portTICK_PERIOD_MS;
  if (connectResult != ESP_OK) {
    ESP_LOGW(kTag, "Home Wi-Fi connection start failed: %s",
             esp_err_to_name(connectResult));
  }
  setCoexistencePreference(ESP_COEX_PREFER_BALANCE);
  return true;
}

bool startProvisioningNetwork(const char* ssid, const char* password) {
  if (!initializeWifi()) {
    return false;
  }
  if (!stopWifi()) {
    return false;
  }

  wifi_config_t apConfig = {};
  strncpy(reinterpret_cast<char*>(apConfig.ap.ssid), ssid,
          sizeof(apConfig.ap.ssid) - 1);
  apConfig.ap.ssid_len = strlen(ssid);
  strncpy(reinterpret_cast<char*>(apConfig.ap.password), password,
          sizeof(apConfig.ap.password) - 1);
  apConfig.ap.channel = 1;
  apConfig.ap.authmode = WIFI_AUTH_WPA2_PSK;
  apConfig.ap.max_connection = 2;
  apConfig.ap.pmf_cfg.required = false;

  uint32_t apStartSequence = 0;
  uint32_t apStopSequence = 0;
  lockState();
  wifiApStarted = false;
  apStartSequence = wifiApStartSequence;
  apStopSequence = wifiApStopSequence;
  unlockState();
  // Setup runs in AP+STA from start to handoff. Scans and the candidate
  // connection both need the station interface, and turning it on later,
  // with a phone attached and the page loaded, failed with ESP_ERR_NO_MEM on
  // the bench (2026-11-10). Its driver memory is taken here, before any
  // client, and setup never switches modes again. The station starts with
  // no network, so it stays idle until a candidate is tried.
  wifi_config_t idleStation = {};
  if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK ||
      esp_wifi_set_config(WIFI_IF_AP, &apConfig) != ESP_OK ||
      esp_wifi_set_config(WIFI_IF_STA, &idleStation) != ESP_OK ||
      esp_wifi_start() != ESP_OK) {
    logWifiHeap("setup start failed");
    stopWifi();
    return false;
  }
  wifiStarted = true;
  activeWifiMode = WIFI_MODE_APSTA;
  esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20);
  setCoexistencePreference(ESP_COEX_PREFER_WIFI);
  const TickType_t startTick = xTaskGetTickCount();
  bool apReady = false;
  bool unexpectedStop = false;
  while (xTaskGetTickCount() - startTick <
         pdMS_TO_TICKS(kWifiApStartTimeoutMs)) {
    lockState();
    const bool startEvent =
        wifiApStarted && wifiApStartSequence != apStartSequence;
    // ESP-IDF can deliver the tail of the preceding stop before this
    // generation's AP_START. That does not invalidate the new AP. Only fail
    // when a new AP_START has occurred and the current event state is stopped.
    unexpectedStop =
        !wifiApStarted &&
        wifiApStartSequence != apStartSequence &&
        wifiApStopSequence != apStopSequence;
    unlockState();
    if (unexpectedStop) {
      break;
    }
    if (startEvent && softApNetworkReady()) {
      apReady = true;
      break;
    }
    vTaskDelay(1);
  }
  if (!apReady) {
    if (unexpectedStop) {
      ESP_LOGE(kTag, "SoftAP stopped during startup");
    } else {
      ESP_LOGE(kTag, "SoftAP network readiness timed out");
    }
    stopWifi();
    return false;
  }
  return true;
}

// Logs what the last setup scan saw for the network being tried, and what
// kind of password arrived (never the name or the password), so a failed
// Connect shows the router's security mode and signal.
void logCandidateScanEntry() {
  PortalWifiNetwork entry = {};
  const bool found = findScannedNetwork(candidateSsid, &entry);
  if (found) {
    ESP_LOGI(kTag, "Wi-Fi candidate in last scan: security=%s channel=%u rssi=%d",
             wifiAuthName(entry.auth_mode),
             static_cast<unsigned>(entry.channel),
             static_cast<int>(entry.rssi));
  } else {
    ESP_LOGI(kTag, "Wi-Fi candidate not in the last scan");
  }
  const size_t passwordLength =
      strnlen(candidatePassword, sizeof(candidatePassword));
  bool outsideAscii = false;
  for (size_t index = 0; index < passwordLength; ++index) {
    const uint8_t value = static_cast<uint8_t>(candidatePassword[index]);
    if (value < 0x20 || value > 0x7E) outsideAscii = true;
  }
  ESP_LOGI(kTag, "Wi-Fi candidate password: %s%s",
           passwordLength == 0 ? "none"
               : passwordLength == 64 ? "64-hex PSK" : "passphrase",
           outsideAscii ? ", has non-ASCII characters" : "");
}

bool startCandidateStation() {
  if (!wifiStarted ||
      (!headlessProvisioning && activeWifiMode != WIFI_MODE_APSTA) ||
      (headlessProvisioning && activeWifiMode != WIFI_MODE_STA)) {
    return false;
  }
  if (!configureStation(candidateSsid, candidatePassword)) {
    return false;
  }
  esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
  applyWifiPowerSavePolicy();
  logCandidateScanEntry();
  logWifiHeap("candidate start");
  lockState();
  lastWifiDisconnectReason = 0;
  wifiDisconnectCount = 0;
  unlockState();
  const esp_err_t connectResult = esp_wifi_connect();
  if (connectResult != ESP_OK) {
    ESP_LOGW(kTag, "Candidate Wi-Fi connect failed to start: %s",
             esp_err_to_name(connectResult));
    return false;
  }
  candidateStartedAtMs =
      xTaskGetTickCount() * portTICK_PERIOD_MS;
  candidateConnectedAtMs = 0;
  lockState();
  statusSnapshot.candidate_connecting = true;
  statusSnapshot.provisioning_error = false;
  statusSnapshot.provisioning_error_reason = 0;
  unlockState();
  return true;
}

void failCandidateConnection() {
  lockState();
  const uint16_t failureReason = lastWifiDisconnectReason;
  const uint16_t disconnects = wifiDisconnectCount;
  unlockState();
  ESP_LOGW(kTag, "Candidate home Wi-Fi failed: reason=%u disconnects=%u",
           static_cast<unsigned>(failureReason),
           static_cast<unsigned>(disconnects));
  logWifiHeap("candidate failed");
  esp_wifi_disconnect();
  if (headlessProvisioning) {
    stopWifi();
    headlessProvisioning = false;
  } else if (wifiStarted) {
    // Setup stays in AP+STA (startProvisioningNetwork). Drop the tried
    // network from the driver so no copy of its password stays there.
    wifi_config_t idleStation = {};
    const esp_err_t clearResult =
        esp_wifi_set_config(WIFI_IF_STA, &idleStation);
    if (clearResult != ESP_OK) {
      ESP_LOGW(kTag, "Could not clear the candidate network: %s",
               esp_err_to_name(clearResult));
    }
  }
  memset(candidateSsid, 0, sizeof(candidateSsid));
  memset(candidatePassword, 0, sizeof(candidatePassword));
  candidateStartedAtMs = 0;
  candidateConnectedAtMs = 0;
  lockState();
  statusSnapshot.candidate_connecting = false;
  statusSnapshot.station_connected = false;
  statusSnapshot.provisioning_error = true;
  statusSnapshot.provisioning_error_reason = failureReason;
  statusSnapshot.wifi_configured = savedCredentialsValid;
  unlockState();
}

void resetWifiScanState(bool stopDriver) {
  lockState();
  const bool wasInProgress = wifiScanInProgress;
  wifiScanStartRequested = false;
  wifiScanInProgress = false;
  wifiScanDriverStarted = false;
  wifiScanDonePending = false;
  wifiScanAbortRequested = false;
  wifiScanCompletionQuarantined = stopDriver && wasInProgress;
  if (++wifiScanGeneration == 0) {
    wifiScanGeneration = 1;
  }
  wifiScanRequestedGeneration = 0;
  wifiScanActiveGeneration = 0;
  wifiScanDoneGeneration = 0;
  wifiScanDoneResult = ESP_OK;
  wifiScanDoneId = 0;
  wifiScanReady = false;
  wifiScanError = ESP_OK;
  wifiScanStartedAtMs = 0;
  wifiScanAbortStartedAtMs = 0;
  lastWifiScanRequestMs = 0;
  wifiScanCount = 0;
  memset(wifiScanNetworks, 0, sizeof(wifiScanNetworks));
  unlockState();
  if (stopDriver && wasInProgress && wifiStarted) {
    if (esp_wifi_scan_stop() != ESP_OK) {
      lockState();
      wifiScanCompletionQuarantined = false;
      unlockState();
    }
    esp_wifi_clear_ap_list();
  }
}

void finishProvisioningScan(uint32_t generation, esp_err_t scanResult) {
  lockState();
  const bool current =
      generation != 0 && generation == wifiScanActiveGeneration;
  unlockState();
  if (!current) {
    return;
  }
  memset(wifiScanDriverRecords, 0, sizeof(wifiScanDriverRecords));
  memset(wifiScanUniqueNetworks, 0, sizeof(wifiScanUniqueNetworks));
  uint16_t available = 0;
  uint16_t count = 0;
  esp_err_t recordsResult = scanResult;
  if (scanResult == ESP_OK) {
    recordsResult = esp_wifi_scan_get_ap_num(&available);
    count = available > kWifiScanLimit ? kWifiScanLimit : available;
    if (recordsResult == ESP_OK && count > 0) {
      recordsResult =
          esp_wifi_scan_get_ap_records(&count, wifiScanDriverRecords);
    }
  }
  esp_wifi_clear_ap_list();
  // Setup stays in AP+STA (startProvisioningNetwork), so there is no mode to
  // restore here.

  uint16_t uniqueCount = 0;
  if (scanResult == ESP_OK && recordsResult == ESP_OK) {
    for (uint16_t index = 0;
         index < count && uniqueCount < kWifiScanLimit; ++index) {
      const size_t ssidLength = strnlen(
          reinterpret_cast<const char*>(wifiScanDriverRecords[index].ssid),
          sizeof(wifiScanDriverRecords[index].ssid));
      if (ssidLength == 0 || ssidLength > 32) {
        continue;
      }
      bool duplicate = false;
      for (uint16_t prior = 0; prior < uniqueCount; ++prior) {
        const size_t priorLength = strnlen(
            reinterpret_cast<const char*>(
                wifiScanUniqueNetworks[prior].ssid),
            sizeof(wifiScanUniqueNetworks[prior].ssid));
        if (priorLength == ssidLength &&
            memcmp(wifiScanUniqueNetworks[prior].ssid,
                   wifiScanDriverRecords[index].ssid,
                   ssidLength) == 0) {
          duplicate = true;
          break;
        }
      }
      if (duplicate) {
        continue;
      }
      memcpy(wifiScanUniqueNetworks[uniqueCount].ssid,
             wifiScanDriverRecords[index].ssid,
             ssidLength);
      wifiScanUniqueNetworks[uniqueCount].ssid[ssidLength] = '\0';
      wifiScanUniqueNetworks[uniqueCount].rssi =
          wifiScanDriverRecords[index].rssi;
      wifiScanUniqueNetworks[uniqueCount].channel =
          wifiScanDriverRecords[index].primary;
      wifiScanUniqueNetworks[uniqueCount].auth_mode =
          wifiScanDriverRecords[index].authmode;
      uniqueCount++;
    }
  }

  esp_err_t finalError = scanResult;
  if (finalError == ESP_OK) finalError = recordsResult;
  if (finalError == ESP_OK) {
    ESP_LOGI(kTag, "Wi-Fi scan found %u networks",
             static_cast<unsigned>(uniqueCount));
  } else {
    ESP_LOGW(kTag, "Wi-Fi scan failed: scan=%s records=%s",
             esp_err_to_name(scanResult), esp_err_to_name(recordsResult));
  }
  logWifiHeap("scan end");
  lockState();
  if (generation != wifiScanActiveGeneration) {
    unlockState();
    return;
  }
  wifiScanInProgress = false;
  wifiScanDriverStarted = false;
  wifiScanDonePending = false;
  wifiScanAbortRequested = false;
  wifiScanActiveGeneration = 0;
  wifiScanDoneGeneration = 0;
  wifiScanDoneResult = ESP_OK;
  wifiScanDoneId = 0;
  wifiScanReady = finalError == ESP_OK;
  wifiScanError = finalError;
  wifiScanStartedAtMs = 0;
  wifiScanAbortStartedAtMs = 0;
  wifiScanCount = finalError == ESP_OK ? uniqueCount : 0;
  memset(wifiScanNetworks, 0, sizeof(wifiScanNetworks));
  if (wifiScanCount > 0) {
    memcpy(wifiScanNetworks, wifiScanUniqueNetworks,
           wifiScanCount * sizeof(PortalWifiNetwork));
  }
  unlockState();
}

void startProvisioningScan(uint32_t generation) {
  lockState();
  const bool current =
      generation != 0 && generation == wifiScanActiveGeneration &&
      wifiScanInProgress;
  unlockState();
  if (!current) {
    return;
  }
  lockState();
  const bool candidateBusy = statusSnapshot.candidate_connecting;
  unlockState();
  // The station interface is already on (startProvisioningNetwork); a scan
  // never changes the radio mode.
  if (!wifiStarted || activeWifiMode != WIFI_MODE_APSTA || candidateBusy) {
    finishProvisioningScan(generation, ESP_ERR_INVALID_STATE);
    return;
  }
  logWifiHeap("scan start");
  wifi_scan_config_t scanConfig = {};
  scanConfig.show_hidden = false;
  scanConfig.scan_type = WIFI_SCAN_TYPE_ACTIVE;
  scanConfig.scan_time.active.min = 20;
  scanConfig.scan_time.active.max = 60;
  scanConfig.home_chan_dwell_time = 30;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 0)
  scanConfig.coex_background_scan = true;
#endif
  const esp_err_t result = esp_wifi_scan_start(&scanConfig, false);
  if (result != ESP_OK) {
    finishProvisioningScan(generation, result);
    return;
  }
  lockState();
  if (generation != wifiScanActiveGeneration) {
    unlockState();
    esp_wifi_scan_stop();
    return;
  }
  wifiScanDriverStarted = true;
  wifiScanStartedAtMs =
      xTaskGetTickCount() * portTICK_PERIOD_MS;
  unlockState();
}

void signalDnsStartup(bool bound) {
  lockState();
  dnsResponderBound = bound;
  unlockState();
  if (dnsReadySemaphore != nullptr) {
    xSemaphoreGive(dnsReadySemaphore);
  }
}

void finishDnsResponderTask() {
  lockState();
  dnsResponderBound = false;
  dnsTaskHandle = nullptr;
  unlockState();
  vTaskDelete(nullptr);
}

void dnsResponderTask(void*) {
  const int socketFd = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
  if (socketFd < 0) {
    dnsResponderRunning = false;
    signalDnsStartup(false);
    finishDnsResponderTask();
    return;
  }

  struct timeval timeout = {};
  timeout.tv_usec = 250000;
  setsockopt(socketFd, SOL_SOCKET, SO_RCVTIMEO,
             &timeout, sizeof(timeout));
  struct sockaddr_in address = {};
  address.sin_family = AF_INET;
  address.sin_port = htons(53);
  address.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(socketFd, reinterpret_cast<struct sockaddr*>(&address),
           sizeof(address)) != 0) {
    close(socketFd);
    dnsResponderRunning = false;
    signalDnsStartup(false);
    finishDnsResponderTask();
    return;
  }
  signalDnsStartup(true);

  uint8_t request[512] = {};
  uint8_t response[512] = {};
  while (dnsResponderRunning) {
    struct sockaddr_in client = {};
    socklen_t clientLength = sizeof(client);
    const int received = recvfrom(
        socketFd, request, sizeof(request), 0,
        reinterpret_cast<struct sockaddr*>(&client), &clientLength);
    if (received < 17) {
      continue;
    }
    size_t nameEnd = 12;
    bool valid = true;
    while (nameEnd < static_cast<size_t>(received) &&
           request[nameEnd] != 0) {
      const uint8_t labelLength = request[nameEnd];
      if (labelLength > 63 ||
          nameEnd + 1u + labelLength >=
              static_cast<size_t>(received)) {
        valid = false;
        break;
      }
      nameEnd += 1u + labelLength;
    }
    if (!valid || nameEnd + 5u > static_cast<size_t>(received)) {
      continue;
    }
    const size_t questionEnd = nameEnd + 5u;
    if (questionEnd + 16u > sizeof(response)) {
      continue;
    }
    memcpy(response, request, questionEnd);
    response[2] = 0x81;
    response[3] = 0x80;
    response[4] = 0;
    response[5] = 1;
    response[6] = 0;
    response[7] = 1;
    response[8] = response[9] = response[10] = response[11] = 0;
    size_t offset = questionEnd;
    const uint8_t answer[] = {
        0xC0, 0x0C, 0x00, 0x01, 0x00, 0x01,
        0x00, 0x00, 0x00, 0x1E, 0x00, 0x04,
        10, 77, 0, 1,
    };
    memcpy(response + offset, answer, sizeof(answer));
    offset += sizeof(answer);
    sendto(socketFd, response, offset, 0,
           reinterpret_cast<struct sockaddr*>(&client), clientLength);
  }
  close(socketFd);
  finishDnsResponderTask();
}

bool startDnsResponder() {
  lockState();
  const bool existingTask = dnsTaskHandle != nullptr;
  const bool existingTaskReady =
      existingTask && dnsResponderRunning && dnsResponderBound;
  unlockState();
  if (existingTask) {
    return existingTaskReady;
  }
  if (dnsReadySemaphore == nullptr) {
    dnsReadySemaphore = xSemaphoreCreateBinary();
    if (dnsReadySemaphore == nullptr) {
      return false;
    }
  }
  while (xSemaphoreTake(dnsReadySemaphore, 0) == pdTRUE) {
  }

  lockState();
  dnsResponderBound = false;
  unlockState();
  dnsResponderRunning = true;
  if (xTaskCreate(dnsResponderTask, "adapt_dns", 3072, nullptr, 3,
                  &dnsTaskHandle) != pdPASS) {
    dnsResponderRunning = false;
    dnsTaskHandle = nullptr;
    return false;
  }
  if (xSemaphoreTake(
          dnsReadySemaphore,
          pdMS_TO_TICKS(kDnsReadyTimeoutMs)) != pdTRUE) {
    ESP_LOGE(kTag, "Captive DNS startup timed out");
    dnsResponderRunning = false;
    return false;
  }
  lockState();
  const bool ready =
      dnsResponderRunning && dnsResponderBound &&
      dnsTaskHandle != nullptr;
  unlockState();
  if (!ready) {
    ESP_LOGE(kTag, "Captive DNS socket bind failed");
  }
  return ready;
}

void stopDnsResponder() {
  dnsResponderRunning = false;
  const TickType_t started = xTaskGetTickCount();
  bool taskRunning = false;
  do {
    lockState();
    taskRunning = dnsTaskHandle != nullptr;
    unlockState();
    if (!taskRunning) break;
    vTaskDelay(1);
  } while (xTaskGetTickCount() - started < pdMS_TO_TICKS(500));
  lockState();
  const bool stopped = dnsTaskHandle == nullptr;
  if (stopped) {
    dnsResponderBound = false;
  }
  unlockState();
  if (!stopped) {
    ESP_LOGE(kTag, "Captive DNS shutdown timed out");
  }
}

void markSessionStarted(bool provisioning) {
  const uint32_t nowMs =
      xTaskGetTickCount() * portTICK_PERIOD_MS;
  lockState();
  statusSnapshot.active = true;
  statusSnapshot.provisioning = provisioning;
  statusSnapshot.started_at_ms = nowMs;
  statusSnapshot.last_activity_ms = nowMs;
  statusSnapshot.provisioning_error = false;
  statusSnapshot.provisioning_error_reason = 0;
  unlockState();
}

void updateStationStatus(bool connected, const uint8_t ip[4]) {
  lockState();
  statusSnapshot.station_connected = connected;
  memset(statusSnapshot.station_ip, 0,
         sizeof(statusSnapshot.station_ip));
  if (connected) {
    memcpy(statusSnapshot.station_ip, ip,
           sizeof(statusSnapshot.station_ip));
  }
  if (!statusSnapshot.provisioning) {
    memset(statusSnapshot.display_token, 0,
           sizeof(statusSnapshot.display_token));
    if (connected) {
      memcpy(statusSnapshot.display_token, ip, 4);
    }
    statusSnapshot.display_token[4] = stationAccessCode[0];
    statusSnapshot.display_token[5] = stationAccessCode[1];
  }
  unlockState();
}

}  // namespace

void adaptPortalInit(AdaptPortalRpcHandler handler) {
  rpcHandler = handler;
  if (stateMutex == nullptr) {
    stateMutex = xSemaphoreCreateMutex();
  }
  uint8_t mac[6] = {};
  if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
    snprintf(statusSnapshot.hostname, sizeof(statusSnapshot.hostname),
             "adapt-modern2usb-%02x%02x", mac[4], mac[5]);
  } else {
    strncpy(statusSnapshot.hostname, "adapt-modern2usb",
            sizeof(statusSnapshot.hostname) - 1);
  }
  savedCredentialsValid = loadWifiCredentials();
  statusSnapshot.wifi_configured = savedCredentialsValid;
  stationStartPending = savedCredentialsValid;
}

bool adaptPortalStart() {
  if (adaptPortalActive()) {
    return true;
  }
  if (!savedCredentialsValid) {
    return adaptPortalBeginProvisioning();
  }
  if (!initializeWifi()) {
    ESP_LOGE(kTag, "Wi-Fi initialization failed");
    return false;
  }

  lastStationConnectAttemptMs =
      xTaskGetTickCount() * portTICK_PERIOD_MS;
  stationConnectAttempted = true;
  if (!startSavedStation()) {
    ESP_LOGE(kTag, "Home Wi-Fi start failed");
    return false;
  }
  stationStartPending = false;
  startStationSessionAuth();
  // A session started here is never a recovery portal until
  // adaptPortalStartRecovery() marks it.
  clearRecoveryLatch();
  markSessionStarted(false);
  lockState();
  statusSnapshot.wifi_configured = true;
  strncpy(statusSnapshot.ssid, statusSnapshot.hostname,
          sizeof(statusSnapshot.ssid) - 1);
  unlockState();

  uint8_t ip[4] = {};
  const bool connected = readStationIp(ip);
  updateStationStatus(connected, ip);
  if (connected && !startHttpServer()) {
    lockState();
    statusSnapshot.active = false;
    unlockState();
    clearStationSessionAuth();
    ESP_LOGE(kTag, "HTTP server start failed");
    return false;
  }
  ESP_LOGI(kTag, "Home-network Web Config requested");
  return true;
}

#if ADAPT_ESP32_RP2040_UPDATE
bool adaptPortalStartRecovery() {
  // Opens only a home-network session, never the setup hotspot, and never
  // takes over a session someone else started.
  if (adaptPortalActive() || !savedCredentialsValid) {
    return false;
  }
  if (!adaptPortalStart()) {
    return false;
  }
  lockState();
  recoveryLatched = statusSnapshot.active && !statusSnapshot.provisioning;
  recoveryWritable = false;
  const bool opened = recoveryLatched;
  unlockState();
  if (opened) {
    ESP_LOGW(kTag, "Recovery Web Config requested; RP2040 not answering");
  }
  return opened;
}

void adaptPortalSetRecoveryWritable(bool writable) {
  lockState();
  recoveryWritable = recoveryLatched && writable;
  unlockState();
}

bool adaptPortalRecoveryOpen() {
  lockState();
  const bool open = recoveryLatched && statusSnapshot.active;
  unlockState();
  return open;
}

void adaptPortalEndRecovery() {
  clearRecoveryLatch();
}
#endif

bool adaptPortalBeginProvisioning() {
  const AdaptPortalStatus current = adaptPortalStatus();
  if (current.active && current.provisioning) {
    return true;
  }
  if (!initializeWifi()) {
    ESP_LOGE(kTag, "Wi-Fi initialization failed");
    return false;
  }
  adaptPortalStop();

  uint8_t displayToken[6] = {};
  char ssid[33] = {};
  char password[16] = {};
  buildCredentials(displayToken, ssid, password);

  if (!startProvisioningNetwork(ssid, password)) {
    ESP_LOGE(kTag, "SoftAP start failed");
    stationStartPending = savedCredentialsValid;
    return false;
  }
  stationStartPending = false;
  startProvisioningSessionAuth();
  if (!startDnsResponder() || !startHttpServer()) {
    stopHttpServer();
    stopDnsResponder();
    stopWifi();
    clearProvisioningSessionAuth();
    stationStartPending = savedCredentialsValid;
    ESP_LOGE(kTag, "Provisioning services failed");
    return false;
  }

  markSessionStarted(true);
  lockState();
  statusSnapshot.station_connected = false;
  statusSnapshot.candidate_connecting = false;
  statusSnapshot.wifi_configured = savedCredentialsValid;
  statusSnapshot.provisioning_error_reason = 0;
  memset(statusSnapshot.station_ip, 0,
         sizeof(statusSnapshot.station_ip));
  strncpy(statusSnapshot.ssid, ssid, sizeof(statusSnapshot.ssid) - 1);
  memcpy(statusSnapshot.display_token, displayToken,
         sizeof(statusSnapshot.display_token));
  unlockState();
  ESP_LOGI(kTag, "Wi-Fi setup ready: SSID=%s URL=%s", ssid, kPortalUrl);
  logWifiHeap("setup ready");
  return true;
}

bool adaptPortalSubmitCredentials(const char* ssid, const char* password) {
  if (ssid == nullptr || password == nullptr ||
      !validCredentialLengths(strlen(ssid), strlen(password)) ||
      !validCredentialEncoding(password, strlen(password))) {
    return false;
  }

  AdaptPortalStatus current = adaptPortalStatus();
  if (!current.active) {
    if (!initializeWifi() || !stopWifi() ||
        esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK ||
        esp_wifi_start() != ESP_OK) {
      stopWifi();
      return false;
    }
    wifiStarted = true;
    activeWifiMode = WIFI_MODE_STA;
    esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
    headlessProvisioning = true;
    markSessionStarted(true);
    lockState();
    statusSnapshot.provisioning = true;
    statusSnapshot.station_connected = false;
    statusSnapshot.candidate_connecting = false;
    statusSnapshot.wifi_configured = savedCredentialsValid;
    memset(statusSnapshot.station_ip, 0, sizeof(statusSnapshot.station_ip));
    unlockState();
    current = adaptPortalStatus();
  }

  lockState();
  const bool available = current.active && current.provisioning &&
      !statusSnapshot.candidate_connecting &&
      !candidateStartRequested &&
      !wifiScanStartRequested && !wifiScanInProgress;
  if (available) {
    memset(candidateSsid, 0, sizeof(candidateSsid));
    memset(candidatePassword, 0, sizeof(candidatePassword));
    memcpy(candidateSsid, ssid, strlen(ssid));
    memcpy(candidatePassword, password, strlen(password));
    candidateStartRequested = true;
    // Reserve the candidate before returning, matching the HTTP path. The
    // service task performs association, DHCP, the five-second stability
    // window, and durable NVS commit without exposing either credential.
    statusSnapshot.candidate_connecting = true;
    statusSnapshot.provisioning_error = false;
    statusSnapshot.provisioning_error_reason = 0;
    lastWifiDisconnectReason = 0;
  }
  unlockState();
  return available;
}

void adaptPortalStop() {
  const AdaptPortalStatus previous = adaptPortalStatus();
  stopHttpServer();
  clearRecoveryLatch();
  clearStationSessionAuth();
  clearProvisioningSessionAuth();
  if (previous.provisioning) {
    resetWifiScanState(true);
    headlessProvisioning = false;
    stopDnsResponder();
    stopWifi();
    memset(candidateSsid, 0, sizeof(candidateSsid));
    memset(candidatePassword, 0, sizeof(candidatePassword));
    candidateStartRequested = false;
    candidateWaiting = false;
    candidateStartedAtMs = 0;
    candidateConnectedAtMs = 0;
    stationStartPending = savedCredentialsValid;
    stationConnectAttempted = false;
  }
  lockState();
  statusSnapshot.active = false;
  statusSnapshot.provisioning = false;
  statusSnapshot.candidate_connecting = false;
  statusSnapshot.provisioning_error = false;
  statusSnapshot.provisioning_error_reason = 0;
  statusSnapshot.wifi_configured = savedCredentialsValid;
  unlockState();
  setCoexistencePreference(ESP_COEX_PREFER_BALANCE);
}

bool adaptPortalForgetWifi() {
  // Always erase the namespace, even when the cached record failed validation.
  // Otherwise an explicit Forget/Factory Reset could leave a corrupt blob
  // containing the prior SSID/password in NVS.
  adaptPortalStop();
  stopWifi();
  if (!eraseWifiCredentials()) {
    stationStartPending = savedCredentialsValid;
    return false;
  }
  savedCredentialsValid = false;
  stationStartPending = false;
  stationConnectAttempted = false;
  memset(savedSsid, 0, sizeof(savedSsid));
  memset(savedPassword, 0, sizeof(savedPassword));
  memset(candidateSsid, 0, sizeof(candidateSsid));
  memset(candidatePassword, 0, sizeof(candidatePassword));
  lockState();
  statusSnapshot.active = false;
  statusSnapshot.wifi_configured = false;
  statusSnapshot.provisioning = false;
  statusSnapshot.station_connected = false;
  statusSnapshot.candidate_connecting = false;
  statusSnapshot.provisioning_error = false;
  statusSnapshot.provisioning_error_reason = 0;
  memset(statusSnapshot.ssid, 0, sizeof(statusSnapshot.ssid));
  memset(statusSnapshot.display_token, 0,
         sizeof(statusSnapshot.display_token));
  memset(statusSnapshot.station_ip, 0,
         sizeof(statusSnapshot.station_ip));
  unlockState();
  ESP_LOGI(kTag, "Saved home Wi-Fi credentials cleared");
  return true;
}

void adaptPortalService(bool bluetoothActive,
                        bool bluetoothTransitionBusy,
                        bool bluetoothOutputExclusive) {
  const uint32_t nowMs =
      xTaskGetTickCount() * portTICK_PERIOD_MS;
  const AdaptPortalStatus snapshot = adaptPortalStatus();

  if (snapshot.provisioning && !headlessProvisioning) {
    lockState();
    const bool provisioningApStarted = wifiApStarted;
    unlockState();
    if (!provisioningApStarted || !softApNetworkReady()) {
      if (provisioningApStarted) {
        ESP_LOGE(kTag, "Provisioning SoftAP network became unavailable");
      } else {
        ESP_LOGE(kTag, "Provisioning SoftAP stopped unexpectedly");
      }
      adaptPortalStop();
      return;
    }
  }

  // Provisioning suspends ordinary controller input at the BlueRetro host.
  // Explicit pairing, DS3 pairing, and Bluetooth-output transitions still
  // conflict and close setup; a background inquiry is suspended as part of
  // the acknowledged HCI transition.
  if (snapshot.provisioning && bluetoothTransitionBusy) {
    return;
  }

  // Bluetooth output is the latency-sensitive upstream transport and already
  // excludes the web portal. Preserve the home-network record, but stop the
  // station radio while output owns HCI so Wi-Fi beacon/DTIM traffic cannot
  // starve HID notifications. Ordinary Bluetooth input still coexists with
  // the saved station and an explicitly opened LAN portal.
  if (bluetoothOutputExclusive) {
    setCoexistencePreference(ESP_COEX_PREFER_BT);
    if (!wifiSuspendedForBluetoothOutput) {
      stopHttpServer();
      if (!wifiStarted || stopWifi()) {
        wifiSuspendedForBluetoothOutput = true;
        stationStartPending = false;
        stationConnectAttempted = false;
        uint8_t noIp[4] = {};
        updateStationStatus(false, noIp);
      }
    }
    return;
  }

  if (wifiSuspendedForBluetoothOutput) {
    wifiSuspendedForBluetoothOutput = false;
    stationStartPending = savedCredentialsValid;
    stationConnectAttempted = false;
  }

  // Give the saved home network one association attempt at boot even when a
  // bonded controller reconnects immediately. Established input can coexist
  // with later retries; pairing/scanning and Bluetooth output defer them.
  if (stationStartPending && savedCredentialsValid &&
      !bluetoothTransitionBusy &&
      (!stationConnectAttempted ||
       (uint32_t)(nowMs - lastStationConnectAttemptMs) >=
           kStationReconnectMs)) {
    lastStationConnectAttemptMs = nowMs;
    stationConnectAttempted = true;
    if (startSavedStation()) {
      stationStartPending = false;
    }
  }

  if (snapshot.provisioning) {
    setCoexistencePreference(ESP_COEX_PREFER_WIFI);
    bool beginScan = false;
    bool scanDone = false;
    bool scanTimedOut = false;
    bool scanAbortTimedOut = false;
    bool scanAbortRequested = false;
    uint32_t scanGeneration = 0;
    esp_err_t scanDoneResult = ESP_OK;
    lockState();
    if (wifiScanStartRequested) {
      wifiScanStartRequested = false;
      // Reserve the radio transition before dropping the mutex. HTTP scan
      // and credential handlers must remain blocked while AP becomes APSTA.
      wifiScanInProgress = true;
      wifiScanDriverStarted = false;
      wifiScanActiveGeneration = wifiScanRequestedGeneration;
      wifiScanRequestedGeneration = 0;
      wifiScanDoneGeneration = 0;
      wifiScanDoneResult = ESP_OK;
      wifiScanAbortRequested = false;
      wifiScanAbortStartedAtMs = 0;
      beginScan = true;
    }
    scanGeneration = wifiScanActiveGeneration;
    scanAbortRequested = wifiScanAbortRequested;
    scanDone = wifiScanInProgress && wifiScanDonePending &&
        wifiScanDoneGeneration == scanGeneration;
    scanDoneResult = wifiScanDoneResult;
    scanTimedOut = wifiScanInProgress && !wifiScanAbortRequested &&
        wifiScanStartedAtMs != 0 &&
        (uint32_t)(nowMs - wifiScanStartedAtMs) >= kWifiScanTimeoutMs;
    scanAbortTimedOut = wifiScanInProgress && wifiScanAbortRequested &&
        wifiScanAbortStartedAtMs != 0 &&
        (uint32_t)(nowMs - wifiScanAbortStartedAtMs) >=
            kWifiScanAbortTimeoutMs;
    unlockState();
    if (beginScan) {
      startProvisioningScan(scanGeneration);
    }
    if (scanDone) {
      finishProvisioningScan(
          scanGeneration,
          scanAbortRequested ? ESP_ERR_TIMEOUT : scanDoneResult);
    } else if (scanTimedOut) {
      if (esp_wifi_scan_stop() == ESP_OK) {
        lockState();
        if (scanGeneration == wifiScanActiveGeneration) {
          wifiScanAbortRequested = true;
          wifiScanAbortStartedAtMs = nowMs;
        }
        unlockState();
      } else {
        finishProvisioningScan(scanGeneration, ESP_ERR_TIMEOUT);
      }
    } else if (scanAbortTimedOut) {
      lockState();
      if (scanGeneration == wifiScanActiveGeneration) {
        // Block another scan until the delayed completion is consumed.
        wifiScanCompletionQuarantined = true;
      }
      unlockState();
      finishProvisioningScan(scanGeneration, ESP_ERR_TIMEOUT);
    }

    lockState();
    const bool candidateRequested = candidateStartRequested;
    unlockState();
    bool beginCandidate = false;
    if (candidateRequested) {
      // Start once DRAM has room for a WPA3 login (adapt_portal_policy.h).
      constexpr uint32_t kDram = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
      if (!candidateWaiting) {
        candidateWaiting = true;
        candidateRequestedAtMs = nowMs;
      }
      const uint32_t waitedMs =
          static_cast<uint32_t>(nowMs - candidateRequestedAtMs);
      const size_t dramFree = heap_caps_get_free_size(kDram);
      const size_t dramLargest = heap_caps_get_largest_free_block(kDram);
      if (adaptCandidateMayStart(dramFree, dramLargest, waitedMs)) {
        if (!adaptCandidateMemoryReady(dramFree, dramLargest)) {
          ESP_LOGW(kTag, "Wi-Fi candidate starting short of memory after %u ms",
                   static_cast<unsigned>(waitedMs));
        } else if (waitedMs > 0) {
          ESP_LOGI(kTag, "Wi-Fi candidate waited %u ms for memory",
                   static_cast<unsigned>(waitedMs));
        }
        lockState();
        candidateStartRequested = false;
        unlockState();
        candidateWaiting = false;
        beginCandidate = true;
      }
    }
    if (beginCandidate && !startCandidateStation()) {
      failCandidateConnection();
    }
  } else {
    // An active portal with no Bluetooth controller can own the shared radio;
    // otherwise normal home-network operation favors established controller
    // links. A signed firmware transfer is bounded maintenance and temporarily
    // favors Wi-Fi even while Bluetooth remains connected.
    const bool updateProtected =
        firmwareUpdateMaintenanceActive();
    const bool preferWifi =
        updateProtected || (snapshot.active && !bluetoothActive);
    setCoexistencePreference(
        preferWifi
            ? ESP_COEX_PREFER_WIFI
            : (bluetoothActive
                   ? ESP_COEX_PREFER_BT
                   : ESP_COEX_PREFER_BALANCE));
  }

  if ((uint32_t)(nowMs - lastStationPollMs) < kStationPollMs) {
    return;
  }
  lastStationPollMs = nowMs;

  uint8_t ip[4] = {};
  const bool connected = readStationIp(ip);
  if (snapshot.provisioning) {
    if (snapshot.candidate_connecting) {
      if (connected) {
        if (candidateConnectedAtMs == 0) {
          candidateConnectedAtMs = nowMs;
        }
        updateStationStatus(true, ip);
      } else {
        // DHCP must remain valid continuously through the handoff interval.
        // A transient association must never replace the last-known-good NVS
        // record or strand the user after the setup AP closes.
        candidateConnectedAtMs = 0;
        updateStationStatus(false, ip);
      }

      if (!connected &&
          adaptCandidateTimedOut(candidateStartedAtMs, nowMs,
                                 kCandidateTimeoutMs)) {
        ESP_LOGW(kTag, "Candidate home Wi-Fi connection timed out");
        failCandidateConnection();
        return;
      }
    }

    if (snapshot.candidate_connecting && connected &&
        candidateConnectedAtMs != 0 &&
        (uint32_t)(nowMs - candidateConnectedAtMs) >=
            kProvisioningHandoffMs) {
      // Leave APSTA first, then confirm that the STA still owns a DHCP lease.
      // Only that completed handoff is allowed to commit new credentials.
      if (!headlessProvisioning &&
          esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK) {
        ESP_LOGE(kTag, "Could not leave provisioning AP");
        failCandidateConnection();
        return;
      }
      activeWifiMode = WIFI_MODE_STA;
      uint8_t handoffIp[4] = {};
      if (!readStationIp(handoffIp)) {
        ESP_LOGW(kTag, "Candidate Wi-Fi dropped during AP handoff");
        failCandidateConnection();
        return;
      }
      if (!saveWifiCredentials(candidateSsid, candidatePassword)) {
        ESP_LOGE(kTag, "Could not commit verified Wi-Fi credentials");
        failCandidateConnection();
        return;
      }
      memcpy(savedSsid, candidateSsid, sizeof(savedSsid));
      memcpy(savedPassword, candidatePassword, sizeof(savedPassword));
      savedCredentialsValid = true;
      headlessProvisioning = false;
      stopDnsResponder();
      memset(candidateSsid, 0, sizeof(candidateSsid));
      memset(candidatePassword, 0, sizeof(candidatePassword));
      candidateStartedAtMs = 0;
      candidateConnectedAtMs = 0;
      startStationSessionAuth();
      clearProvisioningSessionAuth();
      lockState();
      statusSnapshot.provisioning = false;
      statusSnapshot.candidate_connecting = false;
      statusSnapshot.provisioning_error = false;
      statusSnapshot.provisioning_error_reason = 0;
      statusSnapshot.wifi_configured = true;
      statusSnapshot.station_connected = true;
      statusSnapshot.started_at_ms = nowMs;
      statusSnapshot.last_activity_ms = nowMs;
      strncpy(statusSnapshot.ssid, statusSnapshot.hostname,
              sizeof(statusSnapshot.ssid) - 1);
      memset(statusSnapshot.display_token, 0,
             sizeof(statusSnapshot.display_token));
      memcpy(statusSnapshot.display_token, handoffIp, 4);
      statusSnapshot.display_token[4] = stationAccessCode[0];
      statusSnapshot.display_token[5] = stationAccessCode[1];
      memcpy(statusSnapshot.station_ip, handoffIp,
             sizeof(statusSnapshot.station_ip));
      unlockState();
      setCoexistencePreference(ESP_COEX_PREFER_WIFI);
      ESP_LOGI(kTag, "Wi-Fi setup complete; home-network portal ready");
    }
    return;
  }

  updateStationStatus(connected, ip);
  if (savedCredentialsValid && !connected && !bluetoothTransitionBusy &&
      (!stationConnectAttempted ||
       (uint32_t)(nowMs - lastStationConnectAttemptMs) >=
           kStationReconnectMs)) {
    lastStationConnectAttemptMs = nowMs;
    stationConnectAttempted = true;
    if (!wifiStarted || activeWifiMode != WIFI_MODE_STA) {
      startSavedStation();
    } else {
      esp_wifi_connect();
    }
  }
  if (snapshot.active && connected && server == nullptr) {
    if (!startHttpServer()) {
      ESP_LOGE(kTag, "Could not start home-network Web Config server");
      lockState();
      statusSnapshot.active = false;
      unlockState();
      clearRecoveryLatch();
      clearStationSessionAuth();
    }
  }
}

bool adaptPortalActive() {
  lockState();
  const bool active = statusSnapshot.active;
  unlockState();
  return active;
}

AdaptPortalStatus adaptPortalStatus() {
  lockState();
  const AdaptPortalStatus snapshot = statusSnapshot;
  unlockState();
  return snapshot;
}

uint32_t adaptPortalUptimeMs() {
  const AdaptPortalStatus snapshot = adaptPortalStatus();
  if (!snapshot.active) {
    return 0;
  }
  return xTaskGetTickCount() * portTICK_PERIOD_MS -
         snapshot.started_at_ms;
}

#if ADAPT_ESP32_TEST_HOOKS
bool adaptTestSpiStallActive() {
  const uint32_t until = testSpiStallUntilMs;
  if (until == 0) return false;
  if (static_cast<int32_t>(until - testHookNowMs()) > 0) return true;
  testSpiStallUntilMs = 0;
  return false;
}
#endif
