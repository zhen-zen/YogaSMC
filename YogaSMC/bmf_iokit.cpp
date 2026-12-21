//  SPDX-License-Identifier: GPL-2.0-only
//
//  bmf_iokit.cpp
//  YogaSMC
//
//  Kernel-only adapter bridging freestanding bmfparser 2.0 (BmfDocument)
//  to IOKit OSObject trees published in IORegistry.

#ifdef KERNEL

#include "bmf_iokit.hpp"

#include <IOKit/IOLib.h>
#include <libkern/libkern.h>

namespace {

static void *iokit_alloc(size_t bytes, void * /*ctx*/) {
    return IOMalloc(bytes);
}

static void iokit_free(void *ptr, size_t bytes, void * /*ctx*/) {
    if (ptr)
        IOFree(ptr, bytes);
}

#define SET_OBJ_RELEASE(dict, key, obj) \
    do { \
        OSObject *_bmf_obj = (obj); \
        if (_bmf_obj) { \
            if ((dict) && (key)) \
                (dict)->setObject((key), _bmf_obj); \
            _bmf_obj->release(); \
        } \
    } while (0)

#define APPEND_OBJ_RELEASE(arr, obj) \
    do { \
        OSObject *_bmf_obj = (obj); \
        if (_bmf_obj) { \
            if (arr) \
                (arr)->setObject(_bmf_obj); \
            _bmf_obj->release(); \
        } \
    } while (0)

static inline void set_str(OSDictionary *dict, const char *key, const char *val) {
    if (!dict || !key || !val)
        return;
    OSString *s = OSString::withCString(val);
    if (s) {
        dict->setObject(key, s);
        s->release();
    }
}

static inline void set_i32(OSDictionary *dict, const char *key, int32_t val) {
    if (!dict || !key)
        return;
    OSNumber *n = OSNumber::withNumber(static_cast<uint32_t>(val), 32);
    if (n != nullptr) {
        dict->setObject(key, n);
        n->release();
    }
}

static inline void set_u32(OSDictionary *dict, const char *key, uint32_t val) {
    if (!dict || !key)
        return;
    OSNumber *n = OSNumber::withNumber(val, 32);
    if (n != nullptr) {
        dict->setObject(key, n);
        n->release();
    }
}

// Always returns a freshly allocated (+1 retained) OSObject, or nullptr.
// Empty and Boolean values are handled directly in set_bmf_value().
static OSObject *create_os_value(const BmfValue &v) {
    switch (v.kind) {
        case BmfValueKind::Empty:
        case BmfValueKind::Boolean:
            return nullptr;
        case BmfValueKind::Sint32:
            return OSNumber::withNumber(static_cast<uint32_t>(v.i32), 32);
        case BmfValueKind::String:
            return OSString::withCString(v.str.ptr ? v.str.ptr : "");
        case BmfValueKind::BooleanArray: {
            OSArray *arr = OSArray::withCapacity(v.count > 0 ? v.count : 1);
            if (!arr) return nullptr;
            for (uint32_t i = 0; i < v.count; ++i)
                arr->setObject(v.b_arr[i] ? kOSBooleanTrue : kOSBooleanFalse);
            return arr;
        }
        case BmfValueKind::Sint32Array: {
            OSArray *arr = OSArray::withCapacity(v.count > 0 ? v.count : 1);
            if (!arr) return nullptr;
            for (uint32_t i = 0; i < v.count; ++i)
                APPEND_OBJ_RELEASE(arr, OSNumber::withNumber(static_cast<uint32_t>(v.i32_arr[i]), 32));
            return arr;
        }
        case BmfValueKind::StringArray: {
            OSArray *arr = OSArray::withCapacity(v.count > 0 ? v.count : 1);
            if (!arr) return nullptr;
            for (uint32_t i = 0; i < v.count; ++i)
                APPEND_OBJ_RELEASE(arr, OSString::withCString(v.str_arr[i].ptr ? v.str_arr[i].ptr : ""));
            return arr;
        }
        case BmfValueKind::RawBytes:
            return OSData::withBytes(v.raw.ptr, v.raw.len);
    }
    return nullptr;
}

static void set_bmf_value(OSDictionary *dict, const char *key, const BmfValue &v) {
    if (!dict || !key)
        return;
    if (v.kind == BmfValueKind::Empty)
        return;
    if (v.kind == BmfValueKind::Boolean) {
        dict->setObject(key, v.b ? kOSBooleanTrue : kOSBooleanFalse);
        return;
    }
    OSObject *obj = create_os_value(v);
    if (obj) {
        dict->setObject(key, obj);
        obj->release();
    }
}

static void format_compact_type(const BmfProperty &p, char *buf, size_t cap) {
    if (p.type == BmfDataType::Object && !p.object_type.empty()) {
        if (p.is_array) {
            if (p.has_array_max)
                snprintf(buf, cap, "object:%s[%d]", p.object_type.ptr, p.array_max);
            else
                snprintf(buf, cap, "object:%s[]", p.object_type.ptr);
        } else {
            snprintf(buf, cap, "object:%s", p.object_type.ptr);
        }
        return;
    }

    const char *base = bmf_data_type_name(p.type);
    if (p.is_array) {
        if (p.has_array_max)
            snprintf(buf, cap, "%s[%d]", base, p.array_max);
        else
            snprintf(buf, cap, "%s[]", base);
    } else {
        snprintf(buf, cap, "%s", base);
    }
}

static const char *compact_direction(BmfParamDirection d) {
    switch (d) {
        case BmfParamDirection::In:      return "in";
        case BmfParamDirection::Out:     return "out";
        case BmfParamDirection::InOut:   return "in, out";
        case BmfParamDirection::Unknown: break;
    }
    return "unknown";
}

static bool is_array_stringifiable(const BmfValue &v) {
    return v.kind == BmfValueKind::StringArray || v.kind == BmfValueKind::Sint32Array;
}

static void populate_flat_qualifiers(OSDictionary *dict,
                                     const BmfQualifier *quals,
                                     uint32_t count,
                                     bool skip_cimtype,
                                     bool skip_array_max,
                                     bool skip_param_meta) {
    int vm_idx = -1;
    int val_idx = -1;
    for (uint32_t i = 0; i < count; ++i) {
        const BmfQualifier &q = quals[i];
        if (!q.name.ptr)
            continue;
        if (bmf_ieq(q.name.ptr, "ValueMap") && is_array_stringifiable(q.value))
            vm_idx = static_cast<int>(i);
        else if (bmf_ieq(q.name.ptr, "Values") && q.value.kind == BmfValueKind::StringArray)
            val_idx = static_cast<int>(i);
    }

    const bool zip_valuemap = (vm_idx >= 0 && val_idx >= 0 &&
                               quals[vm_idx].value.count == quals[val_idx].value.count);

    for (uint32_t i = 0; i < count; ++i) {
        const BmfQualifier &q = quals[i];
        if (!q.name.ptr)
            continue;
        if (skip_cimtype && q.value.kind == BmfValueKind::String && bmf_ieq(q.name.ptr, "CIMTYPE"))
            continue;
        if (skip_array_max && q.value.kind == BmfValueKind::Sint32 && bmf_ieq(q.name.ptr, "MAX"))
            continue;
        if (skip_param_meta) {
            if (q.value.kind == BmfValueKind::Sint32 && bmf_ieq(q.name.ptr, "ID"))
                continue;
            if (q.value.kind == BmfValueKind::Boolean &&
                (bmf_ieq(q.name.ptr, "in") || bmf_ieq(q.name.ptr, "out")))
                continue;
        }
        if (zip_valuemap && static_cast<int>(i) == vm_idx)
            continue;

        if (zip_valuemap && static_cast<int>(i) == val_idx) {
            const BmfValue &codes = quals[vm_idx].value;
            const BmfValue &labels = quals[val_idx].value;
            OSDictionary *map = OSDictionary::withCapacity(codes.count > 0 ? codes.count : 1);
            if (!map)
                continue;
            char num_buf[16];
            for (uint32_t k = 0; k < codes.count; ++k) {
                const char *key = nullptr;
                if (codes.kind == BmfValueKind::Sint32Array) {
                    snprintf(num_buf, sizeof(num_buf), "%d", codes.i32_arr[k]);
                    key = num_buf;
                } else {
                    key = codes.str_arr[k].ptr ? codes.str_arr[k].ptr : "";
                }
                set_str(map, key, labels.str_arr[k].ptr ? labels.str_arr[k].ptr : "");
            }
            SET_OBJ_RELEASE(dict, "Values", map);
            continue;
        }

        set_bmf_value(dict, q.name.ptr, q.value);
    }
}

static bool has_visible_qualifiers(const BmfQualifier *quals, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        if (quals[i].name.ptr)
            return true;
    }
    return false;
}

static OSDictionary *make_property_dict(const BmfProperty &p,
                                        const char *name_field,
                                        const char *dir_field,
                                        bool emit_id,
                                        int32_t id,
                                        bool skip_param_meta) {
    OSDictionary *dict = OSDictionary::withCapacity(p.qualifier_count + 4);
    if (!dict)
        return nullptr;

    if (name_field)
        set_str(dict, "name", name_field);
    if (emit_id)
        set_i32(dict, "id", id);
    if (dir_field)
        set_str(dict, "direction", dir_field);

    char type_buf[160];
    format_compact_type(p, type_buf, sizeof(type_buf));
    set_str(dict, "type", type_buf);

    if (p.has_default)
        set_bmf_value(dict, "default", p.default_value);

    populate_flat_qualifiers(dict, p.qualifiers, p.qualifier_count,
                             /*skip_cimtype=*/true,
                             /*skip_array_max=*/(p.is_array && p.has_array_max),
                             skip_param_meta);
    return dict;
}

static OSDictionary *make_instance_dict(const BmfClass &c) {
    OSDictionary *dict = OSDictionary::withCapacity(c.property_count + 5);
    if (!dict)
        return nullptr;

    if (!c.name.empty())
        set_str(dict, "__CLASS", c.name.ptr);
    if (!c.ns.empty())
        set_str(dict, "__NAMESPACE", c.ns.ptr);
    if (!c.superclass.empty())
        set_str(dict, "__SUPERCLASS", c.superclass.ptr);
    if (c.has_class_flags)
        set_i32(dict, "__CLASSFLAGS", c.class_flags);

    if (has_visible_qualifiers(c.qualifiers, c.qualifier_count)) {
        OSDictionary *qdict = OSDictionary::withCapacity(c.qualifier_count);
        if (qdict) {
            populate_flat_qualifiers(qdict, c.qualifiers, c.qualifier_count,
                                     false, false, false);
            SET_OBJ_RELEASE(dict, "qualifiers", qdict);
        }
    }

    for (uint32_t i = 0; i < c.property_count; ++i) {
        const BmfProperty &p = c.properties[i];
        if (!p.name.ptr || !p.has_default)
            continue;
        set_bmf_value(dict, p.name.ptr, p.default_value);
    }

    return dict;
}

static OSDictionary *make_class_dict(const BmfClass &c) {
    OSDictionary *dict = OSDictionary::withCapacity(8);
    if (!dict)
        return nullptr;

    if (!c.name.empty())
        set_str(dict, "__CLASS", c.name.ptr);
    if (!c.ns.empty())
        set_str(dict, "__NAMESPACE", c.ns.ptr);
    if (!c.superclass.empty())
        set_str(dict, "__SUPERCLASS", c.superclass.ptr);
    if (c.has_class_flags)
        set_i32(dict, "__CLASSFLAGS", c.class_flags);
    if (!c.guid.empty())
        set_str(dict, "GUID", c.guid.ptr);

    if (has_visible_qualifiers(c.qualifiers, c.qualifier_count)) {
        OSDictionary *qdict = OSDictionary::withCapacity(c.qualifier_count);
        if (qdict) {
            populate_flat_qualifiers(qdict, c.qualifiers, c.qualifier_count,
                                     false, false, false);
            SET_OBJ_RELEASE(dict, "qualifiers", qdict);
        }
    }

    if (c.property_count > 0) {
        OSDictionary *pdict = OSDictionary::withCapacity(c.property_count);
        if (pdict) {
            for (uint32_t i = 0; i < c.property_count; ++i) {
                const BmfProperty &p = c.properties[i];
                if (!p.name.ptr)
                    continue;
                OSDictionary *entry = make_property_dict(p, nullptr, nullptr,
                                                         false, -1, false);
                SET_OBJ_RELEASE(pdict, p.name.ptr, entry);
            }
            SET_OBJ_RELEASE(dict, "properties", pdict);
        }
    }

    if (c.method_count > 0) {
        OSDictionary *mdict = OSDictionary::withCapacity(c.method_count);
        if (mdict) {
            for (uint32_t i = 0; i < c.method_count; ++i) {
                const BmfMethod &m = c.methods[i];
                if (!m.name.ptr)
                    continue;
                OSDictionary *me = OSDictionary::withCapacity(3);
                if (!me)
                    continue;
                if (has_visible_qualifiers(m.qualifiers, m.qualifier_count)) {
                    OSDictionary *mq = OSDictionary::withCapacity(m.qualifier_count);
                    if (mq) {
                        populate_flat_qualifiers(mq, m.qualifiers, m.qualifier_count,
                                                 false, false, false);
                        SET_OBJ_RELEASE(me, "qualifiers", mq);
                    }
                }
                if (m.has_return_value) {
                    OSDictionary *ret = make_property_dict(m.return_value, nullptr, nullptr,
                                                           false, -1, false);
                    SET_OBJ_RELEASE(me, "return", ret);
                }
                if (m.param_count > 0) {
                    OSArray *params = OSArray::withCapacity(m.param_count);
                    if (params) {
                        for (uint32_t k = 0; k < m.param_count; ++k) {
                            const BmfMethodParam &mp = m.params[k];
                            OSDictionary *pd = make_property_dict(
                                mp.prop,
                                mp.prop.name.ptr ? mp.prop.name.ptr : "",
                                compact_direction(mp.direction),
                                !m.params_merged_by_id,
                                mp.id,
                                m.params_merged_by_id);
                            APPEND_OBJ_RELEASE(params, pd);
                        }
                        SET_OBJ_RELEASE(me, "parameters", params);
                    }
                }
                SET_OBJ_RELEASE(mdict, m.name.ptr, me);
            }
            SET_OBJ_RELEASE(dict, "methods", mdict);
        }
    }

    return dict;
}

}  // namespace

BmfAllocator bmf_iokit_allocator() {
    return BmfAllocator { iokit_alloc, iokit_free, nullptr };
}

OSDictionary *bmf_to_osdictionary(const BmfDocument &doc) {
    OSDictionary *root = OSDictionary::withCapacity(doc.object_count + 3);
    if (!root)
        return nullptr;

    uint32_t inst_count = 0;
    for (uint32_t i = 0; i < doc.object_count; ++i) {
        if (doc.objects[i].is_instance)
            ++inst_count;
    }

    if (inst_count > 0) {
        OSArray *instances = OSArray::withCapacity(inst_count);
        if (instances) {
            for (uint32_t i = 0; i < doc.object_count; ++i) {
                if (!doc.objects[i].is_instance)
                    continue;
                OSDictionary *inst = make_instance_dict(doc.objects[i]);
                APPEND_OBJ_RELEASE(instances, inst);
            }
            SET_OBJ_RELEASE(root, "Instances", instances);
        }
    }

    char key_buf[256];
    for (uint32_t i = 0; i < doc.object_count; ++i) {
        const BmfClass &c = doc.objects[i];
        if (c.is_instance)
            continue;

        if (!c.name.empty())
            snprintf(key_buf, sizeof(key_buf), "%s", c.name.ptr);
        else
            snprintf(key_buf, sizeof(key_buf), "class %u", i);

        // Disambiguate rare duplicate non-instance class names instead of overwriting.
        if (root->getObject(key_buf) != nullptr) {
            char disambig[272];
            for (uint32_t n = 2; n < 1000; ++n) {
                snprintf(disambig, sizeof(disambig), "%s_%u", key_buf, n);
                if (root->getObject(disambig) == nullptr) {
                    snprintf(key_buf, sizeof(key_buf), "%s", disambig);
                    break;
                }
            }
        }

        OSDictionary *cdict = make_class_dict(c);
        SET_OBJ_RELEASE(root, key_buf, cdict);
    }

    if (doc.unmatched_flavors > 0)
        set_u32(root, "unmatched_flavors", doc.unmatched_flavors);

    return root;
}

#endif  // KERNEL
