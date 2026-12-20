#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <string>
#include <utility>
#include <vector>

// Forget Wi-Fi and Factory Reset must leave no copy of the home Wi-Fi
// password in flash (owner, 2026-11-12, #52). Deleting an NVS key only marks
// its entries erased: the bytes stay until NVS reclaims the page, and NVS
// reclaims the page with the most free slots, which need never be the one
// holding the old record. So the forget keeps every other entry in RAM,
// erases the whole partition and writes those entries back.
namespace adapt_nvs_scrub {

// The saved home network, and the Wi-Fi driver's own copy, which images
// before WIFI_STORAGE_RAM could have written.
inline bool droppedNamespace(const char* name) {
  return strcmp(name, "adapt_wifi") == 0 || strcmp(name, "nvs.net80211") == 0;
}

struct Entry {
  std::string name_space;
  std::string key;
  uint8_t type = 0;  // nvs_type_t
  std::vector<uint8_t> value;
};

enum class Result : uint8_t {
  kScrubbed,
  kReadFailed,     // Nothing was erased.
  kEraseFailed,    // The erase or re-init failed; kept entries may be lost.
  kRestoreFailed,  // Erased, but some kept entries were not written back.
};

// Store provides bool readAll(std::vector<Entry>&) (every entry, values
// included), bool erase() (erase and re-initialise the partition) and
// bool write(const Entry&).
template <typename Store>
Result scrub(Store& store, size_t* restored = nullptr) {
  if (restored != nullptr) *restored = 0;
  std::vector<Entry> entries;
  if (!store.readAll(entries)) return Result::kReadFailed;
  std::vector<Entry> kept;
  kept.reserve(entries.size());
  for (Entry& entry : entries) {
    if (!droppedNamespace(entry.name_space.c_str())) {
      kept.push_back(std::move(entry));
    }
  }
  entries.clear();
  if (!store.erase()) return Result::kEraseFailed;
  bool complete = true;
  for (const Entry& entry : kept) {
    if (store.write(entry)) {
      if (restored != nullptr) ++*restored;
    } else {
      complete = false;
    }
  }
  return complete ? Result::kScrubbed : Result::kRestoreFailed;
}

}  // namespace adapt_nvs_scrub
