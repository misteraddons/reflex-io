#include "../product_config.h"
#if defined(ADAPT_JVS_IMAGE_IDENTITY)
#include "jvs_image_identity.h"
#include "../firmware_build_info.h"

// E1 reads this volatile record, keeping it in the linked application image.
const volatile JvsImageIdentity adaptJvsImageIdentity = {
  "RAJVS01", 1, 1, 1, 0,
  FIRMWARE_VERSION_MAJOR, FIRMWARE_VERSION_MINOR, FIRMWARE_VERSION_PATCH, 0,
  PRODUCT_IDENTITY_KEY, PRODUCT_HARDWARE_TARGET,
};
#endif
