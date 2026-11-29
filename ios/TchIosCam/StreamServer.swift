import Foundation
import Network
import UIKit
import os.lock

final class StreamServer: ObservableObject {
    @Published private(set) var isListening = false
    @Published private(set) var isConnected = false
    @Published private(set) var clientEndpoint = ""
    @Published private(set) var localIPs: [String] = []
    @Published private(set) var codec: TchProtocol.VideoCodec = .h264
    @Published private(set) var bitrateKbps: UInt32 = 25_000

    private let capture: CameraCapture
    private let encoder = VideoEncoder()

    private let netQueue = DispatchQueue(label: "com.tch.ioscam.net", qos: .userInteractive)
    private var stateLock = os_unfair_lock_s()
    private var connectedFlag = false
    private var activeCodec: TchProtocol.VideoCodec = .h264
    private var activeBitrateKbps: UInt32 = 25_000

    private var listener: NWListener?
    private var connection: NWConnection?
    private var recvBuffer = Data()
    private var seqCounter: UInt32 = 0
    private var inFlightFrames: Int = 0
    private var infoTimer: DispatchSourceTimer?

    private var currentWidth: UInt16 = 1920
    private var currentHeight: UInt16 = 1080
    private var currentFps: UInt8 = 60
    private var currentLens: TchProtocol.CameraLens = .backWide

    private func setConnectedFlag(_ val: Bool) {
        os_unfair_lock_lock(&stateLock)
        connectedFlag = val
        os_unfair_lock_unlock(&stateLock)
    }

    private func getConnectedFlag() -> Bool {
        os_unfair_lock_lock(&stateLock)
        let v = connectedFlag
        os_unfair_lock_unlock(&stateLock)
        return v
    }

    init(capture: CameraCapture) {
        self.capture = capture
        UIDevice.current.isBatteryMonitoringEnabled = true
        refreshLocalIPs()

        capture.onFormatChanged = { [weak self] w, h, fps, lens in
            guard let self else { return }
            self.netQueue.async {
                self.currentWidth = UInt16(max(1, w))
                self.currentHeight = UInt16(max(1, h))
                self.currentFps = UInt8(max(1, fps))
                self.currentLens = lens
                self.encoder.configure(
                    codec: self.activeCodec,
                    width: w,
                    height: h,
                    fps: fps,
                    bitrateKbps: self.activeBitrateKbps
                )
                self.sendVideoConfigLocked()
            }
        }

        capture.onSampleBuffer = { [weak self] pb, pts in
            guard let self, self.getConnectedFlag() else { return }
            self.encoder.encode(pixelBuffer: pb, pts: pts)
        }

        encoder.onEncodedFrame = { [weak self] annexB, ptsUs, isKeyframe in
            self?.sendVideoFrame(annexB: annexB, ptsUs: ptsUs, isKeyframe: isKeyframe)
        }
    }

    func start() {
        netQueue.async {
            guard self.listener == nil else { return }
            self.startListenerLocked()
            self.startInfoTimerLocked()
        }
        refreshLocalIPs()
    }

    func stop() {
        netQueue.async {
            self.infoTimer?.cancel()
            self.infoTimer = nil
            self.connection?.cancel()
            self.connection = nil
            self.listener?.cancel()
            self.listener = nil
            self.encoder.stop()
            self.setConnectedFlag(false)
            DispatchQueue.main.async {
                self.isListening = false
                self.isConnected = false
                self.clientEndpoint = ""
            }
        }
    }

    func refreshLocalIPs() {
        var result: [String] = []
        var ifaddr: UnsafeMutablePointer<ifaddrs>?
        if getifaddrs(&ifaddr) == 0, let first = ifaddr {
            var ptr: UnsafeMutablePointer<ifaddrs>? = first
            while let cur = ptr {
                let flags = Int32(cur.pointee.ifa_flags)
                let addr = cur.pointee.ifa_addr
                if (flags & (IFF_UP | IFF_RUNNING | IFF_LOOPBACK)) == (IFF_UP | IFF_RUNNING),
                   let addr, addr.pointee.sa_family == UInt8(AF_INET) {
                    let name = String(cString: cur.pointee.ifa_name)
                    if name.hasPrefix("en") || name.hasPrefix("bridge") {
                        var host = [CChar](repeating: 0, count: Int(NI_MAXHOST))
                        if getnameinfo(addr, socklen_t(addr.pointee.sa_len), &host, socklen_t(host.count), nil, 0, NI_NUMERICHOST) == 0 {
                            result.append(String(cString: host))
                        }
                    }
                }
                ptr = cur.pointee.ifa_next
            }
            freeifaddrs(ifaddr)
        }
        DispatchQueue.main.async {
            self.localIPs = result
        }
    }

    private func startListenerLocked() {
        let tcpOpts = NWProtocolTCP.Options()
        tcpOpts.noDelay = true
        tcpOpts.enableKeepalive = true
        tcpOpts.keepaliveIdle = 5
        tcpOpts.keepaliveInterval = 2

        let params = NWParameters(tls: nil, tcp: tcpOpts)
        params.allowLocalEndpointReuse = true

        guard let port = NWEndpoint.Port(rawValue: TchProtocol.port),
              let newListener = try? NWListener(using: params, on: port) else {
            return
        }

        newListener.service = NWListener.Service(name: UIDevice.current.name, type: TchProtocol.bonjourType)

        newListener.stateUpdateHandler = { [weak self] state in
            DispatchQueue.main.async {
                self?.isListening = (state == .ready)
            }
        }

        newListener.newConnectionHandler = { [weak self] newConn in
            self?.netQueue.async {
                self?.acceptConnectionLocked(newConn)
            }
        }

        newListener.start(queue: netQueue)
        self.listener = newListener
    }

    private func acceptConnectionLocked(_ newConn: NWConnection) {
        connection?.cancel()
        recvBuffer.removeAll(keepingCapacity: true)
        inFlightFrames = 0
        connection = newConn

        newConn.stateUpdateHandler = { [weak self] state in
            guard let self else { return }
            switch state {
            case .ready:
                let epDesc = "\(newConn.endpoint)"
                self.setConnectedFlag(true)
                DispatchQueue.main.async {
                    self.isConnected = true
                    self.clientEndpoint = epDesc
                }
                self.netQueue.async {
                    self.encoder.configure(
                        codec: self.activeCodec,
                        width: Int32(self.currentWidth),
                        height: Int32(self.currentHeight),
                        fps: Int32(self.currentFps),
                        bitrateKbps: self.activeBitrateKbps
                    )
                    self.sendVideoConfigLocked()
                    self.sendDeviceInfoLocked()
                    self.encoder.requestKeyframe()
                    self.receiveLoopLocked(conn: newConn)
                }
            case .failed, .cancelled:
                self.netQueue.async {
                    if self.connection === newConn {
                        self.connection = nil
                        self.setConnectedFlag(false)
                        DispatchQueue.main.async {
                            self.isConnected = false
                            self.clientEndpoint = ""
                        }
                    }
                }
            default:
                break
            }
        }

        newConn.start(queue: netQueue)
    }

    private func startInfoTimerLocked() {
        let t = DispatchSource.makeTimerSource(queue: netQueue)
        t.schedule(deadline: .now() + 3.0, repeating: 3.0)
        t.setEventHandler { [weak self] in
            self?.sendDeviceInfoLocked()
        }
        t.resume()
        infoTimer = t
    }

    private func receiveLoopLocked(conn: NWConnection) {
        conn.receive(minimumIncompleteLength: 1, maximumLength: 65536) { [weak self] content, _, isComplete, error in
            guard let self else { return }
            if let content, !content.isEmpty {
                self.recvBuffer.append(content)
                self.processRecvBufferLocked()
            }
            if isComplete || error != nil {
                if self.connection === conn {
                    conn.cancel()
                    self.connection = nil
                    self.setConnectedFlag(false)
                    DispatchQueue.main.async {
                        self.isConnected = false
                        self.clientEndpoint = ""
                    }
                }
                return
            }
            self.receiveLoopLocked(conn: conn)
        }
    }

    private func processRecvBufferLocked() {
        while recvBuffer.count >= TchProtocol.headerSize {
            guard let hdr = TchProtocol.parseHeader(recvBuffer) else {
                // Re-sync if malformed
                recvBuffer.removeFirst()
                continue
            }
            let totalSize = TchProtocol.headerSize + Int(hdr.payloadSize)
            guard recvBuffer.count >= totalSize else { break }

            let payload = recvBuffer.subdata(in: TchProtocol.headerSize..<totalSize)
            recvBuffer.removeFirst(totalSize)
            handlePacketLocked(type: hdr.type, payload: payload)
        }
    }

    private func handlePacketLocked(type: TchProtocol.PacketType, payload: Data) {
        switch type {
        case .ping:
            guard payload.count >= 8 else { return }
            let pkt = TchProtocol.makePacket(type: .pong, seq: nextSeqLocked(), payload: payload.prefix(8))
            connection?.send(content: pkt, completion: .contentProcessed { _ in })

        case .cmdSetConfig:
            guard let cfg = TchProtocol.parseSetConfig(payload) else { return }
            let clampedBitrate = max(1_000, min(100_000, cfg.bitrateKbps))
            self.activeCodec = cfg.codec
            self.activeBitrateKbps = clampedBitrate
            DispatchQueue.main.async {
                self.codec = cfg.codec
                self.bitrateKbps = clampedBitrate
            }
            self.capture.setConfig(preset: cfg.resPreset, fps: Int32(cfg.fps), lens: cfg.lens)

        case .cmdControl:
            guard let ctrl = TchProtocol.parseControl(payload) else { return }
            self.capture.applyControl(
                torch: ctrl.torch,
                mirror: ctrl.mirror,
                orientation: ctrl.orientation,
                autoFocusTrigger: ctrl.autoFocusTrigger,
                zoom: ctrl.zoomFactor
            )

        default:
            break
        }
    }

    private func sendVideoFrame(annexB: Data, ptsUs: UInt64, isKeyframe: Bool) {
        netQueue.async {
            guard let conn = self.connection, conn.state == .ready else { return }

            // Drop non-keyframes if network is backed up to prevent latency buildup
            if self.inFlightFrames >= 3 && !isKeyframe {
                self.encoder.requestKeyframe()
                return
            }
            if self.inFlightFrames >= 5 {
                return
            }

            var payload = Data(capacity: 8 + annexB.count)
            var lePts = ptsUs.littleEndian
            withUnsafeBytes(of: &lePts) { payload.append(contentsOf: $0) }
            payload.append(annexB)

            let flags: UInt16 = isKeyframe ? 1 : 0
            let pkt = TchProtocol.makePacket(type: .videoFrame, flags: flags, seq: self.nextSeqLocked(), payload: payload)

            self.inFlightFrames += 1
            conn.send(content: pkt, completion: .contentProcessed { [weak self] _ in
                self?.netQueue.async {
                    self?.inFlightFrames = max(0, (self?.inFlightFrames ?? 1) - 1)
                }
            })
        }
    }

    private func sendVideoConfigLocked() {
        guard let conn = connection, conn.state == .ready else { return }
        let payload = TchProtocol.makeVideoConfigPayload(
            codec: activeCodec,
            width: currentWidth,
            height: currentHeight,
            fps: currentFps,
            lens: currentLens
        )
        let pkt = TchProtocol.makePacket(type: .videoConfig, seq: nextSeqLocked(), payload: payload)
        conn.send(content: pkt, completion: .contentProcessed { _ in })
    }

    private func sendDeviceInfoLocked() {
        guard let conn = connection, conn.state == .ready else { return }
        let batteryLevel = UIDevice.current.batteryLevel
        let batteryPct: UInt8 = batteryLevel >= 0 ? UInt8(min(100, max(0, Int(batteryLevel * 100)))) : 100
        let thermal: UInt8
        switch ProcessInfo.processInfo.thermalState {
        case .nominal:  thermal = 0
        case .fair:     thermal = 1
        case .serious:  thermal = 2
        case .critical: thermal = 3
        @unknown default: thermal = 0
        }
        let payload = TchProtocol.makeDeviceInfoPayload(
            lensMask: capture.lensBitmask(),
            batteryPct: batteryPct,
            thermalState: thermal,
            name: UIDevice.current.name
        )
        let pkt = TchProtocol.makePacket(type: .deviceInfo, seq: nextSeqLocked(), payload: payload)
        conn.send(content: pkt, completion: .contentProcessed { _ in })
    }

    private func nextSeqLocked() -> UInt32 {
        seqCounter &+= 1
        return seqCounter
    }
}
