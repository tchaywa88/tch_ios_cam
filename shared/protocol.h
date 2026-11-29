#pragma once

#include <cstdint>
#include <cstring>

namespace tch {

constexpr uint16_t DEFAULT_PORT = 51234;
constexpr char SERVICE_TYPE[] = "_tchioscam._tcp.";
constexpr uint8_t PROTOCOL_VERSION = 1;
constexpr uint32_t MAX_PAYLOAD_SIZE = 16 * 1024 * 1024; // 16 MB safety cap

enum class PacketType : uint8_t {
    VideoConfig   = 0x01,
    VideoFrame    = 0x02,
    CmdSetConfig  = 0x10,
    CmdControl    = 0x11,
    DeviceInfo    = 0x20,
    Ping          = 0x30,
    Pong          = 0x31,
};

enum class VideoCodec : uint8_t {
    H264 = 1,
    HEVC = 2,
};

enum class ResolutionPreset : uint8_t {
    P720  = 0,
    P1080 = 1,
    P2160 = 2, // 4K
};

enum class CameraLens : uint8_t {
    BackWide      = 0,
    BackUltraWide = 1,
    BackTelephoto = 2,
    Front         = 3,
};

enum class CamOrientation : uint8_t {
    LandscapeRight = 0,
    LandscapeLeft  = 1,
    Portrait       = 2,
};

#pragma pack(push, 1)

struct PacketHeader {
    uint8_t  magic[4];     // 'T', 'C', 'H', 'C'
    uint8_t  version;      // PROTOCOL_VERSION
    uint8_t  type;         // PacketType
    uint16_t flags;        // bit 0 = keyframe
    uint32_t payload_size; // bytes following header
    uint32_t seq;          // monotonically increasing sequence
};

struct VideoConfigPayload {
    uint8_t  codec;       // VideoCodec
    uint16_t width;
    uint16_t height;
    uint8_t  fps;
    uint8_t  active_lens; // CameraLens
    uint8_t  reserved;
};

struct VideoFramePrefix {
    uint64_t pts_us; // microsecond presentation timestamp
    // Followed by Annex-B NAL unit payload (payload_size - 8 bytes)
};

struct CmdSetConfigPayload {
    uint8_t  codec;        // VideoCodec
    uint8_t  res_preset;   // ResolutionPreset
    uint8_t  fps;          // 30 or 60
    uint8_t  lens;         // CameraLens
    uint32_t bitrate_kbps; // e.g. 25000 = 25 Mbps
};

struct CmdControlPayload {
    uint8_t torch;              // 0 or 1
    uint8_t mirror;             // 0 or 1
    uint8_t orientation;        // CamOrientation
    uint8_t auto_focus_trigger; // 1 = trigger center continuous autofocus
    float   zoom_factor;        // 1.0 .. max
};

struct DeviceInfoPayload {
    uint8_t lens_mask;     // bitmask: 1<<CameraLens
    uint8_t battery_pct;   // 0..100
    uint8_t thermal_state; // 0=nominal, 1=fair, 2=serious, 3=critical
    uint8_t name_len;
    char    name[64];
};

struct PingPongPayload {
    uint64_t timestamp_us;
};

#pragma pack(pop)

static_assert(sizeof(PacketHeader) == 16, "PacketHeader must be 16 bytes");
static_assert(sizeof(VideoConfigPayload) == 8, "VideoConfigPayload must be 8 bytes");
static_assert(sizeof(VideoFramePrefix) == 8, "VideoFramePrefix must be 8 bytes");
static_assert(sizeof(CmdSetConfigPayload) == 8, "CmdSetConfigPayload must be 8 bytes");
static_assert(sizeof(CmdControlPayload) == 8, "CmdControlPayload must be 8 bytes");
static_assert(sizeof(DeviceInfoPayload) == 68, "DeviceInfoPayload must be 68 bytes");

inline void initHeader(PacketHeader& hdr, PacketType type, uint32_t payloadSize, uint32_t seq, uint16_t flags = 0) {
    hdr.magic[0] = 'T';
    hdr.magic[1] = 'C';
    hdr.magic[2] = 'H';
    hdr.magic[3] = 'C';
    hdr.version = PROTOCOL_VERSION;
    hdr.type = static_cast<uint8_t>(type);
    hdr.flags = flags;
    hdr.payload_size = payloadSize;
    hdr.seq = seq;
}

inline bool isValidHeader(const PacketHeader& hdr) {
    return hdr.magic[0] == 'T' && hdr.magic[1] == 'C' &&
           hdr.magic[2] == 'H' && hdr.magic[3] == 'C' &&
           hdr.version == PROTOCOL_VERSION &&
           hdr.payload_size <= MAX_PAYLOAD_SIZE;
}

} // namespace tch
