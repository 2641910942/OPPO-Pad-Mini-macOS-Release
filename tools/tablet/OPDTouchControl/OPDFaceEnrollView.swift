// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDFaceEnrollView.swift — iOS Face ID-inspired 360-degree circular enrollment experience
// inside OPDTouchControl.app (Liquid Glass, 60-tick animated green ring, live front-camera
// preview, ephemeral opd-face-worker IPC that exits immediately on close for 0 idle RAM/power).

import AppKit
import AVFoundation
import Combine
import CoreMedia
import CoreVideo
import Foundation
import SwiftUI

private let kFaceBlue = Color(red: 0.04, green: 0.52, blue: 1.0)
private let kFaceGreen = Color(red: 0.20, green: 0.78, blue: 0.35)

// MARK: - Mirrored Circular AVFoundation Preview Layer

@available(macOS 26.0, *)
struct OPDFaceCameraPreviewRepresentable: NSViewRepresentable {
    let session: AVCaptureSession
    let zoomScale: CGFloat

    final class PreviewNSView: NSView {
        let previewLayer = AVCaptureVideoPreviewLayer()
        var zoomScale: CGFloat = 1.0 {
            didSet {
                if abs(oldValue - zoomScale) > 0.005 {
                    applyTransform()
                }
            }
        }

        override init(frame frameRect: NSRect) {
            super.init(frame: frameRect)
            wantsLayer = true
            layer?.backgroundColor = NSColor.black.cgColor
            previewLayer.videoGravity = .resizeAspectFill
            // OPDCameraStreamSource already horizontally mirrors the front selfie camera;
            // do NOT apply an extra scaleX(-1) here or preview would be double-mirrored.
            layer?.addSublayer(previewLayer)
        }

        required init?(coder: NSCoder) { fatalError() }

        private func applyTransform() {
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            let s = max(1.0, zoomScale)
            // Must set bounds + position (NEVER frame after transform, which shrinks bounds by 1/s
            // and cancels visual zoom!).
            previewLayer.bounds = bounds
            previewLayer.position = CGPoint(x: bounds.midX, y: bounds.midY)
            previewLayer.setAffineTransform(CGAffineTransform(scaleX: s, y: s))
            CATransaction.commit()
        }

        override func layout() {
            super.layout()
            applyTransform()
        }
    }

    func makeNSView(context: Context) -> PreviewNSView {
        let v = PreviewNSView()
        v.previewLayer.session = session
        v.zoomScale = zoomScale
        return v
    }

    func updateNSView(_ nsView: PreviewNSView, context: Context) {
        if nsView.previewLayer.session !== session {
            nsView.previewLayer.session = session
        }
        nsView.zoomScale = zoomScale
    }
}

// MARK: - Ephemeral opd-face-worker IPC + Front Camera Capture Controller

final class OPDFaceEnrollSessionController: NSObject, ObservableObject, AVCaptureVideoDataOutputSampleBufferDelegate {
    @Published var step: OPDFaceEnrollStep = .intro
    @Published var snapshot: OPDFaceEnrollSnapshot
    @Published var cameraError: String = ""
    @Published var isCameraRunning: Bool = false
    @Published var accessibilityFrontOnly: Bool = false
    @Published var previewZoomScale: CGFloat = 1.0

    let captureSession = AVCaptureSession()

    private let workerPath = "/Library/Application Support/org.unixnu.OPDFace/opd-face-worker"
    private let modelsDir = "/Library/Application Support/org.unixnu.OPDFace/models"
    private let videoQueue = DispatchQueue(label: "org.unixnu.opdface.enroll.video", qos: .userInitiated)
    private let ipcQueue = DispatchQueue(label: "org.unixnu.opdface.enroll.ipc", qos: .userInitiated)

    private let workerLock = NSLock()
    private var workerProc: Process?
    private var workerInPipe: Pipe?
    private var workerOutPipe: Pipe?
    private var workerReady = false

    // Owned exclusively by ipcQueue (never mutated from main thread or deinit).
    private var workerLineReader = OPDFacePipeLineReader()

    private let busyLock = NSLock()
    private var sessionGen: UInt64 = 0
    private var frameInFlight = false
    private var lastFrameSendNs: UInt64 = 0
    private var active = false
    private var displayRotDeg: Int = 0
    private var lastAppliedZoom: Double = 1.0

    func updateDisplayRotationDeg(_ deg: Int) {
        let norm = OPDFaceCameraPillarbox.normalizeDeg(deg)
        let crop = OPDFaceCameraPillarbox.activeCropRect(srcW: 640, srcH: 480, displayRotDeg: norm)
        busyLock.lock()
        displayRotDeg = norm
        lastAppliedZoom = crop.previewZoomScale
        busyLock.unlock()
        // Pre-apply zoom for standard 4:3 front CMIO buffer immediately on rotation
        DispatchQueue.main.async { [weak self] in
            self?.previewZoomScale = CGFloat(crop.previewZoomScale)
        }
    }

    private var tracker: OPDFaceEnrollRingTracker
    private var verifiedPassword: String = ""
    private var requireLiveness: Bool = true
    private var onSaveTemplates: ((_ templates: [String], _ password: String, _ requireLiveness: Bool, _ done: @escaping (Bool, String) -> Void) -> Void)?

    init(requireLiveness: Bool = true,
         onSaveTemplates: ((_ templates: [String], _ password: String, _ requireLiveness: Bool, _ done: @escaping (Bool, String) -> Void) -> Void)? = nil) {
        self.requireLiveness = requireLiveness
        self.onSaveTemplates = onSaveTemplates
        var t = OPDFaceEnrollRingTracker(requireLiveness: requireLiveness)
        self.tracker = t
        self.snapshot = t.ingest(OPDFaceEnrollObservation())
        super.init()
    }

    deinit {
        // Synchronously terminate worker & stop camera on videoQueue (never rely on [weak self] in deinit).
        busyLock.lock()
        sessionGen &+= 1
        active = false
        frameInFlight = false
        busyLock.unlock()
        terminateWorkerNow()
        let sess = captureSession
        videoQueue.async {
            if sess.isRunning { sess.stopRunning() }
        }
    }

    private func currentGen() -> UInt64 {
        busyLock.lock()
        defer { busyLock.unlock() }
        return sessionGen
    }

    func beginEnrollment(verifiedPassword: String, requireLiveness: Bool) {
        busyLock.lock()
        sessionGen &+= 1
        let myGen = sessionGen
        active = false
        frameInFlight = false
        busyLock.unlock()

        self.verifiedPassword = verifiedPassword
        self.requireLiveness = requireLiveness
        self.tracker = OPDFaceEnrollRingTracker(requireLiveness: requireLiveness,
                                                accessibilityFrontOnly: accessibilityFrontOnly)
        self.snapshot = tracker.ingest(OPDFaceEnrollObservation())
        self.cameraError = ""
        self.step = .positioning

        AVCaptureDevice.requestAccess(for: .video) { [weak self] granted in
            DispatchQueue.main.async {
                guard let self, self.currentGen() == myGen else { return }
                if !granted {
                    self.cameraError = "未获得摄像头权限，请在「系统设置 → 隐私与安全性 → 摄像头」允许 OPPO Pad 控制中心访问摄像头。"
                    return
                }
                self.startWorkerAndCamera(gen: myGen)
            }
        }
    }

    func toggleAccessibilityMode() {
        accessibilityFrontOnly.toggle()
        tracker.setAccessibilityFrontOnly(accessibilityFrontOnly)
        snapshot = tracker.ingest(OPDFaceEnrollObservation())
    }

    func restartScan() {
        let myGen = currentGen()
        tracker.reset(accessibilityFrontOnly: accessibilityFrontOnly)
        snapshot = tracker.ingest(OPDFaceEnrollObservation())
        step = .positioning
        cameraError = ""
        if !isCameraRunning {
            startWorkerAndCamera(gen: myGen)
        }
    }

    func stopAll() {
        busyLock.lock()
        sessionGen &+= 1
        active = false
        frameInFlight = false
        busyLock.unlock()

        // Immediately terminate worker (unblocks any pending readLine on ipcQueue!)
        terminateWorkerNow()

        // Serialize stopRunning() on videoQueue so it can NEVER be overtaken by a queued startRunning().
        let sess = captureSession
        videoQueue.async { [weak self] in
            if sess.isRunning { sess.stopRunning() }
            DispatchQueue.main.async {
                self?.isCameraRunning = false
            }
        }
        verifiedPassword = ""
    }

    private func terminateWorkerNow() {
        workerLock.lock()
        let proc = workerProc
        let inP = workerInPipe
        workerReady = false
        workerProc = nil
        workerInPipe = nil
        workerOutPipe = nil
        workerLock.unlock()

        // Signal child to exit from caller thread; defer closing inPipe onto ipcQueue
        // so ipcQueue remains the sole owner of both inPipe and outPipe I/O and close.
        if let proc, proc.isRunning {
            proc.terminate()
        }
        if let inP {
            ipcQueue.async {
                try? inP.fileHandleForWriting.close()
            }
        }
    }

    private func startWorkerAndCamera(gen myGen: UInt64) {
        guard FileManager.default.isExecutableFile(atPath: workerPath) else {
            cameraError = "面容识别引擎尚未部署（缺少 \(workerPath)）。请先重新安装 OPDUnlock 随行套件。"
            return
        }
        let wantLiveArg = requireLiveness ? "1" : "0"

        ipcQueue.async { [weak self] in
            guard let self, self.currentGen() == myGen else { return }
            self.terminateWorkerNow()
            self.workerLineReader.reset()

            let proc = Process()
            proc.executableURL = URL(fileURLWithPath: self.workerPath)
            proc.arguments = [
                "--mode", "enroll-ipc",
                "--models", self.modelsDir,
                "--require-live", wantLiveArg,
                "--threads", "4",
            ]
            let inPipe = Pipe()
            let outPipe = Pipe()
            // Prevent SIGPIPE from killing OPDTouchControl if worker exits during a 230KB frame write.
            _ = fcntl(inPipe.fileHandleForWriting.fileDescriptor, F_SETNOSIGPIPE, 1)
            proc.standardInput = inPipe
            proc.standardOutput = outPipe
            proc.standardError = FileHandle.nullDevice

            do {
                try proc.run()
            } catch {
                DispatchQueue.main.async {
                    guard self.currentGen() == myGen else { return }
                    self.cameraError = "启动面容推理引擎失败：\(error.localizedDescription)"
                }
                return
            }

            self.workerLock.lock()
            if self.currentGen() != myGen {
                self.workerLock.unlock()
                try? inPipe.fileHandleForWriting.close()
                try? outPipe.fileHandleForReading.close()
                if proc.isRunning { proc.terminate() }
                return
            }
            self.workerProc = proc
            self.workerInPipe = inPipe
            self.workerOutPipe = outPipe
            self.workerLock.unlock()

            // Wait for initial {"ready":true} banner line from opd-face-worker
            guard let line = self.readLineFromWorker(outPipe: outPipe),
                  self.currentGen() == myGen,
                  let data = line.data(using: .utf8),
                  let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
                  (obj["ready"] as? Bool) == true else {
                try? outPipe.fileHandleForReading.close()
                if self.currentGen() == myGen {
                    self.terminateWorkerNow()
                    DispatchQueue.main.async {
                        guard self.currentGen() == myGen else { return }
                        self.cameraError = "面容识别模型加载失败，请确认模型文件完整。"
                    }
                }
                return
            }

            self.workerLock.lock()
            let stillSame = (self.currentGen() == myGen) && (self.workerProc === proc)
            if stillSame { self.workerReady = true }
            self.workerLock.unlock()
            guard stillSame else {
                try? outPipe.fileHandleForReading.close()
                return
            }

            self.busyLock.lock()
            guard self.sessionGen == myGen else {
                self.busyLock.unlock()
                try? outPipe.fileHandleForReading.close()
                self.terminateWorkerNow()
                return
            }
            self.active = true
            self.frameInFlight = false
            self.busyLock.unlock()

            self.configureAndStartCamera(gen: myGen)
        }
    }

    private func selectFrontCamera() -> AVCaptureDevice? {
        var types: [AVCaptureDevice.DeviceType] = [.builtInWideAngleCamera]
        if #available(macOS 14.0, *) {
            types.append(.external)
        }
        let disc = AVCaptureDevice.DiscoverySession(deviceTypes: types, mediaType: .video, position: .unspecified)
        for dev in disc.devices {
            let name = dev.localizedName.lowercased()
            if name.contains("front") || name.contains("前置") || dev.position == .front {
                return dev
            }
        }
        return disc.devices.first
    }

    private func configureAndStartCamera(gen myGen: UInt64) {
        // Serialize configuration + startRunning on videoQueue so it can NEVER race stopRunning().
        videoQueue.async { [weak self] in
            guard let self, self.currentGen() == myGen else { return }
            guard let dev = self.selectFrontCamera() else {
                DispatchQueue.main.async {
                    guard self.currentGen() == myGen else { return }
                    self.cameraError = "未检测到前置摄像头（请确认 OPDCamera 扩展已安装并运行）。"
                }
                return
            }
            do {
                let input = try AVCaptureDeviceInput(device: dev)
                self.captureSession.beginConfiguration()
                for oldIn in self.captureSession.inputs { self.captureSession.removeInput(oldIn) }
                for oldOut in self.captureSession.outputs { self.captureSession.removeOutput(oldOut) }

                if self.captureSession.canSetSessionPreset(.vga640x480) {
                    self.captureSession.sessionPreset = .vga640x480
                }
                guard self.captureSession.canAddInput(input) else {
                    self.captureSession.commitConfiguration()
                    DispatchQueue.main.async {
                        guard self.currentGen() == myGen else { return }
                        self.cameraError = "无法添加前置摄像头输入流。"
                    }
                    return
                }
                self.captureSession.addInput(input)

                let output = AVCaptureVideoDataOutput()
                output.alwaysDiscardsLateVideoFrames = true
                output.videoSettings = [
                    kCVPixelBufferPixelFormatTypeKey as String: kCVPixelFormatType_32BGRA
                ]
                output.setSampleBufferDelegate(self, queue: self.videoQueue)
                guard self.captureSession.canAddOutput(output) else {
                    self.captureSession.commitConfiguration()
                    DispatchQueue.main.async {
                        guard self.currentGen() == myGen else { return }
                        self.cameraError = "无法创建视频采样输出。"
                    }
                    return
                }
                self.captureSession.addOutput(output)
                self.captureSession.commitConfiguration()

                guard self.currentGen() == myGen else { return }
                self.captureSession.startRunning()
                DispatchQueue.main.async {
                    guard self.currentGen() == myGen else { return }
                    self.isCameraRunning = true
                }
            } catch {
                DispatchQueue.main.async {
                    guard self.currentGen() == myGen else { return }
                    self.cameraError = "打开前置摄像头失败：\(error.localizedDescription)"
                }
            }
        }
    }

    func captureOutput(_ output: AVCaptureOutput,
                       didOutput sampleBuffer: CMSampleBuffer,
                       from connection: AVCaptureConnection) {
        let nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
        busyLock.lock()
        let myGen = sessionGen
        let shouldProcess = active && !frameInFlight && (nowNs >= lastFrameSendNs + 66_000_000) // ~15 fps snappy capture
        if shouldProcess {
            frameInFlight = true
            lastFrameSendNs = nowNs
        }
        busyLock.unlock()
        guard shouldProcess else { return }

        guard let imgBuf = CMSampleBufferGetImageBuffer(sampleBuffer) else {
            clearInFlight()
            return
        }

        CVPixelBufferLockBaseAddress(imgBuf, .readOnly)
        let srcW = CVPixelBufferGetWidth(imgBuf)
        let srcH = CVPixelBufferGetHeight(imgBuf)
        let stride = CVPixelBufferGetBytesPerRow(imgBuf)
        let basePtr = CVPixelBufferGetBaseAddress(imgBuf)

        busyLock.lock()
        let curDispRot = displayRotDeg
        let prevZoom = lastAppliedZoom
        busyLock.unlock()
        let crop = OPDFaceCameraPillarbox.activeCropRect(srcW: srcW, srcH: srcH, displayRotDeg: curDispRot)
        if abs(prevZoom - crop.previewZoomScale) > 0.02 {
            busyLock.lock()
            lastAppliedZoom = crop.previewZoomScale
            busyLock.unlock()
            let cropZoom = CGFloat(crop.previewZoomScale)
            DispatchQueue.main.async { [weak self] in
                self?.previewZoomScale = cropZoom
            }
        }

        var dstW = crop.width
        var dstH = crop.height
        var bgrData = Data()
        if let basePtr, srcW >= 16, srcH >= 16, crop.width >= 16, crop.height >= 16 {
            let maxEdge = 320
            let longSide = max(crop.width, crop.height)
            if longSide > maxEdge {
                let s = Double(maxEdge) / Double(longSide)
                dstW = max(16, Int((Double(crop.width) * s).rounded()))
                dstH = max(16, Int((Double(crop.height) * s).rounded()))
            }
            bgrData = Data(count: dstW * dstH * 3)
            let srcBytes = basePtr.assumingMemoryBound(to: UInt8.self)
            bgrData.withUnsafeMutableBytes { dstRaw in
                let dst = dstRaw.bindMemory(to: UInt8.self).baseAddress!
                var mapX = [Int](repeating: 0, count: dstW)
                for x in 0..<dstW {
                    mapX[x] = min(srcW - 1, crop.x + (x * crop.width) / dstW)
                }
                for y in 0..<dstH {
                    let sy = min(srcH - 1, crop.y + (y * crop.height) / dstH)
                    let sRow = srcBytes.advanced(by: sy * stride)
                    let dRow = dst.advanced(by: y * dstW * 3)
                    for x in 0..<dstW {
                        // OPDCameraStreamSource already delivers mirrored front selfie frames;
                        // cropping pillarbox bars keeps portrait/landscape enrollment 1:1 with lockscreen bridge.
                        let px = sRow.advanced(by: mapX[x] * 4)
                        dRow[x * 3 + 0] = px[0]
                        dRow[x * 3 + 1] = px[1]
                        dRow[x * 3 + 2] = px[2]
                    }
                }
            }
        }
        CVPixelBufferUnlockBaseAddress(imgBuf, .readOnly)

        guard !bgrData.isEmpty else {
            clearInFlight()
            return
        }

        ipcQueue.async { [weak self] in
            guard let self else { return }
            defer { self.clearInFlight() }
            self.workerLock.lock()
            let ready = self.workerReady
            let inPipe = self.workerInPipe
            let outPipe = self.workerOutPipe
            self.workerLock.unlock()
            guard ready, self.currentGen() == myGen, let inPipe, let outPipe else { return }

            var hdr: [UInt32] = [0x454E5246, UInt32(dstW), UInt32(dstH), 1] // magic "ENRF", wantEmbed=1
            let hdrData = Data(bytes: &hdr, count: 16)
            do {
                try inPipe.fileHandleForWriting.write(contentsOf: hdrData)
                try inPipe.fileHandleForWriting.write(contentsOf: bgrData)
            } catch {
                try? outPipe.fileHandleForReading.close()
                self.handleWorkerFatalError(gen: myGen, message: "面容识别进程已断开，请重新开始录入")
                return
            }

            guard let line = self.readLineFromWorker(outPipe: outPipe) else {
                self.handleWorkerFatalError(gen: myGen, message: "面容识别进程意外退出，请重新开始录入")
                return
            }
            guard self.currentGen() == myGen,
                  let data = line.data(using: .utf8),
                  let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
                  (obj["ok"] as? Bool) == true else {
                return
            }

            let obs = OPDFaceEnrollObservation(
                nowMs: clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1_000_000,
                hasFace: (obj["hasFace"] as? Bool) ?? false,
                faceCount: (obj["faces"] as? Int) ?? 0,
                detScore: (obj["detScore"] as? Double) ?? 0,
                yaw: (obj["yaw"] as? Double) ?? 0,
                pitch: (obj["pitch"] as? Double) ?? 0,
                rollDeg: (obj["rollDeg"] as? Double) ?? 0,
                centerDist: (obj["centerDist"] as? Double) ?? 1,
                faceSize: (obj["faceSize"] as? Double) ?? 0,
                sector: (obj["sector"] as? Int) ?? -1,
                liveValid: (obj["liveValid"] as? Bool) ?? false,
                liveLabel: (obj["liveLabel"] as? Int) ?? -1,
                liveScore: (obj["liveScore"] as? Double) ?? 0,
                embedValid: (obj["embedValid"] as? Bool) ?? false,
                embedHex: (obj["embedHex"] as? String) ?? ""
            )

            DispatchQueue.main.async {
                self.handleObservationOnMain(obs, gen: myGen)
            }
        }
    }

    private func clearInFlight() {
        busyLock.lock()
        frameInFlight = false
        busyLock.unlock()
    }

    // Called exclusively on ipcQueue (sole owner of workerLineReader and outPipe read handle).
    private func readLineFromWorker(outPipe: Pipe) -> String? {
        let fh = outPipe.fileHandleForReading
        guard let line = workerLineReader.readLine(fd: fh.fileDescriptor) else {
            try? fh.close()
            return nil
        }
        return line
    }

    // Called on ipcQueue if opd-face-worker crashes or closes stdout/stdin mid-enrollment:
    // stop spinning immediately under busyLock, tear down camera/worker, and surface a recoverable UI error.
    private func handleWorkerFatalError(gen myGen: UInt64, message: String) {
        busyLock.lock()
        let stillCurrent = (sessionGen == myGen)
        if stillCurrent {
            active = false
        }
        busyLock.unlock()
        guard stillCurrent else { return }
        terminateWorkerNow()
        videoQueue.async { [weak self] in
            self?.captureSession.stopRunning()
        }
        DispatchQueue.main.async { [weak self] in
            guard let self, self.currentGen() == myGen else { return }
            self.isCameraRunning = false
            self.cameraError = message
        }
    }

    private func handleObservationOnMain(_ obs: OPDFaceEnrollObservation, gen myGen: UInt64) {
        guard currentGen() == myGen else { return }
        let snap = tracker.ingest(obs)
        snapshot = snap
        step = snap.step

        if snap.readyToSave {
            // Stop camera & worker immediately once all pose templates are collected
            let templates = tracker.collectedTemplates
            let pw = verifiedPassword
            let live = requireLiveness
            stopAll()
            onSaveTemplates?(templates, pw, live) { [weak self] ok, msg in
                DispatchQueue.main.async {
                    guard let self else { return }
                    if ok {
                        self.tracker.markCompleted()
                        self.snapshot = self.tracker.ingest(OPDFaceEnrollObservation())
                        self.step = .completed
                    } else {
                        self.cameraError = msg
                        self.step = .intro
                    }
                }
            }
        }
    }
}

// MARK: - iOS Face ID 60-Tick Radial Progress Ring View

@available(macOS 26.0, *)
struct OPDFaceIdProgressRing: View {
    let tickFilled: [Bool]
    let cursorAngleDeg: Double?
    let isPositioning: Bool
    let isQualityGood: Bool
    let diameter: CGFloat

    @State private var pulse = false

    var body: some View {
        ZStack {
            ForEach(0..<OPDFaceEnrollRingTracker.totalTicks, id: \.self) { i in
                let filled = i < tickFilled.count ? tickFilled[i] : false
                // Match classifyPoseRingSector: 0 deg = right (3 o'clock), CCW
                let mathAngleDeg = Double(i) * (360.0 / Double(OPDFaceEnrollRingTracker.totalTicks))
                // SwiftUI rotationEffect is clockwise from 12 o'clock (-90 math deg)
                let swiftDeg = 90.0 - mathAngleDeg
                let isNearCursor: Bool = {
                    guard let c = cursorAngleDeg else { return false }
                    let diff = abs(((mathAngleDeg - c + 540.0).truncatingRemainder(dividingBy: 360.0)) - 180.0)
                    return diff <= 16.0
                }()

                Capsule()
                    .fill(
                        filled
                            ? kFaceGreen
                            : (isNearCursor
                                ? Color.white.opacity(0.82)
                                : Color.white.opacity(isPositioning ? (pulse ? 0.36 : 0.18) : 0.22))
                    )
                    .frame(
                        width: filled ? 3.5 : 2.6,
                        height: filled ? 18.0 : (isNearCursor ? 14.0 : 10.5)
                    )
                    .offset(y: -(diameter * 0.5 - (filled ? 9.0 : 11.0)))
                    .rotationEffect(.degrees(swiftDeg))
                    .animation(.spring(response: 0.28, dampingFraction: 0.68), value: filled)
            }
        }
        .frame(width: diameter, height: diameter)
        .onAppear {
            withAnimation(.easeInOut(duration: 1.1).repeatForever(autoreverses: true)) {
                pulse = true
            }
        }
    }
}

// MARK: - Full iOS Face ID Enrollment Sheet / Window View

@available(macOS 26.0, *)
struct OPDFaceEnrollView: View {
    @ObservedObject var unlockStore: OPDUnlockSettingsStore
    @ObservedObject var controller: OPDFaceEnrollSessionController
    let onClose: () -> Void

    @State private var passwordInput: String = ""
    @State private var requireLiveness: Bool = true
    @State private var authError: String = ""
    @State private var verifyingPassword: Bool = false

    init(unlockStore: OPDUnlockSettingsStore,
         controller: OPDFaceEnrollSessionController,
         onClose: @escaping () -> Void) {
        self.unlockStore = unlockStore
        self.controller = controller
        self.onClose = onClose
        _requireLiveness = State(initialValue: unlockStore.faceRequireLiveness)
    }

    var body: some View {
        ZStack {
            LinearGradient(
                colors: [Color(red: 0.05, green: 0.07, blue: 0.13), Color(red: 0.02, green: 0.03, blue: 0.06)],
                startPoint: .topLeading,
                endPoint: .bottomTrailing
            )
            .ignoresSafeArea()

            GeometryReader { geo in
                let isCompactLandscape = geo.size.width > geo.size.height + 60 && geo.size.height < 490
                VStack(spacing: isCompactLandscape ? 10 : 18) {
                    // Top bar with Close button
                    HStack {
                        Button {
                            controller.stopAll()
                            onClose()
                        } label: {
                            Text("取消")
                                .font(.system(size: 13.5, weight: .medium))
                                .foregroundStyle(.white.opacity(0.82))
                        }
                        .buttonStyle(.plain)

                        Spacer()

                        if controller.step == .positioning || controller.step == .scanning {
                            Button {
                                controller.toggleAccessibilityMode()
                            } label: {
                                Text(controller.accessibilityFrontOnly ? "切换为 360° 扫描" : "辅助功能选项")
                                    .font(.system(size: 12.5, weight: .medium))
                                    .foregroundStyle(kFaceBlue)
                            }
                            .buttonStyle(.plain)
                        }
                    }
                    .padding(.horizontal, 22)
                    .padding(.top, isCompactLandscape ? 12 : 18)

                    Spacer(minLength: 4)

                    switch controller.step {
                    case .intro:
                        introContent(compactLandscape: isCompactLandscape)
                    case .positioning, .scanning, .saving:
                        scanningContent(compactLandscape: isCompactLandscape)
                    case .completed:
                        completedContent
                    }

                    Spacer(minLength: 8)
                }
                .frame(width: geo.size.width, height: geo.size.height)
            }
        }
        .onAppear {
            syncCurrentDisplayRotation()
        }
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didChangeScreenParametersNotification)) { _ in
            syncCurrentDisplayRotation()
        }
        .onDisappear {
            controller.stopAll()
        }
    }

    private func syncCurrentDisplayRotation() {
        let dispId = opdResolveBuiltinDisplayID()
        let deg = Int(CGDisplayRotation(dispId).rounded())
        controller.updateDisplayRotationDeg(deg)
    }

    @ViewBuilder
    private func introContent(compactLandscape: Bool) -> some View {
        if compactLandscape {
            HStack(alignment: .center, spacing: 22) {
                VStack(spacing: 14) {
                    ZStack {
                        Circle()
                            .fill(kFaceBlue.opacity(0.16))
                            .frame(width: 82, height: 82)
                        Image(systemName: "faceid")
                            .font(.system(size: 42, weight: .light))
                            .foregroundStyle(kFaceBlue)
                    }
                    Text("设置面容解锁")
                        .font(.system(size: 22, weight: .bold, design: .rounded))
                        .foregroundStyle(.white)
                    Text("居中后缓慢转动头部一圈即可完成多角度录入。")
                        .font(.system(size: 12.5))
                        .foregroundStyle(.white.opacity(0.76))
                        .multilineTextAlignment(.center)
                }
                .frame(width: 230)

                VStack(alignment: .leading, spacing: 10) {
                    VStack(alignment: .leading, spacing: 8) {
                        privacyRow(icon: "lock.shield.fill", text: "仅本地加密保存特征向量，不保存照片。")
                        privacyRow(icon: "bolt.slash.fill", text: "亮屏唤醒按需扫描，息屏零相机功耗。")
                        privacyRow(icon: "key.fill", text: "重启后首次需输 PIN，此后刷脸上滑解锁。")
                    }
                    .padding(12)
                    .background(Color.white.opacity(0.07), in: RoundedRectangle(cornerRadius: 14, style: .continuous))

                    HStack {
                        Text("开启活体防伪保护")
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(.white.opacity(0.88))
                        Spacer()
                        Toggle("", isOn: $requireLiveness)
                            .labelsHidden()
                            .toggleStyle(.switch)
                            .controlSize(.small)
                    }

                    SecureField("", text: $passwordInput,
                                prompt: Text("输入当前 macOS 登录密码以开始").foregroundStyle(.white.opacity(0.45)))
                        .textFieldStyle(.plain)
                        .font(.system(size: 13.5))
                        .foregroundStyle(.white)
                        .padding(.horizontal, 12)
                        .padding(.vertical, 9)
                        .background(Color.white.opacity(0.11), in: RoundedRectangle(cornerRadius: 10, style: .continuous))
                        .overlay(RoundedRectangle(cornerRadius: 10, style: .continuous).stroke(Color.white.opacity(0.20), lineWidth: 0.8))
                        .onSubmit { verifyAndStart() }

                    if !authError.isEmpty || !controller.cameraError.isEmpty {
                        Text(!authError.isEmpty ? authError : controller.cameraError)
                            .font(.system(size: 11.5, weight: .medium))
                            .foregroundStyle(Color.red.opacity(0.95))
                    }

                    Button(action: verifyAndStart) {
                        Text(verifyingPassword ? "正在验证密码..." : "开始使用")
                            .font(.system(size: 14.5, weight: .semibold, design: .rounded))
                            .foregroundStyle(.white)
                            .frame(maxWidth: .infinity)
                            .padding(.vertical, 10)
                            .background(kFaceBlue, in: RoundedRectangle(cornerRadius: 12, style: .continuous))
                    }
                    .buttonStyle(.plain)
                    .disabled(verifyingPassword || passwordInput.isEmpty)
                    .opacity((verifyingPassword || passwordInput.isEmpty) ? 0.55 : 1.0)
                }
                .frame(maxWidth: .infinity)
            }
            .padding(.horizontal, 26)
        } else {
            VStack(spacing: 18) {
                ZStack {
                    Circle()
                        .fill(kFaceBlue.opacity(0.16))
                        .frame(width: 96, height: 96)
                    Image(systemName: "faceid")
                        .font(.system(size: 48, weight: .light))
                        .foregroundStyle(kFaceBlue)
                }

                VStack(spacing: 8) {
                    Text("设置面容解锁")
                        .font(.system(size: 26, weight: .bold, design: .rounded))
                        .foregroundStyle(.white)
                    Text("先将面部置于圆形取景框内，随后像 iOS 面容 ID 一样缓慢转动头部一圈，采集多角度特征。")
                        .font(.system(size: 13.5))
                        .foregroundStyle(.white.opacity(0.76))
                        .multilineTextAlignment(.center)
                        .fixedSize(horizontal: false, vertical: true)
                        .padding(.horizontal, 28)
                }

                VStack(alignment: .leading, spacing: 10) {
                    privacyRow(icon: "lock.shield.fill",
                               text: "仅在本地加密保存 128 维特征向量，绝不保存原始照片。")
                    privacyRow(icon: "bolt.slash.fill",
                               text: "仅亮屏唤醒时按需扫描，息屏与休眠零相机功耗。")
                    privacyRow(icon: "key.fill",
                               text: "重启后首次登录需输入 PIN 或系统密码，此后刷脸上滑即可解锁。")
                }
                .padding(14)
                .background(Color.white.opacity(0.07), in: RoundedRectangle(cornerRadius: 16, style: .continuous))
                .padding(.horizontal, 24)

                VStack(spacing: 10) {
                    HStack {
                        Text("开启活体防伪保护（防照片 / 屏幕）")
                            .font(.system(size: 12.5, weight: .medium))
                            .foregroundStyle(.white.opacity(0.88))
                        Spacer()
                        Toggle("", isOn: $requireLiveness)
                            .labelsHidden()
                            .toggleStyle(.switch)
                            .controlSize(.small)
                    }
                    .padding(.horizontal, 28)

                    SecureField("", text: $passwordInput,
                                prompt: Text("输入当前 macOS 登录密码以开始").foregroundStyle(.white.opacity(0.45)))
                        .textFieldStyle(.plain)
                        .font(.system(size: 14))
                        .foregroundStyle(.white)
                        .padding(.horizontal, 14)
                        .padding(.vertical, 10)
                        .background(Color.white.opacity(0.11), in: RoundedRectangle(cornerRadius: 12, style: .continuous))
                        .overlay(RoundedRectangle(cornerRadius: 12, style: .continuous).stroke(Color.white.opacity(0.20), lineWidth: 0.8))
                        .padding(.horizontal, 24)
                        .onSubmit { verifyAndStart() }

                    if !authError.isEmpty || !controller.cameraError.isEmpty {
                        Text(!authError.isEmpty ? authError : controller.cameraError)
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(Color.red.opacity(0.95))
                            .multilineTextAlignment(.center)
                            .padding(.horizontal, 24)
                    }

                    Button(action: verifyAndStart) {
                        Text(verifyingPassword ? "正在验证密码..." : "开始使用")
                            .font(.system(size: 15, weight: .semibold, design: .rounded))
                            .foregroundStyle(.white)
                            .frame(maxWidth: .infinity)
                            .padding(.vertical, 12)
                            .background(kFaceBlue, in: RoundedRectangle(cornerRadius: 14, style: .continuous))
                    }
                    .buttonStyle(.plain)
                    .disabled(verifyingPassword || passwordInput.isEmpty)
                    .opacity((verifyingPassword || passwordInput.isEmpty) ? 0.55 : 1.0)
                    .padding(.horizontal, 24)
                    .padding(.top, 4)
                }
            }
        }
    }

    @ViewBuilder
    private func scanningContent(compactLandscape: Bool) -> some View {
        let snap = controller.snapshot
        let ringDia: CGFloat = compactLandscape ? 250 : 288
        let camDia: CGFloat = compactLandscape ? 196 : 226
        let ringCluster = ZStack {
            // 60-tick iOS Face ID radial ring
            OPDFaceIdProgressRing(
                tickFilled: snap.tickFilled,
                cursorAngleDeg: snap.cursorAngleDeg,
                isPositioning: snap.step == .positioning,
                isQualityGood: snap.isQualityGood,
                diameter: ringDia
            )

            // Circular mirrored live front-camera viewfinder (auto-cropped for portrait pillarbox)
            OPDFaceCameraPreviewRepresentable(session: controller.captureSession, zoomScale: controller.previewZoomScale)
                .frame(width: camDia, height: camDia)
                .clipShape(Circle())
                .overlay(
                    Circle()
                        .strokeBorder(
                            snap.isQualityGood ? Color.white.opacity(0.32) : Color.orange.opacity(0.75),
                            lineWidth: 2.0
                        )
                )
                .shadow(color: .black.opacity(0.45), radius: 14, y: 4)

            if snap.step == .saving {
                Circle()
                    .fill(Color.black.opacity(0.48))
                    .frame(width: camDia, height: camDia)
                ProgressView()
                    .controlSize(.large)
                    .tint(.white)
            }
        }

        let textCluster = VStack(spacing: 8) {
            Text(snap.guidanceTitle)
                .font(.system(size: compactLandscape ? 20 : 22, weight: .bold, design: .rounded))
                .foregroundStyle(.white)
                .multilineTextAlignment(.center)
            Text(snap.guidanceSubtitle)
                .font(.system(size: 13.5, weight: .medium))
                .foregroundStyle(.white.opacity(0.74))
                .multilineTextAlignment(.center)
                .padding(.horizontal, compactLandscape ? 12 : 28)

            Text("\(Int((snap.progress * 100.0).rounded()))%")
                .font(.system(size: 13, weight: .semibold, design: .rounded))
                .monospacedDigit()
                .foregroundStyle(kFaceGreen)
                .padding(.top, 2)

            if !controller.cameraError.isEmpty {
                Text(controller.cameraError)
                    .font(.system(size: 12, weight: .medium))
                    .foregroundStyle(Color.red.opacity(0.95))
                    .multilineTextAlignment(.center)
                    .padding(.horizontal, 16)
            }
        }

        if compactLandscape {
            HStack(alignment: .center, spacing: 26) {
                ringCluster
                textCluster.frame(maxWidth: 280)
            }
            .padding(.horizontal, 24)
        } else {
            VStack(spacing: 22) {
                ringCluster
                textCluster
            }
        }
    }

    @ViewBuilder
    private var completedContent: some View {
        VStack(spacing: 20) {
            ZStack {
                Circle()
                    .fill(kFaceGreen.opacity(0.18))
                    .frame(width: 112, height: 112)
                Image(systemName: "checkmark.circle.fill")
                    .font(.system(size: 64, weight: .regular))
                    .foregroundStyle(kFaceGreen)
            }

            VStack(spacing: 8) {
                Text("面容解锁已设置完成")
                    .font(.system(size: 24, weight: .bold, design: .rounded))
                    .foregroundStyle(.white)
                Text("现可在锁屏唤醒时自动识别您的面容，识别后向上轻扫即可进入桌面。")
                    .font(.system(size: 13.5))
                    .foregroundStyle(.white.opacity(0.76))
                    .multilineTextAlignment(.center)
                    .padding(.horizontal, 32)
            }

            Button {
                controller.stopAll()
                onClose()
            } label: {
                Text("完成")
                    .font(.system(size: 15, weight: .semibold, design: .rounded))
                    .foregroundStyle(.white)
                    .frame(maxWidth: .infinity)
                    .padding(.vertical, 12)
                    .background(kFaceBlue, in: RoundedRectangle(cornerRadius: 14, style: .continuous))
            }
            .buttonStyle(.plain)
            .padding(.horizontal, 40)
            .padding(.top, 12)
        }
    }

    @ViewBuilder
    private func privacyRow(icon: String, text: String) -> some View {
        HStack(alignment: .top, spacing: 10) {
            Image(systemName: icon)
                .font(.system(size: 14, weight: .semibold))
                .foregroundStyle(kFaceBlue)
                .frame(width: 20)
            Text(text)
                .font(.system(size: 12))
                .foregroundStyle(.white.opacity(0.84))
                .fixedSize(horizontal: false, vertical: true)
        }
    }

    private func verifyAndStart() {
        authError = ""
        let pw = passwordInput
        guard !pw.isEmpty else {
            authError = "请输入当前 macOS 登录密码"
            return
        }
        verifyingPassword = true
        let user = unlockStore.username
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "verify_native",
                "username": user,
                "password": pw,
            ])
            await MainActor.run {
                verifyingPassword = false
                if (resp?["ok"] as? Bool) == true {
                    passwordInput = ""
                    controller.beginEnrollment(verifiedPassword: pw, requireLiveness: requireLiveness)
                } else {
                    authError = "macOS 登录密码不正确，请重试"
                }
            }
        }
    }
}

// MARK: - Dedicated Floating Window Controller for Face ID Enrollment

@available(macOS 26.0, *)
@MainActor
final class OPDFaceEnrollWindowController {
    static let shared = OPDFaceEnrollWindowController()
    private var window: NSWindow?
    private var enrollController: OPDFaceEnrollSessionController?
    private var closeObserver: NSObjectProtocol?
    private var screenObserver: NSObjectProtocol?

    private func fitAndCenter(_ win: NSWindow) {
        let vis = (win.screen ?? NSScreen.main ?? NSScreen.screens.first)?.visibleFrame
            ?? NSRect(x: 0, y: 0, width: 672, height: 1008)
        let layout = OPDFaceEnrollWindowLayout.resolve(visibleWidth: vis.width, visibleHeight: vis.height)
        let targetSize = NSSize(width: layout.width, height: layout.height)
        let origin = NSPoint(
            x: vis.midX - targetSize.width * 0.5,
            y: vis.midY - targetSize.height * 0.5
        )
        win.setFrame(NSRect(origin: origin, size: targetSize), display: true, animate: false)
    }

    func present(unlockStore: OPDUnlockSettingsStore) {
        if let existing = window {
            fitAndCenter(existing)
            existing.makeKeyAndOrderFront(nil)
            NSApp.activate(ignoringOtherApps: true)
            return
        }
        let ctrl = OPDFaceEnrollSessionController(
            requireLiveness: unlockStore.faceRequireLiveness,
            onSaveTemplates: { templates, pw, live, done in
                unlockStore.saveFaceTemplates(templatesHex: templates.joined(),
                                              templateCount: templates.count,
                                              password: pw,
                                              requireLiveness: live,
                                              completion: done)
            }
        )
        self.enrollController = ctrl
        let view = OPDFaceEnrollView(unlockStore: unlockStore, controller: ctrl) { [weak self] in
            self?.close()
        }
        let host = NSHostingController(rootView: view)
        let win = NSWindow(contentViewController: host)
        win.title = "设置面容解锁"
        win.styleMask = [.titled, .closable, .fullSizeContentView]
        win.titlebarAppearsTransparent = true
        win.titleVisibility = .hidden
        win.isMovableByWindowBackground = true
        win.appearance = NSAppearance(named: .darkAqua)
        win.isReleasedWhenClosed = false
        fitAndCenter(win)

        closeObserver = NotificationCenter.default.addObserver(forName: NSWindow.willCloseNotification, object: win, queue: .main) { [weak self] _ in
            Task { @MainActor in
                self?.enrollController?.stopAll()
                self?.enrollController = nil
                self?.removeObservers()
                self?.window = nil
            }
        }
        screenObserver = NotificationCenter.default.addObserver(forName: NSApplication.didChangeScreenParametersNotification, object: nil, queue: .main) { [weak self] _ in
            Task { @MainActor in
                if let w = self?.window {
                    self?.fitAndCenter(w)
                }
            }
        }
        self.window = win
        win.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
    }

    private func removeObservers() {
        if let obs = closeObserver {
            NotificationCenter.default.removeObserver(obs)
            closeObserver = nil
        }
        if let obs = screenObserver {
            NotificationCenter.default.removeObserver(obs)
            screenObserver = nil
        }
    }

    func close() {
        enrollController?.stopAll()
        enrollController = nil
        removeObservers()
        window?.close()
        window = nil
    }
}
