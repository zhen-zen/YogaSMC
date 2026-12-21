//  SPDX-License-Identifier: GPL-2.0-only
//
//  wdg_parser.hpp
//  YogaSMC
//
//  Shared WMI _WDG struct definition and low-level parsing helpers.
//  Included by both WMI.cpp (kernel KEXT) and bmfdump_main.cpp (userspace CLI).
//
//  All builds get: BMF_DATA_WMI_BUFFER, WMI_DATA, ACPI_WMI_* flags, kWMI*
//  property keys, le_uuid_dec, wdg_flags_cstr.
//  Kernel builds additionally get: wdg_entry_to_dict.
//  Userspace builds additionally get: parse_wdg_buffer.

#ifndef wdg_parser_hpp
#define wdg_parser_hpp

#include <stdint.h>
#include <string.h>
#include <uuid/uuid.h>

#ifdef KERNEL
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <libkern/libkern.h>
#include "common.h"
#endif

// Standard ACPI WMI GUID for the Binary MOF (BMF) data buffer.
#define BMF_DATA_WMI_BUFFER "05901221-d566-11d1-b2f0-00a0c9062910"

// ---------------------------------------------------------------------------
// WMI flags – single canonical definition used by both kernel and userspace.
// Values match the ACPI WMI specification (also used as ACPI_WMI_* in WMI.h).
// ---------------------------------------------------------------------------

/*
 * If the GUID data block is marked as expensive, we must enable and
 * explicitily disable data collection.
 */

enum {
    ACPI_WMI_EXPENSIVE = 0x1,
    ACPI_WMI_METHOD    = 0x2,
    ACPI_WMI_STRING    = 0x4,
    ACPI_WMI_EVENT     = 0x8,
};

// ---------------------------------------------------------------------------
// WMI_DATA – 20-byte packed descriptor stored in the _WDG buffer.
// One entry per GUID; repeated for as many GUIDs as the device exposes.
// ---------------------------------------------------------------------------
struct __attribute__((packed)) WMI_DATA {
    uint8_t guid[16];           // Windows mixed-endian (DWORD LE, WORD LE, WORD LE, 8 bytes BE)
    union {
        char    object_id[2];   // two-char suffix for WQxx/WMxx/WSxx ACPI methods
        struct {
            uint8_t notify_id;  // notify value when ACPI_WMI_EVENT is set
            uint8_t reserved;
        };
    };
    uint8_t instance_count;
    uint8_t flags;              // combination of ACPI_WMI_* above
};

#define WMI_DATA_SIZE sizeof(WMI_DATA)

// ---------------------------------------------------------------------------
// UUID helpers (endian-neutral; no OSSwap dependency)
// ---------------------------------------------------------------------------

// Convert a WMI mixed-endian GUID (as stored in WMI_DATA::guid) to
// RFC-4122 big-endian form suitable for uuid_unparse_lower.
static inline void le_uuid_dec(const uint8_t *le, uint8_t *host) {
    host[0]=le[3]; host[1]=le[2]; host[2]=le[1]; host[3]=le[0];  // DWORD LE->BE
    host[4]=le[5]; host[5]=le[4];                                 // WORD  LE->BE
    host[6]=le[7]; host[7]=le[6];                                 // WORD  LE->BE
    memcpy(host+8, le+8, 8);                                      // last 8: verbatim
}

// ---------------------------------------------------------------------------
// Flags helper – available in both kernel and userspace builds.
// Writes a human-readable flag string ("NONE", "METHOD", "EXPENSIVE EVENT", ...)
// into out[0..cap).
// ---------------------------------------------------------------------------
static inline void wdg_flags_cstr(uint8_t f, char *out, size_t cap) {
    out[0] = '\0';
    if (!f) { strlcat(out, "NONE", cap); return; }
    if (f & ACPI_WMI_EXPENSIVE) strlcat(out, "EXPENSIVE ", cap);
    if (f & ACPI_WMI_METHOD)    strlcat(out, "METHOD ", cap);
    if (f & ACPI_WMI_STRING)    strlcat(out, "STRING ", cap);
    if (f & ACPI_WMI_EVENT)     strlcat(out, "EVENT ", cap);
    size_t len = strlen(out);
    if (len > 0 && out[len-1] == ' ') out[len-1] = '\0';  // trim trailing space
}

// ---------------------------------------------------------------------------
// WDG property keys – used as both IOKit property names (kernel) and JSON
// keys (userspace).  Single definition avoids divergence between the two.
// ---------------------------------------------------------------------------
#define kWMIGuid          "guid"
#define kWMIObjectId      "object-id"
#define kWMINotifyId      "notify-id"
#define kWMIInstanceCount "instance-count"
#define kWMIFlags         "flags"
#define kWMIFlagsText     "flags-text"

// ---------------------------------------------------------------------------
// Kernel-only helpers
// ---------------------------------------------------------------------------
#ifdef KERNEL

// wdg_entry_to_dict – builds an IOKit OSDictionary from one WMI_DATA entry.
// Caller must release the returned object.
static inline OSDictionary *wdg_entry_to_dict(const WMI_DATA *block) {
    char guid_string[37];
    char object_id_string[3];
    OSDictionary *dict = OSDictionary::withCapacity(7);

    uuid_t hostUUID;

    le_uuid_dec(block->guid, hostUUID);
    uuid_unparse_lower(hostUUID, guid_string);

    setPropertyString(dict, kWMIGuid, guid_string);

    if (block->flags & ACPI_WMI_EVENT) {
        setPropertyNumber(dict, kWMINotifyId, block->notify_id, 8);
    } else {
        snprintf(object_id_string, 3, "%c%c", block->object_id[0], block->object_id[1]);
        setPropertyString(dict, kWMIObjectId, object_id_string);
    }

    setPropertyNumber(dict, kWMIInstanceCount, block->instance_count, 8);
    setPropertyNumber(dict, kWMIFlags, block->flags, 8);

    char flags_text[80];
    wdg_flags_cstr(block->flags, flags_text, sizeof(flags_text));
    setPropertyString(dict, kWMIFlagsText, flags_text);

#ifdef DEBUG
    setPropertyBytes(dict, "raw", block, WMI_DATA_SIZE);
#endif
    return dict;
}

#endif  // KERNEL

// ---------------------------------------------------------------------------
// Userspace-only helpers
// ---------------------------------------------------------------------------
#ifndef KERNEL

#include <string>
#include <vector>

// Parse a raw _WDG buffer into a vector of WMI_DATA records.
// len must be a multiple of WMI_DATA_SIZE; trailing partial entries are ignored.
static inline std::vector<WMI_DATA> parse_wdg_buffer(const uint8_t *buf, size_t len) {
    std::vector<WMI_DATA> v;
    for (size_t off = 0; off + WMI_DATA_SIZE <= len; off += WMI_DATA_SIZE) {
        WMI_DATA w;
        memcpy(&w, buf + off, WMI_DATA_SIZE);
        v.push_back(w);
    }
    return v;
}

#endif  // !KERNEL

#endif  // wdg_parser_hpp
