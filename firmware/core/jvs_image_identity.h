#pragma once
#include <stdint.h>

// Versioned, non-cryptographic product identity embedded in JVS UF2 images.
struct JvsImageIdentity {
  char magic[8];
  uint8_t schema, mcu, layout, reserved;
  uint8_t major, minor, patch, reserved2;
  char product[16];
  char target[24];
};
static_assert(sizeof(JvsImageIdentity) == 56, "JVS image identity layout");
extern const volatile JvsImageIdentity adaptJvsImageIdentity;
