//
//  PropertyHelper.swift
//  YogaSMC
//
//  Created by Zhen on 10/14/20.
//  Copyright © 2020 Zhen. All rights reserved.
//

import Foundation

// from https://github.com/LinusHenze/Fugu/blob/master/USB/IOKitUSB.swift
// IOIteratorNext, Swift Style
func IOIteratorNextOptional(_ iterator: io_iterator_t) -> io_service_t? {
    let service = IOIteratorNext(iterator)
    return service != 0 ? service : nil
}

func getBoolean(_ key: String, _ service: io_service_t) -> Bool {
    guard let rvalue = IORegistryEntryCreateCFProperty(service, key as CFString, kCFAllocatorDefault, 0),
          let val = rvalue.takeRetainedValue() as? Bool else {
        return false
    }
    return val
}

func getNumber(_ key: String, _ service: io_service_t) -> Int {
    guard let rvalue = IORegistryEntryCreateCFProperty(service, key as CFString, kCFAllocatorDefault, 0),
          let val = rvalue.takeRetainedValue() as? Int else {
        return -1
    }
    return val
}

func getString(_ key: String, _ service: io_service_t) -> String? {
    guard let rvalue = IORegistryEntryCreateCFProperty(service, key as CFString, kCFAllocatorDefault, 0),
          let val = rvalue.takeRetainedValue() as? NSString else {
        return nil
    }
    return val as String
}

func getDictionary(_ key: String, _ service: io_service_t) -> NSDictionary? {
    guard let rvalue = IORegistryEntryCreateCFProperty(service, key as CFString, kCFAllocatorDefault, 0) else {
        return nil
    }
    return rvalue.takeRetainedValue() as? NSDictionary
}

func getProperties(_ service: io_service_t) -> NSDictionary? {
    var CFProps: Unmanaged<CFMutableDictionary>?
    guard kIOReturnSuccess == IORegistryEntryCreateCFProperties(service, &CFProps, kCFAllocatorDefault, 0),
          CFProps != nil else {
        return nil
    }
    return CFProps?.takeRetainedValue() as NSDictionary?
}

func sendBoolean(_ key: String, _ value: Bool, _ service: io_service_t) -> Bool {
    return (kIOReturnSuccess == IORegistryEntrySetCFProperty(service, key as CFString, value as CFBoolean))
}

func sendNumber(_ key: String, _ value: Int, _ service: io_service_t) -> Bool {
    return (kIOReturnSuccess == IORegistryEntrySetCFProperty(service, key as CFString, value as CFNumber))
}

func sendString(_ key: String, _ value: String, _ service: io_service_t) -> Bool {
    return (kIOReturnSuccess == IORegistryEntrySetCFProperty(service, key as CFString, value as CFString))
}

private func dytcInteger(_ value: Any?) -> Int? {
    guard let number = value as? NSNumber, CFGetTypeID(number) == CFNumberGetTypeID(),
          !CFNumberIsFloatType(number as CFNumber) else { return nil }
    return number as? Int
}

struct DYTCState {
    let revision: String
    let function: String
    let hasMMC: Bool
    let hasPSC: Bool
    let lapMode: Bool
    let mmcLevel: Int?
    let pscLevel: Int?

    init?(_ dict: NSDictionary) {
        guard let status = dict["Function Status"] as? NSDictionary else { return nil }
        // A false status means supported but inactive.
        hasMMC = status["MMC"] is Bool
        hasPSC = status["PSC"] is Bool
        guard hasMMC || hasPSC else { return nil }

        if let major = dytcInteger(dict["Revision"]), let minor = dytcInteger(dict["SubRevision"]) {
            revision = "\(major).\(minor)"
        } else {
            revision = "Unknown"
        }
        function = dict["FuncMode"] as? String ?? "Unknown"
        let mode = dict["PerfMode"] as? String
        let reduced = mode == "Performance (Reduced as lapmode active)"
        lapMode = function == "Lap" || reduced || dict["lapmode"] as? Bool == true || status["CQL"] as? Bool == true

        switch mode {
        case "Quiet": mmcLevel = hasMMC ? 0 : nil
        case "Balance": mmcLevel = hasMMC ? 1 : nil
        case "Performance", "Performance (Reduced as lapmode active)": mmcLevel = hasMMC ? 2 : nil
        default: mmcLevel = nil
        }
        // Reset returns Standard/Balance for both profiles.
        if hasPSC, mode == "Balance" {
            pscLevel = 0
        } else if hasPSC, let level = dytcInteger(dict["PerfMode"]), (0...8).contains(level) {
            pscLevel = level
        } else {
            pscLevel = nil
        }
    }

    fileprivate func allows(_ psc: Bool) -> Bool {
        return !lapMode && (psc ? hasPSC : hasMMC) && (mmcLevel != nil || pscLevel != nil)
    }

    fileprivate func level(_ psc: Bool) -> Int? {
        return psc ? pscLevel : mmcLevel
    }
}

final class DYTCPolicy {
    private let service: io_service_t
    private let defaults: UserDefaults
    private let restoreKey = "DYTCRestoreProfile"
    private let modes = ["Quiet", "Balance", "Performance"]

    init(service: io_service_t, defaults: UserDefaults) {
        self.service = service
        self.defaults = defaults
    }

    func snapshot() -> DYTCState? {
        guard service != 0, let dict = getDictionary("DYTC", service) else { return nil }
        return DYTCState(dict)
    }

    // DYTC_CMD_GET refreshes just DYTC. Update also consumes pending VPC events.
    // The 1.x driver can leave the old dictionary in place if firmware rejects GET.
    private func current(_ psc: Bool) -> DYTCState? {
        let getMode = 2
        guard snapshot()?.allows(psc) == true, sendNumber("DYTCMode", getMode, service),
              let state = snapshot(), state.allows(psc) else { return nil }
        return state
    }

    private func valid(_ level: Int, psc: Bool) -> Bool {
        return psc ? (0...8).contains(level) : modes.indices.contains(level)
    }

    private var saved: (level: Int, psc: Bool)? {
        guard let profile = defaults.dictionary(forKey: restoreKey), profile.count == 1,
              let (name, value) = profile.first, name == "MMC" || name == "PSC",
              let level = dytcInteger(value), valid(level, psc: name == "PSC") else { return nil }
        return (level, name == "PSC")
    }

    var restoreEnabled: Bool { return saved != nil }

    private func save(_ level: Int, psc: Bool) {
        defaults.set([(psc ? "PSC" : "MMC"): level], forKey: restoreKey)
    }

    func setRestoreEnabled(_ enabled: Bool, psc: Bool) {
        if !enabled {
            defaults.removeObject(forKey: restoreKey)
        } else if let level = current(psc)?.level(psc) {
            save(level, psc: psc)
        }
    }

    func apply(level: Int, psc: Bool) -> Bool {
        guard valid(level, psc: psc), let state = current(psc) else { return false }
        if state.level(psc) != level {
            let sent = psc ? sendNumber("DYTCPSCMode", level == 0 ? 0xf : level, service)
                : sendString("DYTCMode", modes[level], service)
            // The driver publishes the result synchronously, even though IOKit
            // can return success for a rejected firmware command.
            guard sent, current(psc)?.level(psc) == level else { return false }
        }
        if let profile = saved, profile.level != level || profile.psc != psc {
            save(level, psc: psc)
        }
        return true
    }

    func restore() -> Bool {
        guard let profile = saved else { return false }
        return apply(level: profile.level, psc: profile.psc)
    }
}
