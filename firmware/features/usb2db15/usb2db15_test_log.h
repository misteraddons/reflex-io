#pragma once

#if defined(ENABLE_USB2DB15_TEST_LOG)
#include "usb2db15_test_log_format.h"
void usb2db15TestLogUpdate();
void usb2db15TestLogWords(usb2db15_test_log::Kind kind, uint32_t a = 0,
                         uint32_t b = 0, uint32_t c = 0, uint32_t d = 0,
                         uint32_t e = 0, uint32_t f = 0);
void usb2db15TestLogTeachComplete();
#endif
