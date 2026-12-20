//  SPDX-License-Identifier: GPL-2.0-only
//
//  bmfdump_main.cpp
//  YogaSMC
//
//  CLI entry point for the bmfdump tool.
//
//  Modes (auto-detects file format from the file header):
//
//    BMF file (starts with FOMB magic):
//      bmfdump [format] <file.bmf|->   parse and emit formatted output
//      bmfdump -d       <file.bmf|->   decompress only, write raw binary to stdout
//
//    AML file (DSDT/SSDT, starts with an ACPI table signature):
//      bmfdump [format] <file.aml>     scan for all embedded WMI BMF buffers,
//                                      emit JSON array (or MOF text) with ACPI
//                                      path, _WDG info, and parsed MOF data
//      bmfdump -d       <file.aml>     for each BMF blob write BOTH:
//                                        <SIG>_<NAME>_<N>.bmf  raw compressed blob
//                                        <SIG>_<NAME>_<N>.bin  decompressed binary
//                                      prints written filenames to stdout
//
//    Output formats (default: --json):
//      --json        compact IORegistry-aligned JSON (1B layout)
//      --ast         lossless 1:1 BmfDocument AST JSON
//      --mof         textual MOF output
//      --mof-compat  textual MOF matching pali/bmfdec bmf2mof output
//
//  Exit code: 0 on success, 1 on any error.

#include "bmfparser/bmf_codec.hpp"
#include "bmfparser/bmf_core.hpp"
#include "bmfparser/bmf_emit.hpp"
#include "wdg_parser.hpp"  // WMI_DATA, kWMI*, le_uuid_dec, wdg_flags_cstr, parse_wdg_buffer
#include "aml_helpers.hpp" // acpi_table_header, decode_pkglength, aml_int_term,
                           // decode_namestring, resolve_path

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace {

enum class OutputFormat {
    Json,
    Ast,
    Mof,
    MofCompat,
};

static inline uint32_t read_le32(const uint8_t *p) {
    uint32_t v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}

static void usage() {
    fprintf(stderr,
        "Usage:\n"
        "  bmfdump [options] <file.bmf|->   parse BMF, emit formatted output\n"
        "  bmfdump -d        <file.bmf|->   decompress only, write raw binary to stdout\n"
        "  bmfdump [options] <file.aml>     scan AML, emit JSON array or MOF text\n"
        "                                   (includes ACPI path, _WDG entries, parsed MOF)\n"
        "  bmfdump -d        <file.aml>     for each blob write <SIG>_<NAME>_<N>.bmf (raw)\n"
        "                                   and <SIG>_<NAME>_<N>.bin (decompressed)\n"
        "\n"
        "Options:\n"
        "  --json        compact IORegistry-aligned JSON (default)\n"
        "  --ast         lossless 1:1 BmfDocument AST JSON\n"
        "  --mof         textual MOF output\n"
        "  --mof-compat  textual MOF matching pali/bmfdec bmf2mof output\n"
        "  -d, --decompress  decompress only\n"
        "  -h, --help    show this help text\n"
        "\n"
        "Format is auto-detected from the file header.\n");
}

static char *read_file(const char *path, size_t *out_len) {
    if (strcmp(path, "-") != 0) {
        FILE *f = fopen(path, "rb");
        if (!f) {
            fprintf(stderr, "bmfdump: cannot open '%s': %s\n", path, strerror(errno));
            return nullptr;
        }
        if (fseek(f, 0, SEEK_END) != 0) {
            fprintf(stderr, "bmfdump: cannot seek '%s': %s\n", path, strerror(errno));
            fclose(f);
            return nullptr;
        }
        long ftell_result = ftell(f);
        if (ftell_result < 0) {
            fprintf(stderr, "bmfdump: cannot tell '%s': %s\n", path, strerror(errno));
            fclose(f);
            return nullptr;
        }
        size_t len = static_cast<size_t>(ftell_result);
        if (fseek(f, 0, SEEK_SET) != 0) {
            fprintf(stderr, "bmfdump: cannot rewind '%s': %s\n", path, strerror(errno));
            fclose(f);
            return nullptr;
        }
        char *buf = static_cast<char *>(malloc(len > 0 ? len : 1));
        if (!buf) {
            fprintf(stderr, "bmfdump: out of memory for '%s'\n", path);
            fclose(f);
            return nullptr;
        }
        if (len > 0 && fread(buf, 1, len, f) != len) {
            fprintf(stderr, "bmfdump: cannot read '%s': %s\n", path, strerror(errno));
            free(buf);
            fclose(f);
            return nullptr;
        }
        fclose(f);
        *out_len = len;
        return buf;
    }

    size_t cap = 65536, len = 0;
    char *buf = static_cast<char *>(malloc(cap));
    if (!buf)
        return nullptr;
    size_t n;
    while ((n = fread(buf + len, 1, cap - len, stdin)) > 0) {
        len += n;
        if (len == cap) {
            char *tmp = static_cast<char *>(realloc(buf, cap *= 2));
            if (!tmp) {
                free(buf);
                return nullptr;
            }
            buf = tmp;
        }
    }
    if (ferror(stdin)) {
        fprintf(stderr, "bmfdump: read error for stdin: %s\n", strerror(errno));
        free(buf);
        return nullptr;
    }
    *out_len = len;
    return buf;
}

static bool write_binary(const void *buf, size_t len, FILE *f = stdout) {
    return fwrite(buf, 1, len, f) == len;
}

static bool write_file(const char *path, const void *buf, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "bmfdump: cannot create '%s': %s\n", path, strerror(errno));
        return false;
    }
    bool ok = write_binary(buf, len, f);
    fclose(f);
    if (!ok)
        fprintf(stderr, "bmfdump: write error for '%s'\n", path);
    return ok;
}

static std::string json_str(const std::string &s) {
    std::string out;
    out += '"';
    for (unsigned char c : s) {
        if      (c == '"')  out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20 || c > 0x7E) {
            char b[8];
            snprintf(b, sizeof(b), "\\u%04x", c);
            out += b;
        } else {
            out += static_cast<char>(c);
        }
    }
    out += '"';
    return out;
}

static std::string wdg_entry_to_json(const WMI_DATA &block) {
    char guid_string[37];
    uuid_t hostUUID;
    le_uuid_dec(block.guid, hostUUID);
    uuid_unparse_lower(hostUUID, guid_string);

    char flags_text[80];
    wdg_flags_cstr(block.flags, flags_text, sizeof(flags_text));

    std::string out = "{\n";
    out += "      \"" kWMIGuid "\": " + json_str(guid_string) + ",\n";
    if (block.flags & ACPI_WMI_EVENT) {
        out += "      \"" kWMINotifyId "\": " + std::to_string(block.notify_id) + ",\n";
    } else {
        char object_id_string[3];
        snprintf(object_id_string, sizeof(object_id_string), "%c%c",
                 block.object_id[0], block.object_id[1]);
        out += "      \"" kWMIObjectId "\": " + json_str(object_id_string) + ",\n";
    }
    out += "      \"" kWMIInstanceCount "\": " + std::to_string(block.instance_count) + ",\n";
    out += "      \"" kWMIFlags "\": " + std::to_string(block.flags) + ",\n";
    out += "      \"" kWMIFlagsText "\": " + json_str(flags_text) + "\n";
    out += "    }";
    return out;
}

// ---------------------------------------------------------------------------
// BMF decompression & parsing
// ---------------------------------------------------------------------------

static bool decompress_bmf(const uint8_t *data, size_t data_len,
                           std::vector<uint8_t> *out, const char *label) {
    BmfHeaderInfo info {};
    BmfStatus st = bmf_probe(data, data_len, &info);
    if (st != BmfStatus::Ok) {
        fprintf(stderr, "bmfdump: [%s] probe failed: %s\n", label, bmf_status_str(st));
        return false;
    }

    out->assign(info.decompressed_size, 0);
    size_t written = 0;
    st = bmf_decompress_into(data, data_len, out->data(), out->size(), &written);
    if (st != BmfStatus::Ok) {
        fprintf(stderr, "bmfdump: [%s] decompress failed: %s\n", label, bmf_status_str(st));
        out->clear();
        return false;
    }
    out->resize(written);
    return true;
}

static bool parse_and_emit_bmf(const uint8_t *data, size_t len,
                               OutputFormat fmt, const char *label,
                               std::string *out) {
    BmfArena arena {};
    bmf_arena_init(&arena, bmf_stdlib_allocator());

    BmfDocument doc {};
    BmfParseResult res = bmf_parse(data, len, &arena, &doc);
    if (res.status != BmfStatus::Ok) {
        fprintf(stderr, "bmfdump: [%s] parse failed at offset %u: %s (%s)\n",
                label, res.error_offset, bmf_status_str(res.status),
                res.error_msg ? res.error_msg : "");
        bmf_arena_destroy(&arena);
        return false;
    }

    switch (fmt) {
        case OutputFormat::Json:
            *out = bmf_emit_json(doc);
            break;
        case OutputFormat::Ast:
            *out = bmf_emit_ast_json(doc);
            break;
        case OutputFormat::Mof:
            *out = bmf_emit_mof(doc, BmfMofOptions{false});
            break;
        case OutputFormat::MofCompat:
            *out = bmf_emit_mof(doc, BmfMofOptions{true});
            break;
    }

    bmf_arena_destroy(&arena);
    return true;
}

// ---------------------------------------------------------------------------
// AML / ACPI table scanning - single forward pass
// ---------------------------------------------------------------------------

struct BmfBlob {
    std::string           wmi_name;   // AML NameSeg, e.g. "WQCC"
    size_t                aml_offset; // byte offset of FOMB magic in the AML file
    size_t                raw_size;   // size of the raw (possibly compressed) blob
    std::string           acpi_path;  // fully-qualified ACPI path of the enclosing scope
    std::vector<WMI_DATA> wdg;        // _WDG entries from the same (or parent) scope
};

static size_t bmf_blob_size(const uint8_t *aml, size_t off, size_t max_end) {
    if (off >= max_end || max_end - off < BMF_HEADER_SIZE)
        return 0;
    const uint32_t ver = read_le32(aml + off + 4);
    if (ver == 1u) {
        const uint32_t csize = read_le32(aml + off + 8);
        if (csize < 4u || csize > max_end - off - BMF_HEADER_SIZE)
            return 0;
        return static_cast<size_t>(BMF_HEADER_SIZE) + csize;
    }
    if (ver < 20u || ver > max_end - off)
        return 0;
    return static_cast<size_t>(ver);
}

static std::vector<BmfBlob> scan_aml(const uint8_t *aml, size_t len) {
    std::vector<BmfBlob> blobs;

    std::vector<std::pair<std::string, size_t>> stk;
    stk.push_back({"\\", len});

    std::map<std::string, std::vector<WMI_DATA>> wdg_map;

    auto nc = [](uint8_t c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; };

    size_t i = sizeof(acpi_table_header);
    while (i < len) {
        while (stk.size() > 1 && i >= stk.back().second)
            stk.pop_back();

        std::string cur = stk.back().first;
        uint8_t op = aml[i];

        // --- MethodOp (0x14) ---
        if (op == 0x14) {
            size_t pkg_off = i + 1;
            size_t hdr;
            size_t pkg_len = decode_pkglength(aml + pkg_off, len - pkg_off, &hdr);
            if (pkg_len > 0 && pkg_off + pkg_len <= len) {
                size_t name_off = pkg_off + hdr;
                std::string name;
                size_t nb = decode_namestring(aml + name_off,
                                              pkg_off + pkg_len - name_off, &name);
                if (nb > 0 && !name.empty()) {
                    std::string seg = name;
                    size_t dot = seg.rfind('.');
                    if (dot != std::string::npos)
                        seg = seg.substr(dot + 1);

                    bool is_wq = (seg.size() == 4 && seg[0] == 'W' && seg[1] == 'Q'
                                  && nc(seg[2]) && nc(seg[3]));
                    if (is_wq) {
                        size_t body_start = name_off + nb + 1;
                        size_t body_end   = pkg_off + pkg_len;
                        for (size_t j = body_start; j + BMF_HEADER_SIZE <= body_end; j++) {
                            if (read_le32(aml + j) == BMF_MAGIC) {
                                size_t bsz = bmf_blob_size(aml, j, body_end);
                                if (bsz) {
                                    blobs.push_back({seg, j, bsz, cur, {}});
                                    j += bsz - 1;
                                }
                            }
                        }
                    }
                    i = pkg_off + pkg_len;
                } else {
                    i++;
                }
            } else {
                i++;
            }
            continue;
        }

        // --- ScopeOp (0x10) or DeviceOp (0x5B 0x82) ---
        {
            size_t opsize = 0;
            if      (op == 0x10)                                 opsize = 1;
            else if (op == 0x5B && i + 1 < len && aml[i + 1] == 0x82) opsize = 2;

            if (opsize) {
                size_t pkg_off = i + opsize;
                size_t hdr;
                size_t pkg_len = decode_pkglength(aml + pkg_off, len - pkg_off, &hdr);
                if (pkg_len > 0 && pkg_off + pkg_len <= len) {
                    size_t name_off = pkg_off + hdr;
                    std::string name;
                    size_t nb = decode_namestring(aml + name_off,
                                                  pkg_off + pkg_len - name_off, &name);
                    if (nb > 0 && !name.empty()) {
                        stk.push_back({resolve_path(cur, name), pkg_off + pkg_len});
                        i = name_off + nb;
                        continue;
                    }
                }
                i++;
                continue;
            }
        }

        // --- NameOp (0x08): look for _WDG or WQxx buffers ---
        if (op == 0x08 && i + 5 < len) {
            const uint8_t *n4 = aml + i + 1;

            if (n4[0] == 0x5F && n4[1] == 0x57 && n4[2] == 0x44 && n4[3] == 0x47
                && aml[i + 5] == 0x11) {
                size_t pkg_off = i + 6;
                size_t hdr;
                size_t pkg_len = decode_pkglength(aml + pkg_off, len - pkg_off, &hdr);
                if (pkg_len > 0 && pkg_off + pkg_len <= len) {
                    size_t sz_off = pkg_off + hdr;
                    size_t sz_bytes;
                    aml_int_term(aml + sz_off, pkg_off + pkg_len - sz_off, &sz_bytes);
                    if (sz_bytes) {
                        size_t data_off = sz_off + sz_bytes;
                        size_t data_len = pkg_off + pkg_len - data_off;
                        wdg_map[cur] = parse_wdg_buffer(aml + data_off, data_len);
                        i = pkg_off + pkg_len;
                        continue;
                    }
                }
            }

            if (n4[0] == 'W' && n4[1] == 'Q' && nc(n4[2]) && nc(n4[3])
                && aml[i + 5] == 0x11) {
                std::string wq_name(reinterpret_cast<const char *>(n4), 4);
                size_t pkg_off = i + 6;
                size_t hdr;
                size_t pkg_len = decode_pkglength(aml + pkg_off, len - pkg_off, &hdr);
                if (pkg_len > 0 && pkg_off + pkg_len <= len) {
                    size_t sz_off = pkg_off + hdr;
                    size_t sz_bytes;
                    aml_int_term(aml + sz_off, pkg_off + pkg_len - sz_off, &sz_bytes);
                    if (sz_bytes) {
                        size_t data_off = sz_off + sz_bytes;
                        size_t buf_end  = pkg_off + pkg_len;
                        if (data_off + BMF_HEADER_SIZE <= buf_end &&
                            read_le32(aml + data_off) == BMF_MAGIC) {
                            size_t bsz = bmf_blob_size(aml, data_off, buf_end);
                            if (bsz)
                                blobs.push_back({wq_name, data_off, bsz, cur, {}});
                        }
                        i = pkg_off + pkg_len;
                        continue;
                    }
                }
            }
        }

        i++;
    }

    for (auto &b : blobs) {
        std::string path = b.acpi_path;
        while (true) {
            auto it = wdg_map.find(path);
            if (it != wdg_map.end()) {
                b.wdg = it->second;
                break;
            }
            size_t dot = path.rfind('.');
            if (dot == std::string::npos)
                break;
            path = path.substr(0, dot);
        }
    }

    return blobs;
}

static const acpi_table_header *is_acpi_table(const uint8_t *buf, size_t len) {
    if (len < sizeof(acpi_table_header))
        return nullptr;
    const auto *hdr = reinterpret_cast<const acpi_table_header *>(buf);
    if (strncmp(hdr->signature, "DSDT", 4) != 0 &&
        strncmp(hdr->signature, "SSDT", 4) != 0)
        return nullptr;
    if (hdr->length != static_cast<uint32_t>(len))
        return nullptr;
    return hdr;
}

static std::string device_seg(const std::string &acpi_path) {
    size_t dot = acpi_path.rfind('.');
    if (dot != std::string::npos)
        return acpi_path.substr(dot + 1);
    size_t bs = acpi_path.rfind('\\');
    if (bs != std::string::npos && bs + 1 < acpi_path.size())
        return acpi_path.substr(bs + 1);
    return "ROOT";
}

static std::string make_filename(const char *sig, const std::string &device,
                                 const std::string &wmi_name, const char *ext) {
    char buf[128];
    snprintf(buf, sizeof(buf), "%.4s_%s_%s.%s",
             sig, device.c_str(), wmi_name.c_str(), ext);
    return buf;
}

// ---------------------------------------------------------------------------
// Single-BMF-file and AML-file processing
// ---------------------------------------------------------------------------

static int process_bmf_file(const uint8_t *raw, size_t raw_len,
                            bool decompress_only, OutputFormat fmt) {
    std::vector<uint8_t> dec;
    if (!decompress_bmf(raw, raw_len, &dec, "input"))
        return 1;
    if (decompress_only)
        return write_binary(dec.data(), dec.size()) ? 0 : 1;

    std::string out;
    if (!parse_and_emit_bmf(dec.data(), dec.size(), fmt, "input", &out))
        return 1;
    if (fmt == OutputFormat::Mof || fmt == OutputFormat::MofCompat)
        fputs(out.c_str(), stdout);
    else
        printf("%s\n", out.c_str());
    return 0;
}

static int process_aml_file(const uint8_t *raw, size_t raw_len,
                            const acpi_table_header *hdr,
                            bool decompress_only, OutputFormat fmt) {
    std::vector<BmfBlob> blobs = scan_aml(raw, raw_len);
    if (blobs.empty()) {
        fprintf(stderr, "bmfdump: no BMF buffers found in AML file\n");
        return 1;
    }
    fprintf(stderr, "bmfdump: found %zu BMF blob(s) in %.4s\n",
            blobs.size(), hdr->signature);

    struct BlobInfo {
        std::string dev;
        std::string label;
    };
    auto blob_info = [&](const BmfBlob &b) -> BlobInfo {
        BlobInfo info;
        info.dev = device_seg(b.acpi_path);
        char buf[64];
        snprintf(buf, sizeof(buf), "%.4s/%s_%s",
                 hdr->signature, info.dev.c_str(), b.wmi_name.c_str());
        info.label = buf;
        return info;
    };

    if (decompress_only) {
        int errors = 0;
        for (const auto &b : blobs) {
            auto info = blob_info(b);

            std::string bmf_path = make_filename(hdr->signature, info.dev, b.wmi_name, "bmf");
            if (write_file(bmf_path.c_str(), raw + b.aml_offset, b.raw_size))
                printf("%s\n", bmf_path.c_str());
            else
                ++errors;

            std::vector<uint8_t> dec;
            if (!decompress_bmf(raw + b.aml_offset, b.raw_size, &dec, info.label.c_str())) {
                ++errors;
                continue;
            }
            std::string bin_path = make_filename(hdr->signature, info.dev, b.wmi_name, "bin");
            if (write_file(bin_path.c_str(), dec.data(), dec.size()))
                printf("%s\n", bin_path.c_str());
            else
                ++errors;
        }
        return errors ? 1 : 0;
    }

    const bool mof_mode = (fmt == OutputFormat::Mof || fmt == OutputFormat::MofCompat);
    if (!mof_mode)
        printf("[\n");

    bool first = true;
    int errors = 0;

    for (const auto &b : blobs) {
        auto info = blob_info(b);

        std::vector<uint8_t> dec;
        if (!decompress_bmf(raw + b.aml_offset, b.raw_size, &dec, info.label.c_str())) {
            ++errors;
            continue;
        }

        std::string rendered;
        if (!parse_and_emit_bmf(dec.data(), dec.size(), fmt, info.label.c_str(), &rendered)) {
            ++errors;
            continue;
        }

        if (mof_mode) {
            if (!first)
                printf("\n");
            first = false;
            printf("// === %s (%s @ %zu) ===\n%s",
                   info.label.c_str(), b.acpi_path.c_str(), b.aml_offset, rendered.c_str());
            continue;
        }

        if (!first)
            printf(",\n");
        first = false;

        std::string wdg_json;
        if (b.wdg.empty()) {
            wdg_json = "[]";
        } else {
            wdg_json = "[\n";
            for (size_t wi = 0; wi < b.wdg.size(); wi++) {
                wdg_json += "    " + wdg_entry_to_json(b.wdg[wi]);
                if (wi + 1 < b.wdg.size())
                    wdg_json += ",";
                wdg_json += "\n";
            }
            wdg_json += "  ]";
        }

        printf("{\n"
               "  \"name\": %s,\n"
               "  \"offset\": %zu,\n"
               "  \"acpi_path\": %s,\n"
               "  \"wdg\": %s,\n"
               "  \"data\": %s\n"
               "}",
               json_str(b.wmi_name).c_str(),
               b.aml_offset,
               json_str(b.acpi_path).c_str(),
               wdg_json.c_str(),
               rendered.c_str());
    }

    if (!mof_mode)
        printf("\n]\n");
    return errors ? 1 : 0;
}

}  // namespace

int main(int argc, const char *argv[]) {
    bool decompress_only = false;
    OutputFormat fmt = OutputFormat::Json;
    const char *path = nullptr;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--decompress") == 0) {
            decompress_only = true;
        } else if (strcmp(argv[i], "--json") == 0) {
            fmt = OutputFormat::Json;
        } else if (strcmp(argv[i], "--ast") == 0) {
            fmt = OutputFormat::Ast;
        } else if (strcmp(argv[i], "--mof") == 0) {
            fmt = OutputFormat::Mof;
        } else if (strcmp(argv[i], "--mof-compat") == 0) {
            fmt = OutputFormat::MofCompat;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage();
            return 0;
        } else if (argv[i][0] == '-' && argv[i][1]) {
            fprintf(stderr, "bmfdump: unknown option '%s'\n", argv[i]);
            usage();
            return 1;
        } else if (!path) {
            path = argv[i];
        } else {
            fprintf(stderr, "bmfdump: unexpected argument '%s'\n", argv[i]);
            usage();
            return 1;
        }
    }
    if (!path) {
        usage();
        return 1;
    }

    size_t raw_len = 0;
    char *raw_buf = read_file(path, &raw_len);
    if (!raw_buf)
        return 1;
    const auto *raw = reinterpret_cast<const uint8_t *>(raw_buf);

    if (raw_len < BMF_HEADER_SIZE) {
        fprintf(stderr, "bmfdump: file too small (%zu bytes)\n", raw_len);
        free(raw_buf);
        return 1;
    }

    int ret = 1;
    const acpi_table_header *acpi_hdr = is_acpi_table(raw, raw_len);
    if (read_le32(raw) == BMF_MAGIC) {
        ret = process_bmf_file(raw, raw_len, decompress_only, fmt);
    } else if (acpi_hdr) {
        if (decompress_only && strcmp(path, "-") == 0) {
            fprintf(stderr, "bmfdump: -d AML mode writes files; stdin not supported\n");
            free(raw_buf);
            return 1;
        }
        ret = process_aml_file(raw, raw_len, acpi_hdr, decompress_only, fmt);
    } else {
        fprintf(stderr, "bmfdump: unrecognised format "
                "(expected FOMB magic or DSDT/SSDT table header)\n");
    }

    free(raw_buf);
    return ret;
}
