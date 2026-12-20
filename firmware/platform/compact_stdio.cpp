// Small printf, vprintf and fiprintf for images linked with
//   -Wl,--wrap=printf -Wl,--wrap=vprintf -Wl,--wrap=fiprintf
// (MODERN2USB, ADAPT_COMPACT_STDIO). Only Pico-PIO-USB's debug printf, the
// SDK's panic() and newlib's assert and malloc-stats print to a stream, and
// each pulled in another full copy of newlib's formatter (_vfprintf_r and
// _vfiprintf_r, about 13 KB) for that alone. These format with vsnprintf and
// write the same text to the same stream; text longer than kLineBytes - 1
// characters is cut, and the return value is the untruncated length, as
// snprintf reports it.
//
// The image formats no floating-point value, so snprintf, vsnprintf, sprintf
// and vsprintf (also wrapped) run newlib's integer-only engine, _svfiprintf_r.
// That leaves out _svfprintf_r, _dtoa_r and their big-number helpers, about
// 11 KB (2026-11-14). Integer output is the same. A float conversion would print
// nothing, so tools/check_integer_printf.py fails the build when the image holds
// a format string with one.

#if defined(ADAPT_COMPACT_STDIO)

#include <cstdarg>
#include <cstddef>
#include <cstdio>

extern "C" {
int vsniprintf(char* out, size_t size, const char* format, va_list args);
int vsiprintf(char* out, const char* format, va_list args);
}

namespace {

constexpr size_t kLineBytes = 256;

int writeFormatted(FILE* stream, const char* format, va_list args) {
  char line[kLineBytes];
  const int length = vsnprintf(line, sizeof(line), format, args);
  if (length < 0) return length;
  return fputs(line, stream) < 0 ? EOF : length;
}

}  // namespace

extern "C" {

int __wrap_printf(const char* format, ...) {
  va_list args;
  va_start(args, format);
  const int result = writeFormatted(stdout, format, args);
  va_end(args);
  return result;
}

int __wrap_vprintf(const char* format, va_list args) {
  return writeFormatted(stdout, format, args);
}

int __wrap_fiprintf(FILE* stream, const char* format, ...) {
  va_list args;
  va_start(args, format);
  const int result = writeFormatted(stream, format, args);
  va_end(args);
  return result;
}

int __wrap_vsnprintf(char* out, size_t size, const char* format,
                     va_list args) {
  return vsniprintf(out, size, format, args);
}

int __wrap_snprintf(char* out, size_t size, const char* format, ...) {
  va_list args;
  va_start(args, format);
  const int result = vsniprintf(out, size, format, args);
  va_end(args);
  return result;
}

int __wrap_vsprintf(char* out, const char* format, va_list args) {
  return vsiprintf(out, format, args);
}

int __wrap_sprintf(char* out, const char* format, ...) {
  va_list args;
  va_start(args, format);
  const int result = vsiprintf(out, format, args);
  va_end(args);
  return result;
}

}  // extern "C"

#endif  // ADAPT_COMPACT_STDIO
