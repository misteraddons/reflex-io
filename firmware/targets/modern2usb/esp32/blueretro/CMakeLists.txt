# Changed by MiSTer Addons from upstream BlueRetro; see UPSTREAM.md.
# The following lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.5)

# One version for the Modern2USB pair (#84): the RP2040's PRODUCT_VERSION_*
# with the commit as build metadata, e.g. 1.1.0+g83ffe955, instead of
# ESP-IDF's git describe. Both updaters compare its leading numbers with
# core/modern2usb_update_policy.h's floor.
set(REFLEX_PRODUCT_HEADER
    "${CMAKE_CURRENT_LIST_DIR}/../../../../config/products/modern2usb.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${REFLEX_PRODUCT_HEADER}")
file(STRINGS "${REFLEX_PRODUCT_HEADER}" REFLEX_VERSION_LINES
     REGEX "^#define PRODUCT_VERSION_(MAJOR|MINOR|PATCH) [0-9]+$")
foreach(REFLEX_PART MAJOR MINOR PATCH)
  set(REFLEX_VERSION_${REFLEX_PART} "")
  foreach(REFLEX_LINE IN LISTS REFLEX_VERSION_LINES)
    if(REFLEX_LINE MATCHES "^#define PRODUCT_VERSION_${REFLEX_PART} ([0-9]+)$")
      set(REFLEX_VERSION_${REFLEX_PART} "${CMAKE_MATCH_1}")
    endif()
  endforeach()
  if(REFLEX_VERSION_${REFLEX_PART} STREQUAL "")
    message(FATAL_ERROR "PRODUCT_VERSION_${REFLEX_PART} missing from ${REFLEX_PRODUCT_HEADER}")
  endif()
endforeach()
set(PROJECT_VER
    "${REFLEX_VERSION_MAJOR}.${REFLEX_VERSION_MINOR}.${REFLEX_VERSION_PATCH}")
execute_process(
  COMMAND git describe --always --dirty --abbrev=8 --match=reflex-no-tag
  WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}"
  OUTPUT_VARIABLE REFLEX_GIT_COMMIT
  OUTPUT_STRIP_TRAILING_WHITESPACE
  ERROR_QUIET
  RESULT_VARIABLE REFLEX_GIT_RESULT)
if(REFLEX_GIT_RESULT EQUAL 0 AND NOT REFLEX_GIT_COMMIT STREQUAL "")
  set(PROJECT_VER "${PROJECT_VER}+g${REFLEX_GIT_COMMIT}")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project("ReflexMODERN2USB")
