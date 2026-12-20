/*
 *  Released under "The GNU General Public License (GPL-2.0)"
 *
 *  This program is free software; you can redistribute it and/or modify it
 *  under the terms of the GNU General Public License as published by the
 *  Free Software Foundation; either version 2 of the License, or (at your
 *  option) any later version.
 *
 *  This program is distributed in the hope that it will be useful, but
 *  WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY
 *  or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License
 *  for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with this program; if not, write to the Free Software Foundation, Inc.,
 *  59 Temple Place, Suite 330, Boston, MA 02111-1307 USA
 *
 * Based on Dolnor's IOWMIFamily (https://github.com/Dolnor/IOWMIFamily/)
 * and the-darkvoid's revision (https://github.com/the-darkvoid/macOS-IOElectrify/)
 */

#include "bmfparser/bmf_codec.hpp"
#include "bmfparser/bmf_core.hpp"
#include "bmf_iokit.hpp"
#include "common.h"
#include "wdg_parser.hpp"

#include "WMI.h"

#define kWMIMethod      "_WDG"

#define ACPINotifyName  "_WED" // Arg0 = notification code
#define ACPIBufferName  "WQ%s" // MOF
#define ACPIDataSetName "WS%s" // Arg0 = index, Arg1 = buffer
#define ACPIMethodName  "WM%s" // ACPI_WMI_METHOD, Arg0 = index, Arg1 = ID, Arg2 = input
#define ACPIEventName   "WE%02X" // ACPI_WMI_EXPENSIVE, Arg0 = 0 to disable and 1 to enable
#define ACPICollectName "WC%s" // Arg0 = 0 to disable and 1 to enable

bool WMI::initialize()
{
    if (!mDevice)
        return false;

    iname = mDevice->getName();
    mData = OSDictionary::withCapacity(1);
    mEvent = OSDictionary::withCapacity(1);

    if (!extractData()) {
        AlwaysLog("WMI method %s not found", kWMIMethod);
        return false;
    }

    return true;
}

WMI::~WMI()
{
    OSSafeReleaseNULL(mData);
    OSSafeReleaseNULL(mEvent);
}

// Parse the _WDG buffer and register each WMI_DATA entry into mData / mEvent.
bool WMI::extractData()
{
    OSObject *wdg;
    if (mDevice->evaluateObject(kWMIMethod, &wdg) != kIOReturnSuccess) {
        AlwaysLog("Failed to evaluate ACPI object %s", kWMIMethod);
        return false;
    }

    OSData *data = OSDynamicCast(OSData, wdg);
    if (!data) {
        AlwaysLog("%s did not return a data blob", kWMIMethod);
        wdg->release();
        return false;
    }

    const auto *entries = static_cast<const WMI_DATA *>(data->getBytesNoCopy());
    int count = static_cast<int>(data->getLength() / WMI_DATA_SIZE);
    for (int i = 0; i < count; i++) {
        const WMI_DATA *block = &entries[i];
        OSDictionary *dict = wdg_entry_to_dict(block);
        if (block->flags & ACPI_WMI_EVENT) {
            char notify_id_string[3];
            snprintf(notify_id_string, 3, "%2x", block->notify_id);
            mEvent->setObject(notify_id_string, dict);
        }
        OSString *guidStr = OSDynamicCast(OSString, dict->getObject(kWMIGuid));
        if (guidStr) {
            mData->setObject(guidStr, dict);
        }
        dict->release();
    }

    data->release();
    return true;
}

OSDictionary* WMI::getMethod(const char * guid, UInt8 flg, bool mute)
{
    if (mData && mData->getCount() > 0)
    {
        OSDictionary *entry = OSDynamicCast(OSDictionary, mData->getObject(guid));
        if (!entry)
            return nullptr;

        if (!mute)
            DebugLog("GUID %s matched, verifying flag %d", guid, flg);

        OSNumber *flags = OSDynamicCast(OSNumber, entry->getObject(kWMIFlags));
        if (!flg | (flags->unsigned32BitValue() & flg))
            return entry;
    }
    
    return nullptr;
}

bool WMI::hasMethod(const char * guid, UInt8 flg)
{
    OSDictionary *method = getMethod(guid, flg);

    if (!method)
        return false;

    if (flg == ACPI_WMI_EVENT) {
        DebugLog("Found event with guid %s", guid);
        return true;
    }

    OSString *methodId = OSDynamicCast(OSString, method->getObject(kWMIObjectId));

    if (methodId) {
        DebugLog("Found method %s with guid %s", methodId->getCStringNoCopy(), guid);
        return true;
    }

    return false;
}

bool WMI::executeMethod(const char * guid, OSObject ** result, OSObject * params[], IOItemCount paramCount, bool mute)
{
    char methodName[5];

    OSDictionary *method = getMethod(guid, 0, mute);
    if (!method) return false;

    OSNumber *flags = OSDynamicCast(OSNumber, method->getObject(kWMIFlags));
    if (flags == nullptr) return false;

    OSString *objectId = OSDynamicCast(OSString, method->getObject(kWMIObjectId));
    OSNumber *notifyId = OSDynamicCast(OSNumber, method->getObject(kWMINotifyId));

    if (flags->unsigned8BitValue() & ACPI_WMI_METHOD) {
        if (!objectId)
            return false;
        snprintf(methodName, 5, ACPIMethodName, objectId->getCStringNoCopy());
    } else if (flags->unsigned8BitValue() & ACPI_WMI_STRING) {
        if (!objectId)
            return false;
        snprintf(methodName, 5, ACPIBufferName, objectId->getCStringNoCopy());
    } else if (flags->unsigned8BitValue() & ACPI_WMI_EVENT) {
        if (notifyId == nullptr)
            return false;
        snprintf(methodName, 5, ACPIEventName, notifyId->unsigned8BitValue());
        if (mDevice->validateObject(methodName) == kIOReturnNotFound)
            return true;
    } else {
        if (!mute)
            DebugLog("Type 0x%x not implemented, trying buffer type", flags->unsigned8BitValue());
        snprintf(methodName, 5, ACPIBufferName, objectId->getCStringNoCopy());
        if (mDevice->validateObject(methodName) == kIOReturnNotFound)
            return false;
    }

    if (!mute)
        DebugLog("Calling method %s", methodName);
    if (mDevice->evaluateObject(methodName, result, params, paramCount) != kIOReturnSuccess)
        return false;

    return true;
}

bool WMI::executeInteger(const char * guid, UInt32 * result, OSObject * params[], IOItemCount paramCount, bool mute)
{
    bool ret = false;
    OSObject *obj = nullptr;
    if (executeMethod(guid, &obj, params, paramCount, mute)) {
        OSNumber *num = OSDynamicCast(OSNumber, obj);
        if (num != nullptr) {
            ret = true;
            *result = num->unsigned32BitValue();
        }
    }
    if (obj) obj->release();
    return ret;
}

bool WMI::enableEvent(const char * guid, bool enable)
{
    OSObject *params[] = {
        OSNumber::withNumber(enable, 8),
    };

    bool ret = executeMethod(guid, nullptr, params, 1);
    params[0]->release();

    return ret;
}

bool WMI::getEventData(UInt32 event, OSObject **result)
{
    OSObject *params[] = {
        OSNumber::withNumber(event, 32),
    };

    IOReturn ret = mDevice->evaluateObject(ACPINotifyName, result, params, 1);
    params[0]->release();

    return (ret == kIOReturnSuccess);
}

UInt8 WMI::getInstanceCount(const char *guid)
{
    OSDictionary *method = getMethod(guid, 0);

    if (!method)
        return 0;

    OSNumber *instanceCount = OSDynamicCast(OSNumber, method->getObject(kWMIInstanceCount));
    if (instanceCount == nullptr)
        return 0;

    return instanceCount->unsigned8BitValue();
}

void WMI::start()
{
    parseBMF();
    mDevice->setProperty("WDG", mData);
}

bool WMI::parseBMF()
{
    OSObject *bmf = nullptr;
    if (!executeMethod(BMF_DATA_WMI_BUFFER, &bmf)) {
        AlwaysLog("Failed to evaluate BMF data");
        return false;
    }

    OSData *data = OSDynamicCast(OSData, bmf);
    if (!data) {
        AlwaysLog("BMF not a data blob");
        OSSafeReleaseNULL(bmf);
        return false;
    }

    const auto *raw = static_cast<const uint8_t *>(data->getBytesNoCopy());
    const size_t rawLen = data->getLength();

#ifdef DEBUG
    mDevice->setProperty("BMF size", data->getLength(), sizeof(unsigned int) * 8);
#endif

    BmfHeaderInfo info {};
    BmfStatus st = bmf_probe(raw, rawLen, &info);
    if (st != BmfStatus::Ok) {
        AlwaysLog("BMF probe failed: %s", bmf_status_str(st));
        mDevice->removeProperty("MOF");
        mDevice->setProperty("BMF data", data);
        OSSafeReleaseNULL(data);
        return false;
    }

    uint8_t *decompressed = static_cast<uint8_t *>(IOMalloc(info.decompressed_size));
    if (!decompressed) {
        AlwaysLog("BMF out of memory (%u bytes)", info.decompressed_size);
        mDevice->removeProperty("MOF");
        mDevice->setProperty("BMF data", data);
        OSSafeReleaseNULL(data);
        return false;
    }

    size_t decLen = 0;
    st = bmf_decompress_into(raw, rawLen, decompressed, info.decompressed_size, &decLen);
    if (st != BmfStatus::Ok) {
        AlwaysLog("BMF decompress failed: %s", bmf_status_str(st));
        IOFree(decompressed, info.decompressed_size);
        mDevice->removeProperty("MOF");
        mDevice->setProperty("BMF data", data);
        OSSafeReleaseNULL(data);
        return false;
    }

#ifdef DEBUG
    mDevice->setProperty("MOF size", static_cast<uint32_t>(decLen), 32);
#endif

    BmfArena arena {};
    // 4 KiB total chunk size stays inside kalloc.4096 on all macOS versions (10.9+).
    bmf_arena_init(&arena, bmf_iokit_allocator(), 2u * 1024u * 1024u, 4096u);

    BmfDocument doc {};
    BmfParseResult res = bmf_parse(decompressed, decLen, &arena, &doc);
    if (res.status != BmfStatus::Ok) {
        AlwaysLog("BMF parse failed at offset %u: %s (%s)",
                  res.error_offset, bmf_status_str(res.status),
                  res.error_msg ? res.error_msg : "");
        bmf_arena_destroy(&arena);
        IOFree(decompressed, info.decompressed_size);
        mDevice->removeProperty("MOF");
        mDevice->setProperty("BMF data", data);
        OSSafeReleaseNULL(data);
        return false;
    }

    OSDictionary *root = bmf_to_osdictionary(doc);
    bmf_arena_destroy(&arena);
    IOFree(decompressed, info.decompressed_size);

    if (!root) {
        AlwaysLog("BMF IOKit conversion failed");
        mDevice->removeProperty("MOF");
        mDevice->setProperty("BMF data", data);
        OSSafeReleaseNULL(data);
        return false;
    }

    if (mData) {
        if (OSDynamicCast(OSDictionary, mData->getObject(BMF_DATA_WMI_BUFFER)))
            setPropertyString(root, "MOF", "Base");
        else
            DebugLog("MOF GUID not found %s", BMF_DATA_WMI_BUFFER);
        setPropertyString(root, "WDG", BMF_DATA_WMI_BUFFER);

        OSCollectionIterator *iter = OSCollectionIterator::withCollection(root);
        if (iter) {
            while (OSObject *keyObj = iter->getNextObject()) {
                OSString *key = OSDynamicCast(OSString, keyObj);
                OSDictionary *classDict = key ? OSDynamicCast(OSDictionary, root->getObject(key)) : nullptr;
                if (!classDict)
                    continue;
                OSString *guid = OSDynamicCast(OSString, classDict->getObject("GUID"));
                if (!guid)
                    continue;
                const char *guidStr = guid->getCStringNoCopy();
                OSDictionary *entry = OSDynamicCast(OSDictionary, mData->getObject(guidStr));
                if (entry)
                    entry->setObject("MOF", classDict);
                else
                    DebugLog("GUID %s not found in _WDG", guidStr);
                setPropertyString(classDict, "WDG", guidStr);
            }
            iter->release();
        }
    }

    mDevice->removeProperty("MOF");
    mDevice->setProperty("MOF", root);
    OSSafeReleaseNULL(root);
    OSSafeReleaseNULL(data);
    return true;
}

IOReturn WMI::evaluateMethod(const char *guid, UInt8 instance, UInt32 methodId, OSObject ** result, OSObject * input, bool mute) {
    IOReturn ret;

    OSDictionary *method = getMethod(guid, ACPI_WMI_METHOD, mute);
    if (!method) return kIOReturnNotFound;

    OSString *objectId = OSDynamicCast(OSString, method->getObject(kWMIObjectId));
    if (!objectId) return kIOReturnNotFound;

    OSNumber *instanceCount = OSDynamicCast(OSNumber, method->getObject(kWMIInstanceCount));
    if (instanceCount->unsigned8BitValue() <= instance)
        return kIOReturnBadArgument;

    char methodName[5];
    snprintf(methodName, 5, ACPIMethodName, objectId->getCStringNoCopy());

    OSObject* params[3] = {
        OSNumber::withNumber(instance, 8),
        OSNumber::withNumber(methodId, 32),
        input
    };

    ret = mDevice->evaluateObject(methodName, result, params, input ? 3 : 2);
    params[0]->release();
    params[1]->release();

    return ret;
}

IOReturn WMI::evaluateInteger(const char * guid, UInt8 instance, UInt32 methodId, UInt32 * result, OSObject * input, bool mute) {
    IOReturn ret;
    OSObject *obj = nullptr;

    ret = evaluateMethod(guid, instance, methodId, &obj, input, mute);
    if (ret == kIOReturnSuccess) {
        OSNumber *num = OSDynamicCast(OSNumber, obj);
        if (num != nullptr)
            *result = num->unsigned32BitValue();
        else
            ret = kIOReturnBadArgument;
    }

    if (obj) obj->release();
    return ret;
}

IOReturn WMI::queryBlock(const char *guid, UInt8 instance, OSObject ** result, bool mute) {
    IOReturn ret;

    OSDictionary *method = getMethod(guid, 0, mute);
    if (!method) return kIOReturnNotFound;

    OSString *objectId = OSDynamicCast(OSString, method->getObject(kWMIObjectId));
    if (!objectId) return kIOReturnNotFound;

    OSNumber *instanceCount = OSDynamicCast(OSNumber, method->getObject(kWMIInstanceCount));
    if (instanceCount->unsigned8BitValue() <= instance)
        return kIOReturnBadArgument;

    OSNumber *flags = OSDynamicCast(OSNumber, method->getObject(kWMIFlags));
    if (flags->unsigned8BitValue() & (ACPI_WMI_EVENT | ACPI_WMI_METHOD))
        return kIOReturnError;

    char methodName[5];
    snprintf(methodName, 5, ACPIBufferName, objectId->getCStringNoCopy());

    OSObject* params[1] = {
        OSNumber::withNumber(instance, 8),
    };

    ret = mDevice->evaluateObject(methodName, result, params, 1);
    params[0]->release();

    return ret;
}
