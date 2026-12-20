cmake_minimum_required(VERSION 3.13)

if(NOT DEFINED REFLEX_FRAMEWORK_DIR)
  message(FATAL_ERROR "REFLEX_FRAMEWORK_DIR is required")
endif()
if(NOT DEFINED REFLEX_PROJECT_ROOT)
  message(FATAL_ERROR "REFLEX_PROJECT_ROOT is required")
endif()

set(PICO_BOARD pico)
set(PICO_PLATFORM rp2040)
set(PICO_CYW43_SUPPORTED 0)
set(PICO_SDK_PATH "${REFLEX_FRAMEWORK_DIR}/pico-sdk")
include("${REFLEX_FRAMEWORK_DIR}/ota/pico_sdk_import.cmake")

project(reflex_modern2usb_stage3_v2 C CXX ASM)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_BUILD_TYPE Release)
set(PICO_COPY_TO_RAM 1)

pico_sdk_init()

add_executable(reflex_modern2usb_stage3_v2
  rp2040_stage3_v2.c
  "${REFLEX_FRAMEWORK_DIR}/ota/ota_lfs.c"
  "${REFLEX_FRAMEWORK_DIR}/ota/ota_clocks.c"
  "${REFLEX_FRAMEWORK_DIR}/libraries/LittleFS/lib/littlefs/lfs.c"
  "${REFLEX_FRAMEWORK_DIR}/libraries/LittleFS/lib/littlefs/lfs_util.c"
  "${REFLEX_FRAMEWORK_DIR}/ota/uzlib/src/tinflate.c"
  "${REFLEX_FRAMEWORK_DIR}/ota/uzlib/src/tinfgzip.c"
)

target_include_directories(reflex_modern2usb_stage3_v2 PRIVATE
  "${REFLEX_FRAMEWORK_DIR}/ota"
  "${REFLEX_PROJECT_ROOT}/firmware/core"
)

pico_enable_stdio_usb(reflex_modern2usb_stage3_v2 0)
pico_enable_stdio_uart(reflex_modern2usb_stage3_v2 0)

target_compile_definitions(reflex_modern2usb_stage3_v2 PUBLIC
  PICO_FLASH_SIZE_BYTES=2097152
  PICO_XOSC_STARTUP_DELAY_MULTIPLIER=64
  PICO_RP2040_B0_SUPPORTED=1
  PICO_RP2040_B1_SUPPORTED=1
  PICO_RP2040_B2_SUPPORTED=1
  PICO_PRINTF_SUPPORT_FLOAT=0
  PICO_PRINTF_SUPPORT_LONG_LONG=0
  PICO_RUNTIME_INIT_AEABI_BIT_OPS=00090
  PICO_RUNTIME_INIT_AEABI_MEM_OPS=00091
  LIB_PICO_PRINTF_NONE=1
  LFS_READONLY=1
  LFS_NO_DEBUG=1
  LFS_NO_WARN=1
  LFS_NO_ERROR=1
  LFS_NO_ASSERT=1
  LFS_NO_MALLOC=1
  PICO_PANIC_FUNCTION=
  PICO_TIME_DEFAULT_ALARM_POOL_DISABLED=1
  PICO_NO_BINARY_INFO=1
)

target_compile_options(reflex_modern2usb_stage3_v2 PUBLIC
  -fno-exceptions
  -ffunction-sections
  -fdata-sections
  -Os
  -Wall
  -Werror
  $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
)

target_link_options(reflex_modern2usb_stage3_v2 PUBLIC
  -Wl,--wrap=clocks_init
  -Wl,--wrap=exit
  -Wl,--wrap=atexit
  -Wl,--wrap=panic_unsupported
  -Wl,--wrap=panic
  -Wl,--wrap=hard_assertion_failure
  -Wl,--gc-sections
)

file(READ "${REFLEX_FRAMEWORK_DIR}/ota/memmap_ota_rp2040.ld"
     STAGE3_LINKER_TEXT)
string(REPLACE
  ".globals (NOLOAD) : {\n    } > GLOBALS"
  ".globals (NOLOAD) : {\n        *(.globals)\n        *(.globals.*)\n    } > GLOBALS"
  STAGE3_LINKER_TEXT "${STAGE3_LINKER_TEXT}")
set(STAGE3_LINKER_SCRIPT
    "${CMAKE_CURRENT_BINARY_DIR}/memmap_reflex_stage3_v2.ld")
file(WRITE "${STAGE3_LINKER_SCRIPT}" "${STAGE3_LINKER_TEXT}")
set_target_properties(reflex_modern2usb_stage3_v2 PROPERTIES
  PICO_TARGET_LINKER_SCRIPT "${STAGE3_LINKER_SCRIPT}"
)

target_link_libraries(reflex_modern2usb_stage3_v2
  pico_platform
  pico_standard_link
  hardware_irq
  hardware_flash
  pico_time
  hardware_gpio
  hardware_uart
  hardware_resets
  hardware_clocks
  pico_stdlib
)

set(STAGE3_BIN "${CMAKE_CURRENT_BINARY_DIR}/reflex_modern2usb_stage3_v2.bin")
set(STAGE3_OBJ "${CMAKE_CURRENT_BINARY_DIR}/reflex_modern2usb_stage3_v2.o")
add_custom_command(
  OUTPUT "${STAGE3_OBJ}"
  COMMAND "${CMAKE_OBJCOPY}" -O binary
          "$<TARGET_FILE:reflex_modern2usb_stage3_v2>" "${STAGE3_BIN}"
  COMMAND "${CMAKE_LINKER}" -r -A armv6-m -b binary
          -o "${STAGE3_OBJ}" "${STAGE3_BIN}"
  COMMAND "${CMAKE_OBJCOPY}" --rename-section .data=.OTA "${STAGE3_OBJ}"
  DEPENDS reflex_modern2usb_stage3_v2
  VERBATIM
)
add_custom_target(reflex_stage3_blob ALL DEPENDS "${STAGE3_OBJ}")
