#include "../product_config.h"

#include "firmware_image_manifest.h"

#include "../firmware_build_info.h"

namespace {

#if defined(ENABLE_ESP32_RP2040_UPDATE)
__attribute__((used, section(".rodata.reflex_firmware_manifest")))
const ReflexRp2040FirmwareManifest kFirmwareManifest = {
    REFLEX_RP2040_FIRMWARE_MANIFEST_MAGIC,
    REFLEX_RP2040_FIRMWARE_PRODUCT_MAGIC,
    REFLEX_RP2040_FIRMWARE_MANIFEST_SCHEMA,
    REFLEX_RP2040_FIRMWARE_PRODUCT_MODERN2USB,
    REFLEX_RP2040_FIRMWARE_MCU_RP2040,
    REFLEX_RP2040_FIRMWARE_BOOT_LAYOUT_STAGE3_V2,
    FIRMWARE_VERSION_MAJOR,
    FIRMWARE_VERSION_MINOR,
    FIRMWARE_VERSION_PATCH,
    0,
    REFLEX_RP2040_UPDATE_FILESYSTEM_SIZE,
    REFLEX_RP2040_UPDATE_MAX_IMAGE_SIZE,
};
#else
const ReflexRp2040FirmwareManifest kFirmwareManifest = {};
#endif

}  // namespace

const ReflexRp2040FirmwareManifest& reflexRp2040FirmwareManifest() {
  return kFirmwareManifest;
}
