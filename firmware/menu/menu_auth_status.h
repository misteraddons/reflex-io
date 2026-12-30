#pragma once

#include <stdint.h>

#include "../output/output_mode.h"

// Rows 2-6 of the Auth Status page, the same on every product that has one.
// Each page draws them its own way; an empty label leaves the row blank.
struct AuthStatusRow {
  const char* label;
  char value[21];
};

constexpr uint8_t kAuthStatusRowCount = 5;

void authStatusRows(outputMode_t mode, AuthStatusRow (&rows)[kAuthStatusRowCount]);
