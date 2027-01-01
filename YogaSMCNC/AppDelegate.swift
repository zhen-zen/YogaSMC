//
//  AppDelegate.swift
//  YogaSMCNC
//
//  Created by Zhen on 10/11/20.
//  Copyright © 2020 Zhen. All rights reserved.
//

import AppKit
import ApplicationServices
import Carbon
import NotificationCenter
import os.log
import ServiceManagement
import IOKit

@NSApplicationMain
class AppDelegate: NSObject, NSApplicationDelegate, NSMenuDelegate {
    let defaults = UserDefaults(suiteName: "org.zhen.YogaSMC")!
    var conf = SharedConfig()
    var IOClass = "YogaSMC"
    private var thermalMenu: DYTCMenu?
    var statusItem: NSStatusItem?
    @IBOutlet weak var appMenu: NSMenu!
    var hide = false

    // MARK: - CapsLock

    var hideCapslock = false
    var capslockTimer: Timer?
    var capslockState = false

    @objc func showCapslock(sender: Timer) {
        let current = GetCurrentKeyModifiers() & UInt32(alphaLock) != 0
        if current != capslockState {
            showOSDRes("Caps Lock", current ? "On" : "Off", current ? .kCapslockOn : .kCapslockOff)
            capslockState = current
        }
    }

    // MARK: - Think

    var fanHelper: ThinkFanHelper?
    var fanHelper2: ThinkFanHelper?
    var fanTimer: Timer?

    @objc func thinkWakeup() {
        micMuteLEDHelper(conf.service)
        muteLEDHelper(conf.service)

        if fanHelper2 != nil {
            fanHelper2?.setFanLevel()
        }
        if fanHelper != nil {
            fanHelper?.setFanLevel()
        }
    }

    @objc private func restoreThermalProfile() {
        if let menu = thermalMenu {
            menu.restore()
        } else {
            _ = DYTCPolicy(service: conf.service, defaults: defaults).restore()
        }
    }

    @objc func thinkMuteLEDFixup() {
        muteLEDHelper(conf.service, false)
    }

    // MARK: - Menu

    @IBAction func openAboutPanel(_ sender: NSMenuItem) {
        NSApp.activate(ignoringOtherApps: true)
        NSApp.orderFrontStandardAboutPanel(sender)
    }

    @objc func toggleStartAtLogin(_ sender: NSMenuItem) {
        let identifier = "\(Bundle.main.bundleIdentifier!)Helper" as CFString
        if SMLoginItemSetEnabled(identifier, sender.state == .off) {
            sender.state = (sender.state == .on) ? .off : .on
            defaults.setValue((sender.state == .on), forKey: "StartAtLogin")
        } else {
            if #available(macOS 10.12, *) {
                os_log("Toggle start at login failed", type: .error)
            }
        }
    }

    @objc func openPrefpane() {
        prefpaneHelper()
    }

    @objc func midnightTimer(sender: Timer) {
        setHolidayIcon(statusItem!)
        let calendar = Calendar.current
        let midnight = calendar.startOfDay(for: Date())
        sender.fireDate = calendar.date(byAdding: .day, value: 1, to: midnight)!
        if #available(macOS 10.12, *) {
            os_log("Timer sheduled at %s", type: .info, sender.fireDate.description(with: Locale.current))
        }
    }

    @objc func iconWakeup() {
        setHolidayIcon(statusItem!)
    }

    @objc func update () {
        DispatchQueue.main.async {
            if self.fanHelper2 != nil {
                self.fanHelper2!.update()
            }
            if self.fanHelper != nil {
                self.fanHelper!.update()
            }
        }
    }

    func menuWillOpen(_ menu: NSMenu) {
        thermalMenu?.refresh()
        update()
        DispatchQueue.global(qos: .default).async {
            self.fanTimer = Timer.scheduledTimer(
                timeInterval: 1,
                target: self,
                selector: #selector(self.update),
                userInfo: nil,
                repeats: true
            )

            if self.fanTimer == nil {
                return
            }
            self.fanTimer?.tolerance = 0.2
            let currentRunLoop = RunLoop.current
            currentRunLoop.add(self.fanTimer!, forMode: .common)
            currentRunLoop.run()
        }
    }

    func menuDidClose(_ menu: NSMenu) {
        self.fanTimer?.invalidate()
    }

    // MARK: - Application

    func applicationDidFinishLaunching(_ aNotification: Notification) {
        var iter: io_iterator_t = 0

        IOServiceGetMatchingServices(kIOMasterPortDefault, IOServiceMatching("YogaVPC"), &iter)

        while let service = IOIteratorNextOptional(iter) {
            guard let IOClass = getString("IOClass", service) else {
                if #available(macOS 10.12, *) {
                    os_log("Invalid YogaVPC instance", type: .info)
                }
                continue
            }

            if #available(macOS 10.12, *) {
                os_log("Found %s", type: .info, IOClass)
            }

            var connect: io_connect_t = 0

            guard kIOReturnSuccess == IOServiceOpen(service, mach_task_self_, 0, &connect) else { continue }

            conf.service = service
            self.IOClass = IOClass

            guard kIOReturnSuccess == IOConnectCallScalarMethod(connect, UInt32(kYSMCUCOpen), nil, 0, nil, nil) else {
                IOServiceClose(connect)
                continue
            }

            conf.connect = connect
            break
        }

        guard conf.service != 0 else {
            if #available(macOS 10.12, *) {
                os_log("Failed to connect to YogaSMC", type: .fault)
            }
            showOSD("ConnectFail", duration: 2000)
            NSApp.terminate(nil)
            return
        }

        guard let props = getProperties(conf.service) else {
            if #available(macOS 10.12, *) {
                os_log("YogaSMC unavailable", type: .error)
            }
            showOSD("YogaSMC Unavailable", duration: 2000)
            NSApp.terminate(nil)
            return
        }

        guard conf.connect != 0 else {
            if #available(macOS 10.12, *) {
                os_log("Another instance has connected to %s", type: .fault, IOClass)
            }
            showOSD("AlreadyConnected", duration: 2000)
            NSApp.terminate(nil)
            return
        }

        if #available(macOS 10.12, *) {
            os_log("Connected to %s", type: .info, IOClass)
        }

        loadConfig()

        initMenu(props["VersionInfo"] as? String ?? NSLocalizedString("Unknown Version", comment: ""))
        initNotification(props["EC Capability"] as? String)
        if IOClass == "ThinkVPC" || IOClass == "IdeaVPC" {
            restoreThermalProfile()
            NSWorkspace.shared.notificationCenter.addObserver(
                self, selector: #selector(restoreThermalProfile),
                name: NSWorkspace.didWakeNotification, object: nil
            )
        }

        capslockState = GetCurrentKeyModifiers() & UInt32(alphaLock) != 0
        if capslockState {
            conf.modifier.insert(.capsLock)
        }
        NSEvent.addGlobalMonitorForEvents(matching: .flagsChanged, handler: flagsCallBack)
    }

    func applicationWillTerminate(_ aNotification: Notification) {
        saveConfig()
        NSWorkspace.shared.notificationCenter.removeObserver(self)
        IOServiceClose(conf.connect)
    }

    // MARK: - Configuration

    func initMenu(_ version: String) {
        if hide {
            if #available(macOS 10.12, *) {
                os_log("Icon hidden", type: .info)
            }
            return
        }

        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        statusItem?.menu = appMenu
        if let title = defaults.string(forKey: "Title") {
            statusItem?.title = title
            statusItem?.toolTip = defaults.string(forKey: "ToolTip")
        } else {
            _ = Timer.scheduledTimer(
                timeInterval: 0,
                target: self,
                selector: #selector(midnightTimer(sender:)),
                userInfo: nil,
                repeats: true
            )
            NSWorkspace.shared.notificationCenter.addObserver(
                self,
                selector: #selector(iconWakeup),
                name: NSWorkspace.didWakeNotification,
                object: nil
            )
        }

        appMenu.delegate = self

        let classPrompt = NSLocalizedString("ClassVar", comment: "Class: ") + IOClass
        appMenu.insertItem(NSMenuItem.separator(), at: 1)
        appMenu.insertItem(withTitle: classPrompt, action: nil, keyEquivalent: "", at: 2)
        appMenu.insertItem(withTitle: version, action: nil, keyEquivalent: "", at: 3)

        let loginPrompt = NSLocalizedString("Start at Login", comment: "")
        let login = NSMenuItem(title: loginPrompt, action: #selector(toggleStartAtLogin), keyEquivalent: "s")
        login.state = defaults.bool(forKey: "StartAtLogin") ? .on : .off
        appMenu.insertItem(NSMenuItem.separator(), at: 4)
        appMenu.insertItem(login, at: 5)

        let prefPrompt = NSLocalizedString("Preferences", comment: "")
        let pref = NSMenuItem(title: prefPrompt, action: #selector(openPrefpane), keyEquivalent: "p")
        appMenu.insertItem(NSMenuItem.separator(), at: 6)
        appMenu.insertItem(pref, at: 7)

        if IOClass == "ThinkVPC" || IOClass == "IdeaVPC" {
            thermalMenu = DYTCMenu(menu: appMenu, service: conf.service, defaults: defaults)
        }
    }

    func initNotification(_ ECCap: String?) {
        var isOpen = false
        switch IOClass {
        case "IdeaVPC":
            conf.events = ideaEvents
            isOpen = registerNotification(&conf)
        case "ThinkVPC":
            conf.events = thinkEvents
            isOpen = registerNotification(&conf)
            thinkWakeup()
            if !hide, !defaults.bool(forKey: "DisableFan") {
                if ECCap == "RW" {
                    if !getBoolean("Dual fan", conf.service), defaults.bool(forKey: "SecondThinkFan") {
                        fanHelper2 = ThinkFanHelper(appMenu, conf.connect, false, false)
                        if defaults.bool(forKey: "SaveFanLevel"),
                           let level = defaults.object(forKey: "Fan2Level") as? UInt8 {
                            fanHelper2?.setFanLevel(level)
                        }
                        fanHelper2?.update(true)
                    }
                    fanHelper = ThinkFanHelper(appMenu, conf.connect, true, fanHelper2 == nil)
                    if defaults.bool(forKey: "SaveFanLevel"),
                       let level = defaults.object(forKey: "FanLevel") as? UInt8 {
                        fanHelper?.setFanLevel(level)
                    }
                    fanHelper?.update(true)
                } else {
                    showOSD("ECAccessUnavailable")
                }
            }

            NSWorkspace.shared.notificationCenter.addObserver(
                self,
                selector: #selector(thinkWakeup),
                name: NSWorkspace.didWakeNotification,
                object: nil
            )

            if defaults.bool(forKey: "ThinkMuteLEDFixup") {
                NotificationCenter.default.addObserver(
                    self,
                    selector: #selector(thinkMuteLEDFixup),
                    name: VolumeObserver.volumeChanged,
                    object: nil
                )

                DistributedNotificationCenter.default.addObserver(
                    self,
                    selector: #selector(thinkMuteLEDFixup),
                    name: NSNotification.Name(rawValue: "com.apple.sound.settingsChangedNotification"),
                    object: nil
                )
            }
        case "YogaHIDD":
            conf.events = HIDDEvents
            _ = registerNotification(&conf)
            if #available(macOS 10.12, *) {
                os_log("Skip loadEvents", type: .info)
            }
        default:
            if #available(macOS 10.12, *) {
                os_log("Unknown class", type: .error)
            }
            showOSD("Unknown Class", duration: 2000)
        }
        if isOpen { loadEvents(&conf) }
    }

    func flagsCallBack(event: NSEvent) {
//        print(event.keyCode)
//        switch event.keyCode {
//        case 0x36:
//            os_log("left_option", type: .debug)
//        case 0x37:
//            os_log("right_option", type: .debug)
//        case 0x39:
//            os_log("caps_lock", type: .debug)
//        case 0x3b:
//            os_log("left_control", type: .debug)
//        case 0x3d:
//            os_log("left_command", type: .debug)
//        case 0x3e:
//            os_log("right_control", type: .debug)
//        default:
//            os_log("Unknown %x", type: .debug, event.keyCode)
//        }
        // 1 << 16
        if !hideCapslock {
            if event.modifierFlags.contains(.capsLock) != conf.modifier.contains(.capsLock) {
                capslockTimer = Timer.scheduledTimer(
                    timeInterval: 0.05,
                    target: self,
                    selector: #selector(showCapslock(sender:)),
                    userInfo: nil,
                    repeats: false
                )
            }
        }
        conf.modifier = event.modifierFlags.intersection(.deviceIndependentFlagsMask)
        // 1 << 17
//        if conf.modifier.contains(.shift) {
//            os_log("Shift", type: .debug)
//            flags.remove(.shift)
//        }
        // 1 << 18
//        if conf.modifier.contains(.control) {
//            os_log("Control", type: .debug)
//            flags.remove(.control)
//        }
        // 1 << 19
//        if conf.modifier.contains(.option) {
//            os_log("Option", type: .debug)
//            flags.remove(.option)
//        }
        // 1 << 20
//        if conf.modifier.contains(.command) {
//            os_log("Command", type: .debug)
//            flags.remove(.command)
//        }
//        if !flags.isEmpty {
//            print(flags)
//        }
    }

    func loadConfig() {
        if defaults.object(forKey: "StartAtLogin") == nil {
            if #available(macOS 10.12, *) {
                os_log("First launch", type: .info)
            }
            defaults.setValue(false, forKey: "StartAtLogin")
        }

        hide = defaults.bool(forKey: "HideIcon")
        hideCapslock = defaults.bool(forKey: "HideCapsLock")

        if !Bundle.main.bundlePath.hasPrefix("/Applications") {
            showOSD("MoveApp")
        }

        // Load driver settings
        if defaults.object(forKey: "AutoBacklight") != nil {
            _ = sendNumber("AutoBacklight", defaults.integer(forKey: "AutoBacklight"), conf.service)
        }
        if defaults.object(forKey: "BacklightTimeout") != nil {
            _ = sendNumber("BacklightTimeout", defaults.integer(forKey: "BacklightTimeout"), conf.service)
        }
    }

    func saveConfig() {
        if !conf.events.isEmpty,
           Bundle.main.bundlePath.hasPrefix("/Applications"),
           IOClass != "YogaHIDD" {
            saveEvents(&conf)
        }

        if defaults.bool(forKey: "SaveFanLevel") {
            if fanHelper2 != nil {
                defaults.setValue(fanHelper2?.savedLevel, forKey: "Fan2Level")
            }
            if fanHelper != nil {
                defaults.setValue(fanHelper?.savedLevel, forKey: "FanLevel")
            }
        }

        // Save driver settings
        defaults.setValue(getNumber("AutoBacklight", conf.service), forKey: "AutoBacklight")
        defaults.setValue(getNumber("BacklightTimeout", conf.service), forKey: "BacklightTimeout")
    }
}

// MARK: - DYTC

private final class DYTCMenu: NSObject, NSMenuItemValidation {
    private let policy: DYTCPolicy
    private let defaults: UserDefaults
    private let separator = NSMenuItem.separator()
    private let revision = NSMenuItem()
    private let function = NSMenuItem()
    private let psc = NSMenuItem()
    private let profile = NSMenuItem()
    private let control = NSMenuItem()
    private let remember = NSMenuItem()
    private let slider = NSSlider(frame: NSRect(x: 22, y: 20, width: 236, height: 28))
    private let mmcLabels = [NSLocalizedString("Quiet", comment: ""),
                             NSLocalizedString("Balance", comment: ""),
                             NSLocalizedString("Performance", comment: "")]
    private let labels = (0...8).map { _ -> NSTextField in
        let label = NSTextField(frame: .zero)
        label.isEditable = false
        label.isSelectable = false
        label.isBordered = false
        label.drawsBackground = false
        label.font = NSFont.menuFont(ofSize: NSFont.smallSystemFontSize)
        return label
    }

    private lazy var items = [separator, revision, function, psc, profile, control, remember]

    init(menu: NSMenu, service: io_service_t, defaults: UserDefaults) {
        self.defaults = defaults
        policy = DYTCPolicy(service: service, defaults: defaults)
        super.init()

        psc.title = NSLocalizedString("Use PSC", comment: "")
        psc.target = self
        psc.action = #selector(togglePSC)
        remember.title = NSLocalizedString("Restore profile at launch and wake", comment: "")
        remember.target = self
        remember.action = #selector(toggleRestore)

        slider.minValue = 0
        slider.allowsTickMarkValuesOnly = true
        slider.isContinuous = false
        slider.target = self
        slider.action = #selector(changeProfile)
        let view = NSView(frame: NSRect(x: 0, y: 0, width: 280, height: 50))
        view.addSubview(slider)
        for label in labels {
            view.addSubview(label)
        }
        control.view = view

        for (offset, item) in items.enumerated() {
            menu.insertItem(item, at: 4 + offset)
        }
        refresh()
    }

    func refresh() {
        guard let state = policy.snapshot() else {
            for item in items { item.isHidden = true }
            return
        }
        for item in items { item.isHidden = false }
        revision.title = String(format: NSLocalizedString("DYTC revision: %@", comment: ""), state.revision)
        function.title = String(format: NSLocalizedString("DYTC function: %@", comment: ""), state.function)
        let usePSC = state.hasPSC && (!state.hasMMC || defaults.bool(forKey: "DYTCPSC"))
        psc.isHidden = !(state.hasMMC && state.hasPSC)
        psc.state = usePSC ? .on : .off
        remember.state = policy.restoreEnabled ? .on : .off

        let level = usePSC ? state.pscLevel : state.mmcLevel
        let name: String
        if let level = level {
            name = usePSC ? (level == 0 ? NSLocalizedString("0 (Default)", comment: "") : String(level))
                          : mmcLabels[level]
        } else {
            name = NSLocalizedString("Unavailable", comment: "")
        }
        let format = usePSC ? NSLocalizedString("PSC level: %@", comment: "")
                            : NSLocalizedString("MMC profile: %@", comment: "")
        profile.title = String(format: format, name)
        if state.lapMode {
            profile.title += NSLocalizedString(" (Lap mode)", comment: "")
        }

        slider.isEnabled = !state.lapMode && (state.mmcLevel != nil || state.pscLevel != nil)
        remember.isEnabled = policy.restoreEnabled || (slider.isEnabled && level != nil)
        slider.maxValue = usePSC ? 8 : 2
        slider.numberOfTickMarks = usePSC ? 9 : 3
        slider.integerValue = level ?? (usePSC ? 0 : 1)
        for (index, label) in labels.enumerated() {
            label.isHidden = !usePSC && index % 4 != 0
            if label.isHidden { continue }
            label.stringValue = usePSC ? String(index) : mmcLabels[index / 4]
            label.sizeToFit()
            let center = slider.frame.minX + 8 + CGFloat(index) * (slider.frame.width - 16) / 8
            let x = max(8, min(center - label.frame.width / 2, 272 - label.frame.width))
            label.setFrameOrigin(NSPoint(x: x.rounded(), y: 3))
        }
    }

    func validateMenuItem(_ item: NSMenuItem) -> Bool {
        return item !== remember || remember.isEnabled
    }

    func restore() {
        _ = policy.restore()
        refresh()
    }

    @objc private func togglePSC(_ sender: NSMenuItem) {
        defaults.set(sender.state == .off, forKey: "DYTCPSC")
        refresh()
    }

    @objc private func toggleRestore(_ sender: NSMenuItem) {
        policy.setRestoreEnabled(sender.state == .off, psc: psc.state == .on)
        refresh()
    }

    @objc private func changeProfile(_ sender: NSSlider) {
        _ = policy.apply(level: sender.integerValue, psc: psc.state == .on)
        refresh()
    }
}
