// SPDX-License-Identifier: BSD-2-Clause-Patent
import Cocoa
import IOKit.hid

/// Only hardware can change the source. Quartz events posted by the handles
/// and the touchscreen driver's virtual mice must never claim the pointer.
final class InputSourceMonitor {
    typealias Source = OPDPointerSource

    private(set) var source: Source = .unknown
    var onChange: (() -> Void)?
    var isRunning: Bool { manager != nil }
    private var manager: IOHIDManager?
    private var pointers = Set<IOHIDDevice>()
    private var trackpads = Set<IOHIDDevice>()
    private var lastTrackpadInput: TimeInterval = 0
    private var motionOrigin: NSPoint?
    private var lastMotion: TimeInterval = 0
    private var motionSample: DispatchWorkItem?

    func start() {
        guard manager == nil else { return }
        let hid = IOHIDManagerCreate(kCFAllocatorDefault, 0)
        let matches = [
            [kIOHIDDeviceUsagePageKey: kHIDPage_GenericDesktop, kIOHIDDeviceUsageKey: kHIDUsage_GD_Mouse],
            // Match standalone pointers without opening each mouse's nested pointer twice.
            [kIOHIDPrimaryUsagePageKey: kHIDPage_GenericDesktop, kIOHIDPrimaryUsageKey: kHIDUsage_GD_Pointer],
            [kIOHIDDeviceUsagePageKey: kHIDPage_Digitizer, kIOHIDDeviceUsageKey: kHIDUsage_Dig_TouchPad]
        ]
        IOHIDManagerSetDeviceMatchingMultiple(hid, matches as CFArray)
        let context = Unmanaged.passUnretained(self).toOpaque()
        IOHIDManagerRegisterDeviceMatchingCallback(hid, { context, result, _, device in
            guard let context, result == kIOReturnSuccess else { return }
            let monitor = Unmanaged<InputSourceMonitor>.fromOpaque(context).takeUnretainedValue()
            monitor.add(device)
        }, context)
        IOHIDManagerRegisterDeviceRemovalCallback(hid, { context, _, _, device in
            guard let context else { return }
            let monitor = Unmanaged<InputSourceMonitor>.fromOpaque(context).takeUnretainedValue()
            monitor.pointers.remove(device)
            monitor.trackpads.remove(device)
            monitor.lastTrackpadInput = 0
            monitor.resetMotion()
        }, context)
        IOHIDManagerRegisterInputValueCallback(hid, { context, result, _, value in
            guard let context, result == kIOReturnSuccess else { return }
            let monitor = Unmanaged<InputSourceMonitor>.fromOpaque(context).takeUnretainedValue()
            monitor.receive(value)
        }, context)
        manager = hid
        IOHIDManagerScheduleWithRunLoop(hid, CFRunLoopGetMain(), CFRunLoopMode.commonModes.rawValue)
        let result = IOHIDManagerOpen(hid, 0)
        guard result == kIOReturnSuccess else {
            OPDTouchLog.debug("Pointer HID open failed ret=\(result) access=\(IOHIDCheckAccess(kIOHIDRequestTypeListenEvent).rawValue)")
            stop()
            return
        }
        OPDTouchLog.debug("Pointer HID started")
    }

    func stop() {
        source = .unknown
        lastTrackpadInput = 0
        resetMotion()
        guard let manager else { return }
        IOHIDManagerRegisterInputValueCallback(manager, nil, nil)
        IOHIDManagerRegisterDeviceMatchingCallback(manager, nil, nil)
        IOHIDManagerRegisterDeviceRemovalCallback(manager, nil, nil)
        IOHIDManagerUnscheduleFromRunLoop(manager, CFRunLoopGetMain(), CFRunLoopMode.commonModes.rawValue)
        IOHIDManagerClose(manager, 0)
        self.manager = nil
        pointers.removeAll()
        trackpads.removeAll()
    }

    deinit { stop() }

    private func add(_ device: IOHIDDevice) {
        let vendor = IOHIDDeviceGetProperty(device, kIOHIDVendorIDKey as CFString) as? Int ?? 0
        let product = IOHIDDeviceGetProperty(device, kIOHIDProductIDKey as CFString) as? Int ?? 0
        let name = IOHIDDeviceGetProperty(device, kIOHIDProductKey as CFString) as? String ?? ""
        if OPDSelectionMode.isScreenDriver(vendor: vendor, product: product, name: name) {
            OPDTouchLog.debug("Pointer HID ignored screen device product=\(product)")
            return
        }
        pointers.insert(device)
        if IOHIDDeviceConformsTo(device, UInt32(kHIDPage_Digitizer), UInt32(kHIDUsage_Dig_TouchPad))
            || name.localizedCaseInsensitiveContains("trackpad") {
            trackpads.insert(device)
        }
        OPDTouchLog.debug("Pointer HID connected pointers=\(self.pointers.count) trackpads=\(self.trackpads.count)")
    }

    func touchBegan() {
        lastTrackpadInput = 0
        setSource(.touch)
    }

    private func setSource(_ next: Source) {
        resetMotion()
        guard source != next else { return }
        source = next
        onChange?()
    }

    private func receive(_ value: IOHIDValue) {
        guard source != .pointer else { return }
        let element = IOHIDValueGetElement(value)
        let device = IOHIDElementGetDevice(element)
        guard pointers.contains(device),
              IOHIDValueGetLength(value) <= MemoryLayout<Int>.size else { return }
        let page = Int(IOHIDElementGetUsagePage(element))
        let usage = Int(IOHIDElementGetUsage(element))
        let amount = IOHIDValueGetIntegerValue(value)
        if page == kHIDPage_Button && amount > 0
            || page == kHIDPage_GenericDesktop && usage == kHIDUsage_GD_Wheel && amount != 0
            || page == kHIDPage_Consumer && usage == kHIDUsage_Csmr_ACPan && amount != 0 {
            setSource(.pointer)
            return
        }

        let axis = page == kHIDPage_GenericDesktop && (usage == kHIDUsage_GD_X || usage == kHIDUsage_GD_Y)
        let trackpad = trackpads.contains(device)
        guard axis || (trackpad && page == kHIDPage_Digitizer) else { return }
        if axis && IOHIDElementIsRelative(element) && amount == 0 { return }
        let now = ProcessInfo.processInfo.systemUptime
        if trackpad { lastTrackpadInput = now }
        observeMotion(at: NSEvent.mouseLocation, now: now)
    }

    // Some trackpads translate contacts into clicks and scrolling above HID.
    // Accept those events only alongside an actual trackpad report.
    func trackpadAction(_ event: NSEvent, touchActive: Bool, lastTouch: TimeInterval) {
        let now = ProcessInfo.processInfo.systemUptime
        guard source != .pointer, !touchActive, now - lastTouch > 0.32,
              lastTrackpadInput > 0, now - lastTrackpadInput < 0.10,
              event.cgEvent?.getIntegerValueField(.eventSourceUserData) != OPDTouchConstants.syntheticEventTag,
              event.type != .scrollWheel || event.momentumPhase.isEmpty else { return }
        setSource(.pointer)
    }

    func resetMotion() {
        motionSample?.cancel()
        motionSample = nil
        motionOrigin = nil
    }

    private func observeMotion(at point: NSPoint, now: TimeInterval) {
        // Compare displacement in Cocoa points, not device-specific DPI counts.
        // Tiny back-and-forth movements must not accumulate indefinitely.
        if motionOrigin == nil || now - lastMotion > 0.35 { motionOrigin = point }
        lastMotion = now
        checkDisplacement(at: point)
        guard source != .pointer, motionSample == nil else { return }
        // The final HID report can arrive just before the cursor moves.
        let work = DispatchWorkItem { [weak self] in
            self?.motionSample = nil
            self?.checkDisplacement(at: NSEvent.mouseLocation)
        }
        motionSample = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.016, execute: work)
    }

    private func checkDisplacement(at point: NSPoint) {
        if let origin = motionOrigin, hypot(point.x - origin.x, point.y - origin.y) >= 5 {
            setSource(.pointer)
        }
    }
}
