#include "../product_config.h"

#include "menu_auth_status.h"

#include <stdio.h>

#include "../output/auth/auth_status.h"
#include "../output/auth/ps_auth_dongle_runtime.h"

namespace {

void setRow(AuthStatusRow& row, const char* label, const char* value) {
  row.label = label;
  snprintf(row.value, sizeof(row.value), "%s", value);
}

}  // namespace

void authStatusRows(outputMode_t mode, AuthStatusRow (&rows)[kAuthStatusRowCount]) {
  for (AuthStatusRow& row : rows) setRow(row, "", "");
  if (mode != OUTPUT_PS4 && mode != OUTPUT_PS5) {
    setRow(rows[0], "Firmware", "Not needed");
    setRow(rows[1], "Signer", "Not needed");
    setRow(rows[2], "Console", "Not required");
    return;
  }

  const PsAuthDongleStatus status = ps_auth_dongle_status();
  setRow(rows[0], "Firmware", status.supported ? "Supported" : "Unavailable");
  if (status.connected) {
    rows[1].label = "Signer";
    snprintf(rows[1].value, sizeof(rows[1].value), "%s %04X:%04X",
             (status.protocol == 2) ? "P5G" : "PS4", status.vid, status.pid);
  } else {
    setRow(rows[1], "Signer",
           (mode == OUTPUT_PS4 && authOutputModeHasProvider(mode))
               ? "Stored key" : "Missing");
  }
  setRow(rows[2], "State", status.busy ? "Busy" :
         (status.signature_ready ? "Response ready" :
          (status.connected ? "Connected" : "Not connected")));
  const bool active = (mode == OUTPUT_PS5)
      ? (status.ps5_host_submit_count != 0 || status.set_report_count != 0)
      : (status.get_report_count != 0 || status.set_report_count != 0);
  setRow(rows[3], "Console", active ? "Active" : "Pending");
  // Only a sign of life, so two digits of each count are enough.
  rows[4].label = "Get/set";
  snprintf(rows[4].value, sizeof(rows[4].value), "%u/%u %02X/%02X",
           static_cast<unsigned>(status.get_report_count % 100u),
           static_cast<unsigned>(status.set_report_count % 100u),
           status.last_host_get_id, status.last_host_set_id);
}
