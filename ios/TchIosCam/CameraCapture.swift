import Foundation
import AVFoundation
import CoreMedia
import CoreVideo

final class CameraCapture: NSObject, ObservableObject, AVCaptureVideoDataOutputSampleBufferDelegate {
    let session = AVCaptureSession()
    private let sessionQueue = DispatchQueue(label: "com.tch.ioscam.capture", qos: .userInteractive)
    private let outputQueue = DispatchQueue(label: "com.tch.ioscam.capture.out", qos: .userInteractive)

    private var videoInput: AVCaptureDeviceInput?
    private let videoOutput = AVCaptureVideoDataOutput()
    private var currentDevice: AVCaptureDevice?

    @Published private(set) var availableLenses: [TchProtocol.CameraLens] = []
    @Published private(set) var activeLens: TchProtocol.CameraLens = .backWide
    @Published private(set) var activeWidth: Int32 = 1920
    @Published private(set) var activeHeight: Int32 = 1080
    @Published private(set) var activeFps: Int32 = 60
    @Published private(set) var isTorchOn: Bool = false

    private var targetPreset: TchProtocol.ResolutionPreset = .p1080
    private var targetFps: Int32 = 60
    private var targetMirror: Bool = false
    private var targetOrientation: TchProtocol.CamOrientation = .landscapeRight
    private var targetZoom: Float = 1.0

    var onSampleBuffer: ((_ pixelBuffer: CVPixelBuffer, _ pts: CMTime) -> Void)?
    var onFormatChanged: ((_ width: Int32, _ height: Int32, _ fps: Int32, _ lens: TchProtocol.CameraLens) -> Void)?

    override init() {
        super.init()
        detectAvailableLenses()
    }

    func start() {
        AVCaptureDevice.requestAccess(for: .video) { [weak self] granted in
            guard granted, let self else { return }
            self.sessionQueue.async {
                self.configureSessionLocked(lens: self.activeLens, preset: self.targetPreset, fps: self.targetFps)
                if !self.session.isRunning {
                    self.session.startRunning()
                }
            }
        }
    }

    func stop() {
        sessionQueue.async {
            if self.session.isRunning {
                self.session.stopRunning()
            }
        }
    }

    func setConfig(preset: TchProtocol.ResolutionPreset, fps: Int32, lens: TchProtocol.CameraLens) {
        sessionQueue.async {
            self.targetPreset = preset
            self.targetFps = fps
            self.configureSessionLocked(lens: lens, preset: preset, fps: fps)
        }
    }

    func applyControl(torch: Bool, mirror: Bool, orientation: TchProtocol.CamOrientation, autoFocusTrigger: Bool, zoom: Float) {
        sessionQueue.async {
            let oldWasPortrait = (self.targetOrientation == .portrait)
            let newIsPortrait = (orientation == .portrait)
            self.targetMirror = mirror
            self.targetOrientation = orientation
            self.targetZoom = max(1.0, zoom)
            self.applyConnectionSettingsLocked()

            if oldWasPortrait != newIsPortrait {
                let w = self.activeWidth
                let h = self.activeHeight
                let newW = newIsPortrait ? min(w, h) : max(w, h)
                let newH = newIsPortrait ? max(w, h) : min(w, h)
                let fps = self.activeFps
                let lens = self.activeLens
                DispatchQueue.main.async {
                    self.activeWidth = newW
                    self.activeHeight = newH
                }
                self.onFormatChanged?(newW, newH, fps, lens)
            }

            guard let dev = self.currentDevice else { return }
            do {
                try dev.lockForConfiguration()
                if dev.hasTorch && dev.isTorchAvailable {
                    if torch {
                        try dev.setTorchModeOn(level: 0.7)
                    } else {
                        dev.torchMode = .off
                    }
                    DispatchQueue.main.async { self.isTorchOn = torch }
                }

                let clampedZoom = min(CGFloat(self.targetZoom), min(dev.activeFormat.videoMaxZoomFactor, 10.0))
                dev.videoZoomFactor = max(1.0, clampedZoom)

                if autoFocusTrigger {
                    if dev.isFocusPointOfInterestSupported {
                        dev.focusPointOfInterest = CGPoint(x: 0.5, y: 0.5)
                    }
                    if dev.isFocusModeSupported(.continuousAutoFocus) {
                        dev.focusMode = .continuousAutoFocus
                    }
                    if dev.isExposurePointOfInterestSupported {
                        dev.exposurePointOfInterest = CGPoint(x: 0.5, y: 0.5)
                    }
                    if dev.isExposureModeSupported(.continuousAutoExposure) {
                        dev.exposureMode = .continuousAutoExposure
                    }
                }
                dev.unlockForConfiguration()
            } catch {
                print("[CameraCapture] Device config error: \(error)")
            }
        }
    }

    func lensBitmask() -> UInt8 {
        var mask: UInt8 = 0
        for l in availableLenses {
            mask |= (1 << l.rawValue)
        }
        return mask
    }

    private func detectAvailableLenses() {
        let discovery = AVCaptureDevice.DiscoverySession(
            deviceTypes: [.builtInWideAngleCamera, .builtInUltraWideCamera, .builtInTelephotoCamera],
            mediaType: .unspecified,
            position: .unspecified
        )
        var found: [TchProtocol.CameraLens] = []
        for dev in discovery.devices {
            if dev.position == .back {
                switch dev.deviceType {
                case .builtInWideAngleCamera:
                    if !found.contains(.backWide) { found.append(.backWide) }
                case .builtInUltraWideCamera:
                    if !found.contains(.backUltraWide) { found.append(.backUltraWide) }
                case .builtInTelephotoCamera:
                    if !found.contains(.backTelephoto) { found.append(.backTelephoto) }
                default:
                    break
                }
            } else if dev.position == .front && dev.deviceType == .builtInWideAngleCamera {
                if !found.contains(.front) { found.append(.front) }
            }
        }
        found.sort { $0.rawValue < $1.rawValue }
        DispatchQueue.main.async {
            self.availableLenses = found
        }
    }

    private func device(for lens: TchProtocol.CameraLens) -> AVCaptureDevice? {
        switch lens {
        case .backWide:
            return AVCaptureDevice.default(.builtInWideAngleCamera, for: .video, position: .back)
        case .backUltraWide:
            return AVCaptureDevice.default(.builtInUltraWideCamera, for: .video, position: .back)
                ?? AVCaptureDevice.default(.builtInWideAngleCamera, for: .video, position: .back)
        case .backTelephoto:
            return AVCaptureDevice.default(.builtInTelephotoCamera, for: .video, position: .back)
                ?? AVCaptureDevice.default(.builtInWideAngleCamera, for: .video, position: .back)
        case .front:
            return AVCaptureDevice.default(.builtInWideAngleCamera, for: .video, position: .front)
        }
    }

    private func configureSessionLocked(lens: TchProtocol.CameraLens, preset: TchProtocol.ResolutionPreset, fps: Int32) {
        guard let dev = device(for: lens) else { return }

        session.beginConfiguration()
        session.sessionPreset = .inputPriority

        if let existing = videoInput {
            session.removeInput(existing)
            videoInput = nil
        }

        do {
            let input = try AVCaptureDeviceInput(device: dev)
            if session.canAddInput(input) {
                session.addInput(input)
                videoInput = input
                currentDevice = dev
            }
        } catch {
            print("[CameraCapture] Failed creating input: \(error)")
            session.commitConfiguration()
            return
        }

        if !session.outputs.contains(videoOutput) {
            videoOutput.videoSettings = [
                kCVPixelBufferPixelFormatTypeKey as String: kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
            ]
            videoOutput.alwaysDiscardsLateVideoFrames = true
            videoOutput.setSampleBufferDelegate(self, queue: outputQueue)
            if session.canAddOutput(videoOutput) {
                session.addOutput(videoOutput)
            }
        }

        let (wantW, wantH) = preset.dimensions
        let (chosenFormat, chosenFps) = pickBestFormat(device: dev, wantW: wantW, wantH: wantH, wantFps: fps)

        var actualW = wantW
        var actualH = wantH
        if let fmt = chosenFormat {
            let dims = CMVideoFormatDescriptionGetDimensions(fmt.formatDescription)
            actualW = dims.width
            actualH = dims.height
            do {
                try dev.lockForConfiguration()
                dev.activeFormat = fmt
                let dur = CMTime(value: 1, timescale: chosenFps)
                dev.activeVideoMinFrameDuration = dur
                dev.activeVideoMaxFrameDuration = dur
                if dev.isFocusModeSupported(.continuousAutoFocus) {
                    dev.focusMode = .continuousAutoFocus
                }
                if dev.isLowLightBoostSupported {
                    dev.automaticallyEnablesLowLightBoostWhenAvailable = true
                }
                dev.unlockForConfiguration()
            } catch {
                print("[CameraCapture] Format lock failed: \(error)")
            }
        }

        applyConnectionSettingsLocked()
        session.commitConfiguration()

        let outDims = outputDimensions(sensorW: actualW, sensorH: actualH, orientation: targetOrientation)
        DispatchQueue.main.async {
            self.activeLens = lens
            self.activeWidth = outDims.w
            self.activeHeight = outDims.h
            self.activeFps = chosenFps
            if lens == .front { self.isTorchOn = false }
        }
        onFormatChanged?(outDims.w, outDims.h, chosenFps, lens)
    }

    private func outputDimensions(sensorW: Int32, sensorH: Int32, orientation: TchProtocol.CamOrientation) -> (w: Int32, h: Int32) {
        if orientation == .portrait {
            return (min(sensorW, sensorH), max(sensorW, sensorH))
        }
        return (max(sensorW, sensorH), min(sensorW, sensorH))
    }

    private func applyConnectionSettingsLocked() {
        guard let conn = videoOutput.connection(with: .video) else { return }
        if conn.isVideoMirroringSupported {
            conn.isVideoMirrored = targetMirror
        }
        if #available(iOS 17.0, *) {
            let angle: CGFloat
            switch targetOrientation {
            case .landscapeRight: angle = 0
            case .landscapeLeft:  angle = 180
            case .portrait:       angle = 90
            }
            if conn.isVideoRotationAngleSupported(angle) {
                conn.videoRotationAngle = angle
            }
        } else {
            if conn.isVideoOrientationSupported {
                switch targetOrientation {
                case .landscapeRight: conn.videoOrientation = .landscapeRight
                case .landscapeLeft:  conn.videoOrientation = .landscapeLeft
                case .portrait:       conn.videoOrientation = .portrait
                }
            }
        }
        if conn.isVideoStabilizationSupported {
            // Disabled by default for minimum latency; standard adds 1-2 frame delay
            conn.preferredVideoStabilizationMode = .off
        }
    }

    private func pickBestFormat(device: AVCaptureDevice, wantW: Int32, wantH: Int32, wantFps: Int32) -> (AVCaptureDevice.Format?, Int32) {
        let formats = device.formats.filter {
            CMFormatDescriptionGetMediaSubType($0.formatDescription) == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
        }

        func supports(_ fmt: AVCaptureDevice.Format, fps: Int32) -> Bool {
            fmt.videoSupportedFrameRateRanges.contains {
                $0.minFrameRate <= Double(fps) && Double(fps) <= $0.maxFrameRate
            }
        }

        // Exact resolution + exact fps
        if let exact = formats.first(where: {
            let d = CMVideoFormatDescriptionGetDimensions($0.formatDescription)
            return d.width == wantW && d.height == wantH && supports($0, fps: wantFps)
        }) {
            return (exact, wantFps)
        }

        // Exact resolution + 30fps fallback
        if let res30 = formats.first(where: {
            let d = CMVideoFormatDescriptionGetDimensions($0.formatDescription)
            return d.width == wantW && d.height == wantH && supports($0, fps: 30)
        }) {
            return (res30, 30)
        }

        // Nearest resolution <= 4K supporting wantFps
        let sorted = formats.sorted { a, b in
            let da = CMVideoFormatDescriptionGetDimensions(a.formatDescription)
            let db = CMVideoFormatDescriptionGetDimensions(b.formatDescription)
            return (da.width * da.height) > (db.width * db.height)
        }
        if let best = sorted.first(where: {
            let d = CMVideoFormatDescriptionGetDimensions($0.formatDescription)
            return d.width <= wantW && supports($0, fps: wantFps)
        }) {
            return (best, wantFps)
        }

        return (sorted.first, 30)
    }

    func captureOutput(_ output: AVCaptureOutput, didOutput sampleBuffer: CMSampleBuffer, from connection: AVCaptureConnection) {
        guard let pb = CMSampleBufferGetImageBuffer(sampleBuffer) else { return }
        let pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer)
        onSampleBuffer?(pb, pts)
    }
}
