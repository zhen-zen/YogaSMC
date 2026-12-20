//  SPDX-License-Identifier: GPL-2.0-only
//
//  common.h
//  YogaSMC
//
//  Created by Zhen on 8/23/20.
//  Copyright © 2020 Zhen. All rights reserved.
//

#ifndef common_h
#define common_h

#include <Availability.h>

#ifdef KERNEL
#ifndef __ACIDANTHERA_MAC_SDK
#error "This kext SDK is unsupported. Download from https://github.com/acidanthera/MacKernelSDK"
#endif
#endif  // KERNEL

#ifdef DEBUG
#define DebugLog(str, ...) do { IOLog("YSMC - Debug: %s::%s " str "\n", iname ? iname : "(null)", getName(), ## __VA_ARGS__); } while (0)
#else
#define DebugLog(str, ...) do { } while (0)
#endif
#define AlwaysLog(str, ...) do { IOLog("YSMC - Info: %s::%s " str "\n", iname ? iname : "(null)", getName(), ## __VA_ARGS__); } while (0)

#define BIT(nr) (1U << (nr))

#define ECReadCap    BIT(0)
#define ECWriteCap   BIT(1)

#define getPropertyBoolean(prompt)     \
    do { \
        value = OSDynamicCast(OSBoolean, dict->getObject(prompt));   \
        if (value == nullptr) { \
            AlwaysLog(valueInvalid, prompt);  \
            continue;   \
        } \
    } while (0)

#define getPropertyNumber(prompt)     \
    do { \
        value = OSDynamicCast(OSNumber, dict->getObject(prompt));   \
        if (value == nullptr) { \
            AlwaysLog(valueInvalid, prompt);  \
            continue;   \
        } \
    } while (0)

#define getPropertyString(prompt)     \
    do { \
        value = OSDynamicCast(OSString, dict->getObject(prompt));   \
        if (value == nullptr) { \
            AlwaysLog(valueInvalid, prompt);  \
            continue;   \
        } \
    } while (0)

// setProperty* macros – no pre-declared 'value' needed in the calling scope.
// All use OSObject *_v so the same base type is declared regardless of which
// macros are mixed in the same scope.
#define setPropertyBoolean(dict, name, boolean) \
    do { dict->setObject(name, boolean ? kOSBooleanTrue : kOSBooleanFalse); } while (0)

#define setPropertyNumber(dict, name, number, bits) \
    do { \
        OSObject *_v = OSNumber::withNumber(number, bits); \
        if (_v) { dict->setObject(name, _v); _v->release(); } \
    } while (0)

#define setPropertyString(dict, name, str) \
    do { \
        OSObject *_v = OSString::withCString(str); \
        if (_v) { dict->setObject(name, _v); _v->release(); } \
    } while (0)

#define setPropertyBytes(dict, name, data, len) \
    do { \
        OSObject *_v = OSData::withBytes(data, len); \
        if (_v) { dict->setObject(name, _v); _v->release(); } \
    } while (0)

#define setPropertyObject(dict, name, obj) \
    do { \
        OSObject *_v = (obj); \
        if (_v) { dict->setObject(name, _v); _v->release(); } \
    } while (0)

#endif /* common_h */
