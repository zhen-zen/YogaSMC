//  SPDX-License-Identifier: GPL-2.0-only
//
//  aml_helpers.hpp
//  YogaSMC
//
//  AML / ACPI bytecode decoding primitives.
//
//  Kernel-compatible section (no stdlib dependency):
//    acpi_table_header, decode_pkglength, aml_int_term
//
//  Userspace-only section (#ifndef KERNEL):
//    decode_namestring, resolve_path

#ifndef aml_helpers_hpp
#define aml_helpers_hpp

#include <stdint.h>
#include <string.h>

// ---------------------------------------------------------------------------
// ACPI common table header  (ACPI spec §5.2.6)
//
// Mirrors Linux include/acpi/actbl.h struct acpi_table_header (lines 61-78).
// All ACPI description tables except RSDP and FACS share this 36-byte header.
// ---------------------------------------------------------------------------
struct __attribute__((packed)) acpi_table_header {
    char     signature[4];           // ASCII table identifier (not NUL-terminated)
    uint32_t length;                 // Length of table in bytes, including this header
    uint8_t  revision;               // ACPI specification minor version number
    uint8_t  checksum;               // Entire table must sum to zero
    char     oem_id[6];              // ASCII OEM identification
    char     oem_table_id[8];        // ASCII OEM table identification
    uint32_t oem_revision;           // OEM revision number
    char     asl_compiler_id[4];     // ASCII ASL compiler vendor ID
    uint32_t asl_compiler_revision;  // ASL compiler revision
};
static_assert(sizeof(acpi_table_header) == 36,
              "acpi_table_header must be exactly 36 bytes per ACPI spec");

// ---------------------------------------------------------------------------
// Decode AML PkgLength.  Returns the package length (which INCLUDES the
// encoding bytes per ACPI spec).  Sets *hdr_bytes to bytes consumed by
// the PkgLength field itself.  Returns 0 on failure.
// ---------------------------------------------------------------------------
static inline size_t decode_pkglength(const uint8_t *p, size_t avail,
                                      size_t *hdr_bytes) {
    if (avail < 1) return 0;
    uint8_t first = p[0];
    size_t extra = (first >> 6) & 0x3u;
    if (avail < 1 + extra) return 0;
    *hdr_bytes = 1 + extra;
    switch (extra) {
        case 0: return first & 0x3Fu;
        case 1: return ((uint32_t)p[1] << 4)  | (first & 0x0Fu);
        case 2: return ((uint32_t)p[2] << 12) | ((uint32_t)p[1] << 4) | (first & 0x0Fu);
        default:return ((uint32_t)p[3] << 20) | ((uint32_t)p[2] << 12) |
                       ((uint32_t)p[1] << 4)  | (first & 0x0Fu);
    }
}

// ---------------------------------------------------------------------------
// Decode an AML integer TermArg (ByteConst, WordConst, DWordConst, Zero/One/Ones).
// Returns the value; sets *bytes_used (0 on unrecognised opcode).
// ---------------------------------------------------------------------------
static inline uint32_t aml_int_term(const uint8_t *p, size_t avail,
                                    size_t *bytes_used) {
    if (!avail) { *bytes_used = 0; return 0; }
    switch (p[0]) {
        case 0x00: *bytes_used=1; return 0;
        case 0x01: *bytes_used=1; return 1;
        case 0xFF: *bytes_used=1; return 0xFF;
        case 0x0A: *bytes_used=2; return avail>=2?p[1]:0;
        case 0x0B: *bytes_used=3; return avail>=3?(uint32_t)(p[2]<<8|p[1]):0;
        case 0x0C: *bytes_used=5; return avail>=5?
            ((uint32_t)p[4]<<24|(uint32_t)p[3]<<16|(uint32_t)p[2]<<8|p[1]):0;
        default:   *bytes_used=0; return 0;
    }
}

// ---------------------------------------------------------------------------
// Userspace-only helpers (require std::string)
// ---------------------------------------------------------------------------
#ifndef KERNEL

#include <string>

// Decode AML NameString at p[0..avail).
// Fills *out with the name and returns bytes consumed (0 on failure).
static inline size_t decode_namestring(const uint8_t *p, size_t avail,
                                       std::string *out) {
    size_t pos = 0;
    std::string prefix;
    if (pos < avail && p[pos] == 0x5C) { prefix = "\\"; pos++; }
    else { while (pos < avail && p[pos] == 0x5E) { prefix += '^'; pos++; } }
    if (pos >= avail) { *out = prefix; return pos; }
    if (p[pos] == 0x00) { *out = prefix; return pos + 1; }   // NullName

    // AML NameSeg: first byte [A-Z_], bytes 1-3 [A-Z0-9_]
    auto ns  = [](uint8_t c){ return (c>='A'&&c<='Z')||c=='_'; };
    auto nc  = [](uint8_t c){ return (c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'; };
    auto seg = [&](const uint8_t *s) { return ns(s[0])&&nc(s[1])&&nc(s[2])&&nc(s[3]); };

    if (p[pos] == 0x2E) {   // DualNamePrefix
        pos++;
        if (pos + 8 > avail || !seg(p+pos) || !seg(p+pos+4)) return 0;
        *out = prefix + std::string((char*)p+pos,4) + "." + std::string((char*)p+pos+4,4);
        return pos + 8;
    }
    if (p[pos] == 0x2F) {   // MultiNamePrefix
        pos++;
        if (pos >= avail) return 0;
        uint8_t cnt = p[pos++];
        if (!cnt || pos + (size_t)cnt*4 > avail) return 0;
        std::string r = prefix;
        for (uint8_t k = 0; k < cnt; k++) {
            if (!seg(p+pos+k*4)) return 0;
            if (k) r += '.';
            r += std::string((char*)p+pos+k*4, 4);
        }
        *out = r; return pos + (size_t)cnt*4;
    }
    if (ns(p[pos])) {
        if (pos + 4 > avail || !seg(p+pos)) return 0;
        *out = prefix + std::string((char*)p+pos, 4);
        return pos + 4;
    }
    *out = prefix; return pos;
}

// Resolve a (possibly relative) AML name against the current scope path.
static inline std::string resolve_path(const std::string &cur,
                                       const std::string &name) {
    if (name.empty()) return cur;
    if (name[0] == '\\') return name;
    int parents = 0; size_t pos = 0;
    while (pos < name.size() && name[pos] == '^') { parents++; pos++; }
    std::string base = cur;
    for (int i = 0; i < parents; i++) {
        size_t dot = base.rfind('.');
        base = (dot != std::string::npos) ? base.substr(0,dot) : "\\";
    }
    std::string rel = name.substr(pos);
    if (rel.empty()) return base;
    return (base == "\\") ? "\\" + rel : base + "." + rel;
}

#endif  // !KERNEL

#endif  // aml_helpers_hpp
