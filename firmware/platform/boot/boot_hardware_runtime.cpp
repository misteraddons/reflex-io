#include "../../product_config.h"

#include "boot_hardware_runtime.h"
#include "boot_hardware_product.h"

#include <Adafruit_TinyUSB.h>
#include <Arduino.h>

#include "hardware/watchdog.h"
#if defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
#include "hardware/structs/vreg_and_chip_reset.h"
#endif

#include "../../core/firmware_support.h"
#include "../../core/product_reset_services.h"
#include "../../firmware_platform_config.h"
#include "../../input/usb_host/usb_host_hub_power_control.h"
#include "../../output/output_runtime_state.h"
#include "../../output/runtime/output_boot_bridge.h"

void prepareHardwareForBoot() {
  #if defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED) && \
      defined(ADAPT_HAS_USB_HOST_PORT_POWER_SWITCHES)
  const bool fwUpdateBootHold =
      watchdog_hw->scratch[MODERN2USB_FW_UPDATE_BOOT_HOLD_SCRATCH_MAGIC] ==
          MODERN2USB_FW_UPDATE_BOOT_HOLD_MAGIC &&
      watchdog_hw->scratch[MODERN2USB_FW_UPDATE_BOOT_HOLD_SCRATCH_COMPLEMENT] ==
          ~MODERN2USB_FW_UPDATE_BOOT_HOLD_MAGIC;
  #endif

  prepareProductHardwareForBoot();

  #if defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
  // Drive onboard USB hub reset (XRSTJ, active low) and per-port SY6280 VBUS
  // enables (active high) cleanly HIGH early in boot so RP2040's default reset
  // pulldowns never fight their +3V3 pull-ups on V1.2 (and remain harmless on
  // V1.0/V1.1 where the port-switch pins are unconnected). On non-internal warm
  // resets, pulse per-port VBUS LOW for kPortPowerOffMs so stateful USB
  // accessories (MagicBoots S5, BooterX) receive a clean 5 V cold boot on V1.2.
  #if defined(ADAPT_HAS_USB_HOST_PORT_POWER_SWITCHES)
  const bool warmReset =
      watchdog_caused_reboot() ||
      (vreg_and_chip_reset_hw->chip_reset &
       VREG_AND_CHIP_RESET_CHIP_RESET_HAD_RUN_BITS) != 0;
  const bool internalRebootHandoff =
      fwUpdateBootHold ||
      productIntentionalResetDeferred() ||
      watchdog_hw->scratch[AUTO_PROBE_SCRATCH_STAGE] !=
          static_cast<uint32_t>(AUTO_PROBE_GENERIC) ||
      watchdog_hw->scratch[AUTO_DETECT_SCRATCH_MAGIC] == AUTO_DETECT_MAGIC ||
      watchdog_hw->scratch[AUTO_INPUT_MODE_SCRATCH_MAGIC] ==
          AUTO_INPUT_MODE_MAGIC ||
      watchdog_hw->scratch[PASSIVE_MODE_SCRATCH_MAGIC] == PASSIVE_MODE_MAGIC;
  const bool cycleDownstreamPortPower =
      usb_host_hub_power_control::shouldCyclePortPowerOnBoot(
          warmReset, internalRebootHandoff);
  #endif
  #if defined(ADAPT_HAS_ONBOARD_USB_HUB_RESET)
  gpio_init(PIN_USB_HUB_RESET);
  gpio_disable_pulls(PIN_USB_HUB_RESET);
  gpio_put(PIN_USB_HUB_RESET, 1);
  gpio_set_dir(PIN_USB_HUB_RESET, GPIO_OUT);
  #endif
  #if defined(ADAPT_HAS_USB_HOST_PORT_POWER_SWITCHES)
  static_assert(usb_host_hub_power_control::kPortPowerOffMs >
                    usb_host_hub_power_control::kHubResetPulseMs,
                "Port power-off window must exceed hub hardware reset pulse");
  gpio_init(PIN_USB_HOST_LEFT_PWR_EN);
  gpio_disable_pulls(PIN_USB_HOST_LEFT_PWR_EN);
  gpio_put(PIN_USB_HOST_LEFT_PWR_EN, cycleDownstreamPortPower ? 0 : 1);
  gpio_set_dir(PIN_USB_HOST_LEFT_PWR_EN, GPIO_OUT);

  gpio_init(PIN_USB_HOST_RIGHT_PWR_EN);
  gpio_disable_pulls(PIN_USB_HOST_RIGHT_PWR_EN);
  gpio_put(PIN_USB_HOST_RIGHT_PWR_EN, cycleDownstreamPortPower ? 0 : 1);
  gpio_set_dir(PIN_USB_HOST_RIGHT_PWR_EN, GPIO_OUT);

  if (cycleDownstreamPortPower) {
    #if defined(ADAPT_HAS_ONBOARD_USB_HUB_RESET)
    gpio_put(PIN_USB_HUB_RESET, 0);
    delay(usb_host_hub_power_control::kHubResetPulseMs);
    gpio_put(PIN_USB_HUB_RESET, 1);
    delay(usb_host_hub_power_control::kPortPowerOffMs -
          usb_host_hub_power_control::kHubResetPulseMs);
    #else
    delay(usb_host_hub_power_control::kPortPowerOffMs);
    #endif
    gpio_put(PIN_USB_HOST_LEFT_PWR_EN, 1);
    gpio_put(PIN_USB_HOST_RIGHT_PWR_EN, 1);
  } else {
    gpio_put(PIN_USB_HOST_LEFT_PWR_EN, 1);
    gpio_put(PIN_USB_HOST_RIGHT_PWR_EN, 1);
  }
  #endif
  #endif

  #ifdef ADAPT_OUTPUT_USB_DEVICE
  tud_disconnect();
  #if defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
  rp2040_usb_install_debug_irq();
  #endif
  #endif

  Serial.end();

  modeButton.begin();
  resetButton.begin();

  delay(10);
  #if defined(ADAPT_FEATURE_MODE_BUTTON) && \
      ADAPT_POLICY_MODE_BUTTON_BOOTLOADER_AT_STARTUP
  // Left is the bootloader button. Where it is a GPIO, firmware reads it here;
  // Classic2USB's Left is the chip's BOOTSEL pin. A board with no Left uses Mode.
  #ifdef ADAPT_FEATURE_RESET_BUTTON
  const uint8_t bootloaderHoldPin = PIN_RESET_BTN;
  #else
  const uint8_t bootloaderHoldPin = pinBtn;
  #endif
  // Only a press held from power-on asks for the bootloader. A hold that
  // restarts the adapter leaves a button down, and reboot() is a watchdog
  // reset. Setup ignores that press until it is released.
  if (digitalRead(bootloaderHoldPin) == LOW && !watchdog_caused_reboot()) {
    #ifdef LED_BUILTIN
      pinMode(LED_BUILTIN, OUTPUT);
      for (int i = 0; i < 3; i++) {
        digitalWrite(LED_BUILTIN, HIGH);
        delay(100);
        digitalWrite(LED_BUILTIN, LOW);
        delay(100);
      }
    #endif
    rebootToBootloader();
  }
  #endif

  #ifdef LED_BUILTIN
    gpio_init(LED_BUILTIN);
    gpio_set_dir(LED_BUILTIN, 1);
    gpio_put(LED_BUILTIN, LOW);
  #endif
}
