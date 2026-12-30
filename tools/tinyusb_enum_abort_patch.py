"""End a failed TinyUSB host enumeration instead of stranding it (D1-02, D1-03).

TinyUSB 3.7.3's process_enumeration() checks each step with
TU_ASSERT(cond,), which on Cortex-M0+ only returns. The enumeration then never
completes: enumerating_daddr stays set, every later attach on every port is
deferred behind it, and the hub's status endpoint is never re-armed. A step
fails whenever EP0 is busy with another device's control transfer, and
always for a hub that finds no free hub address (a second original Xbox pad
before CFG_TUH_HUB was raised).

This patch makes each such failure end the enumeration through
reflex_enum_abort(): it queues the failed device's bus for Modern2USB's
enumeration watchdog (which retries that port), disables a hub port whose
device is still unaddressed so it cannot answer at address 0 during the next
enumeration, closes address 0, and calls enum_full_complete().

TinyUSB closes address 0 only once a device has its own address. Left open
after an earlier failure, PIO-USB's endpoint lookup kept returning that first
endpoint with the failed device's speed: after a low-speed pad failed, every
full-speed device (such as a pad's built-in hub) was addressed at low speed.

The bus goes into a queue, not one variable: tuh_task() handles up to 32
events per call, and an abort lets the next deferred attach start in the
same call, so two pads plugged in together can both fail before the watchdog
runs. The hub has already cleared their connection changes, so a port the
watchdog never hears about stays dead until it is replugged.

Applied by tools/pio_hooks.py after the other diagnostics patches; the tracked
intent is tools/tinyusb_patches/host-enumeration-abort.patch.
"""

from __future__ import annotations

import re


MARKER = "reflex_enum_abort"

ABORT_DEFINITION = """// Reflex: end a failed enumeration (tools/tinyusb_enum_abort_patch.py).
// Every failed bus is queued for the enumeration watchdog: two pads attaching
// together can both fail inside one tuh_task() call. Host-task core only.
#define REFLEX_ENUM_ABORT_QUEUE 8
static volatile uint32_t g_reflex_enum_abort_count = 0;
static uint8_t g_reflex_enum_abort_hub[REFLEX_ENUM_ABORT_QUEUE];
static uint8_t g_reflex_enum_abort_port[REFLEX_ENUM_ABORT_QUEUE];
static uint8_t g_reflex_enum_abort_head = 0;
static uint8_t g_reflex_enum_abort_used = 0;
static bool g_reflex_enum_abort_lost = false;

uint32_t reflex_tinyusb_host_enum_abort_count(void) {
  return g_reflex_enum_abort_count;
}

// Oldest failed bus not yet taken; false when none is queued.
bool reflex_tinyusb_host_enum_abort_take(uint8_t* hub_addr, uint8_t* hub_port) {
  if (g_reflex_enum_abort_used == 0) return false;
  *hub_addr = g_reflex_enum_abort_hub[g_reflex_enum_abort_head];
  *hub_port = g_reflex_enum_abort_port[g_reflex_enum_abort_head];
  g_reflex_enum_abort_head =
      (uint8_t) ((g_reflex_enum_abort_head + 1u) % REFLEX_ENUM_ABORT_QUEUE);
  g_reflex_enum_abort_used--;
  return true;
}

// True once after the queue was full and a failed bus was dropped.
bool reflex_tinyusb_host_enum_abort_lost_take(void) {
  const bool lost = g_reflex_enum_abort_lost;
  g_reflex_enum_abort_lost = false;
  return lost;
}

static void reflex_enum_abort_queue(uint8_t hub_addr, uint8_t hub_port) {
  for (uint8_t i = 0; i < g_reflex_enum_abort_used; i++) {
    const uint8_t at =
        (uint8_t) ((g_reflex_enum_abort_head + i) % REFLEX_ENUM_ABORT_QUEUE);
    if (g_reflex_enum_abort_hub[at] == hub_addr &&
        g_reflex_enum_abort_port[at] == hub_port) {
      return;  // already queued
    }
  }
  if (g_reflex_enum_abort_used == REFLEX_ENUM_ABORT_QUEUE) {
    g_reflex_enum_abort_lost = true;
    return;
  }
  const uint8_t at = (uint8_t) ((g_reflex_enum_abort_head +
                                 g_reflex_enum_abort_used) %
                                REFLEX_ENUM_ABORT_QUEUE);
  g_reflex_enum_abort_hub[at] = hub_addr;
  g_reflex_enum_abort_port[at] = hub_port;
  g_reflex_enum_abort_used++;
}

#if CFG_TUH_HUB
static void reflex_enum_port_disable_complete(tuh_xfer_t* xfer) {
  (void) xfer;
}
#endif

static void reflex_enum_abort(void) {
  tuh_bus_info_t const* dev0_bus = &_usbh_data.dev0_bus;
  reflex_enum_abort_queue(dev0_bus->hub_addr, dev0_bus->hub_port);
  g_reflex_enum_abort_count++;
#if CFG_TUH_HUB
  if (_usbh_data.enumerating_daddr == 0 && dev0_bus->hub_addr != 0 &&
      dev0_bus->hub_port != 0) {
    // The device is reset and enabled but unaddressed. Left enabled, it
    // would answer at address 0 beside the next device enumerated.
    (void) hub_port_clear_feature(dev0_bus->hub_addr, dev0_bus->hub_port,
                                  HUB_FEATURE_PORT_ENABLE,
                                  reflex_enum_port_disable_complete, 0);
  }
#endif
  // Give the address-0 endpoint back: the next device may have another speed.
  // After the port check, because this also ends an enumeration at address 0.
  usbh_device_close(dev0_bus->rhport, 0);
  enum_full_complete();
}

#define REFLEX_ENUM_ASSERT(_cond) \\
  do {                            \\
    if (!(_cond)) {               \\
      reflex_enum_abort();        \\
      return;                     \\
    }                             \\
  } while (0)

"""

FUNCTION_START = "static void process_enumeration(tuh_xfer_t* xfer) {"
FUNCTION_END = "static uint8_t enum_get_new_address(bool is_hub) {"
DEFINITION_ANCHOR = "// process device enumeration\n" + FUNCTION_START

ADDRESS_SET = (
    "      TU_ASSERT(tuh_address_set(0, new_addr, process_enumeration, "
    "ENUM_GET_DEVICE_DESC),);\n")
ADDRESS_SET_REPLACEMENT = (
    "      if (!tuh_address_set(0, new_addr, process_enumeration, "
    "ENUM_GET_DEVICE_DESC)) {\n"
    "        new_dev->connected = 0; // release the address it was given\n"
    "        reflex_enum_abort();\n"
    "        return;\n"
    "      }\n")

FAILED_COMPLETE = "      enum_full_complete(); // complete as failed\n"
FAILED_COMPLETE_REPLACEMENT = "      reflex_enum_abort(); // complete as failed\n"

# Failure exits added by the hub-reset-change-retry and host-hub-cached-attach
# patches, which run first in the same build.
HUB_PATCH_FAILURES = (
    ("                          ENUM_HUB_GET_STATUS_AFTER_RESET)) {\n"
     "        enum_full_complete();\n"
     "        return;\n"
     "      }\n",
     "                          ENUM_HUB_GET_STATUS_AFTER_RESET)) {\n"
     "        reflex_enum_abort();\n"
     "        return;\n"
     "      }\n"),
    ('        TU_LOG_USBH("Hub reset-change timeout\\r\\n");\n'
     "        hub_reset_status_retry_count = 0;\n"
     "        enum_full_complete();\n",
     '        TU_LOG_USBH("Hub reset-change timeout\\r\\n");\n'
     "        hub_reset_status_retry_count = 0;\n"
     "        reflex_enum_abort();\n"),
)

# A TU_ASSERT statement at the start of a line, possibly spanning lines, that
# returns void. Commented-out asserts start with "//" and are not matched.
ASSERT_STATEMENT = re.compile(
    r"^(?P<indent>[ \t]*)TU_ASSERT\((?P<cond>[^;]*?),\);", re.MULTILINE)


def patch_enumeration_abort(source: str, hub_patches_applied: bool) -> str:
    """Return `source` with failed enumeration steps ending the enumeration.

    `hub_patches_applied` says the hub reset patches ran first; their failure
    exits must then be found and converted, or the build stops.
    """
    if MARKER in source:
        return source
    if source.count(DEFINITION_ANCHOR) != 1:
        raise ValueError("TinyUSB enumeration abort definition anchor missing")
    start = source.index(FUNCTION_START, source.index(DEFINITION_ANCHOR))
    end = source.index(FUNCTION_END, start)
    body = source[start:end]

    for before, after in HUB_PATCH_FAILURES:
        found = body.count(before)
        if found > 1 or (hub_patches_applied and found != 1):
            raise ValueError("TinyUSB hub-patch failure exit anchor missing")
        body = body.replace(before, after, 1)

    if body.count(ADDRESS_SET) != 1:
        raise ValueError("TinyUSB enumeration address-set anchor missing")
    body = body.replace(ADDRESS_SET, ADDRESS_SET_REPLACEMENT, 1)
    if body.count(FAILED_COMPLETE) != 1:
        raise ValueError("TinyUSB failed-enumeration anchor missing")
    body = body.replace(FAILED_COMPLETE, FAILED_COMPLETE_REPLACEMENT, 1)

    body, converted = ASSERT_STATEMENT.subn(
        lambda match: (f"{match.group('indent')}REFLEX_ENUM_ASSERT("
                       f"{match.group('cond')});"),
        body)
    if converted == 0:
        raise ValueError("TinyUSB enumeration asserts not found")

    patched = source[:start] + body + source[end:]
    return patched.replace(
        DEFINITION_ANCHOR, ABORT_DEFINITION + DEFINITION_ANCHOR, 1)
