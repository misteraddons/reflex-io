#pragma once

#include <stdint.h>

// The Linux SDL controller table as a flash image. MODERN2USB keeps it in
// unused RP2040 flash after its settings journal
// (MODERN2USB_RP2040_SDL_TABLE_OFFSET in core/rp2040_update_rollback_format.h),
// so its rollback-sized application carries only the lookup code.
// tools/modern2usb_sdl_table.py builds it from sdl_gamecontrollerdb_generated.inc,
// the same rows USB2DB15 compiles in (the upstream snapshot merged with the
// Reflex overlay), and the BOOTSEL UF2 writes it after the recovery tail. The
// firmware reads it in place through XIP.
//
// Layout, all little-endian: this header, then the mapping, identity, version,
// name-identity and name-blob sections at the header's offsets (each 4-byte
// aligned), then a CRC-32 (zlib/IEEE) of every byte before it. total_size counts
// the CRC. Any change to a record layout or to the selector order of
// SdlGameControllerDbMapping bumps the schema; a table with another schema is
// ignored, so the image falls back to its own maps.

#define SDL_GAMECONTROLLERDB_TABLE_MAGIC 0x54445352u  // "RSDT"
#define SDL_GAMECONTROLLERDB_TABLE_SCHEMA 1u
#define SDL_GAMECONTROLLERDB_TABLE_SHA256_TEXT 65u

struct __attribute__((packed)) SdlGameControllerDbTableHeader {
  uint32_t magic;
  uint8_t schema;
  uint8_t selector_count;
  uint8_t mapping_size;
  uint8_t identity_size;
  uint8_t name_identity_size;
  uint8_t reserved[3];
  uint32_t total_size;
  uint16_t mapping_count;
  uint16_t identity_count;
  uint16_t version_count;
  uint16_t name_identity_count;
  uint16_t name_blob_size;
  uint16_t unique_name_count;
  uint16_t source_records;
  uint16_t compatible_records;
  uint16_t blocked_identities;
  uint16_t deduplicated_payloads;
  uint32_t mappings_offset;
  uint32_t identities_offset;
  uint32_t versions_offset;
  uint32_t name_identities_offset;
  uint32_t name_blob_offset;
  // Upstream snapshot and Reflex overlay hashes, as the generated table
  // records them (the overlay's with line endings folded to LF, or "none").
  char source_sha256[SDL_GAMECONTROLLERDB_TABLE_SHA256_TEXT];
  char overlay_sha256[SDL_GAMECONTROLLERDB_TABLE_SHA256_TEXT];
  uint8_t padding[2];
};

static_assert(sizeof(SdlGameControllerDbTableHeader) == 188,
              "SDL table header layout changed; bump the schema");
