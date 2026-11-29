import Foundation

enum TchProtocol {
    static let port: UInt16 = 51234
    static let bonjourType = "_tchioscam._tcp"
    static let version: UInt8 = 1
    static let maxPayloadSize: UInt32 = 16 * 1024 * 1024
    static let headerSize = 16

    enum PacketType: UInt8 {
        case videoConfig  = 0x01
        case videoFrame   = 0x02
        case cmdSetConfig = 0x10
        case cmdControl   = 0x11
        case deviceInfo   = 0x20
        case ping         = 0x30
        case pong         = 0x31
    }

    enum VideoCodec: UInt8 {
        case h264 = 1
        case hevc = 2
    }

    enum ResolutionPreset: UInt8 {
        case p720  = 0
        case p1080 = 1
        case p2160 = 2

        var dimensions: (width: Int32, height: Int32) {
            switch self {
            case .p720:  return (1280, 720)
            case .p1080: return (1920, 1080)
            case .p2160: return (3840, 2160)
            }
        }
    }

    enum CameraLens: UInt8, CaseIterable {
        case backWide      = 0
        case backUltraWide = 1
        case backTelephoto = 2
        case front         = 3

        var label: String {
            switch self {
            case .backWide:      return "1x"
            case .backUltraWide: return "0.5x"
            case .backTelephoto: return "Tele"
            case .front:         return "Front"
            }
        }
    }

    enum CamOrientation: UInt8 {
        case landscapeRight = 0
        case landscapeLeft  = 1
        case portrait       = 2
    }

    struct PacketHeader {
        let version: UInt8
        let type: PacketType
        let flags: UInt16
        let payloadSize: UInt32
        let seq: UInt32
    }

    struct CmdSetConfig {
        let codec: VideoCodec
        let resPreset: ResolutionPreset
        let fps: UInt8
        let lens: CameraLens
        let bitrateKbps: UInt32
    }

    struct CmdControl {
        let torch: Bool
        let mirror: Bool
        let orientation: CamOrientation
        let autoFocusTrigger: Bool
        let zoomFactor: Float
    }

    static func makePacket(type: PacketType, flags: UInt16 = 0, seq: UInt32, payload: Data) -> Data {
        var data = Data(capacity: headerSize + payload.count)
        data.append(contentsOf: [0x54, 0x43, 0x48, 0x43]) // "TCHC"
        data.append(version)
        data.append(type.rawValue)
        appendLE(&data, flags)
        appendLE(&data, UInt32(payload.count))
        appendLE(&data, seq)
        data.append(payload)
        return data
    }

    static func makeVideoConfigPayload(codec: VideoCodec, width: UInt16, height: UInt16, fps: UInt8, lens: CameraLens) -> Data {
        var data = Data(capacity: 8)
        data.append(codec.rawValue)
        appendLE(&data, width)
        appendLE(&data, height)
        data.append(fps)
        data.append(lens.rawValue)
        data.append(0) // reserved
        return data
    }

    static func makeDeviceInfoPayload(lensMask: UInt8, batteryPct: UInt8, thermalState: UInt8, name: String) -> Data {
        var data = Data(capacity: 68)
        data.append(lensMask)
        data.append(batteryPct)
        data.append(thermalState)
        let utf8 = Array(name.utf8.prefix(64))
        data.append(UInt8(utf8.count))
        data.append(contentsOf: utf8)
        if utf8.count < 64 {
            data.append(contentsOf: repeatElement(UInt8(0), count: 64 - utf8.count))
        }
        return data
    }

    static func parseHeader(_ data: Data) -> PacketHeader? {
        guard data.count >= headerSize else { return nil }
        let b = data.startIndex
        guard data[b] == 0x54, data[b + 1] == 0x43, data[b + 2] == 0x48, data[b + 3] == 0x43 else { return nil }
        let ver = data[b + 4]
        guard ver == version, let type = PacketType(rawValue: data[b + 5]) else { return nil }
        let flags: UInt16 = readLE(data, offset: 6)
        let size: UInt32 = readLE(data, offset: 8)
        let seq: UInt32 = readLE(data, offset: 12)
        guard size <= maxPayloadSize else { return nil }
        return PacketHeader(version: ver, type: type, flags: flags, payloadSize: size, seq: seq)
    }

    static func parseSetConfig(_ data: Data) -> CmdSetConfig? {
        guard data.count >= 8 else { return nil }
        let b = data.startIndex
        guard let codec = VideoCodec(rawValue: data[b]),
              let res = ResolutionPreset(rawValue: data[b + 1]),
              let lens = CameraLens(rawValue: data[b + 3]) else { return nil }
        let fps = data[b + 2]
        let bitrate: UInt32 = readLE(data, offset: 4)
        return CmdSetConfig(codec: codec, resPreset: res, fps: fps, lens: lens, bitrateKbps: bitrate)
    }

    static func parseControl(_ data: Data) -> CmdControl? {
        guard data.count >= 8 else { return nil }
        let b = data.startIndex
        let torch = data[b] != 0
        let mirror = data[b + 1] != 0
        let orientation = CamOrientation(rawValue: data[b + 2]) ?? .landscapeRight
        let autoFocus = data[b + 3] != 0
        let zoomBits: UInt32 = readLE(data, offset: 4)
        let zoom = Float(bitPattern: zoomBits)
        return CmdControl(torch: torch, mirror: mirror, orientation: orientation, autoFocusTrigger: autoFocus, zoomFactor: zoom)
    }

    private static func appendLE<T: FixedWidthInteger>(_ data: inout Data, _ value: T) {
        var le = value.littleEndian
        withUnsafeBytes(of: &le) { data.append(contentsOf: $0) }
    }

    private static func readLE<T: FixedWidthInteger>(_ data: Data, offset: Int) -> T {
        var value: T = 0
        let count = MemoryLayout<T>.size
        let base = data.startIndex + offset
        withUnsafeMutableBytes(of: &value) { dst in
            for i in 0..<count {
                dst[i] = data[base + i]
            }
        }
        return T(littleEndian: value)
    }
}
