#pragma once

#include <atomic>
#include <cstdint>

namespace tch {

constexpr wchar_t VCAM_SHM_NAME[]   = L"Local\\TchIosCamFrameBuffer";
constexpr wchar_t VCAM_EVENT_NAME[] = L"Local\\TchIosCamFrameReady";

constexpr uint32_t VCAM_MAX_WIDTH  = 3840;
constexpr uint32_t VCAM_MAX_HEIGHT = 2160;
// YUY2 = 2 bytes per pixel -> 3840 * 2160 * 2 = 16,588,800 bytes per slot
constexpr uint32_t VCAM_MAX_SLOT_BYTES = VCAM_MAX_WIDTH * VCAM_MAX_HEIGHT * 2;

enum class VcamPixelFormat : uint32_t {
    YUY2 = 1,
};

struct VcamSlotMeta {
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t stride_bytes;
    uint32_t data_bytes;
    uint32_t format; // VcamPixelFormat
    uint64_t pts_us;
};

struct VcamSharedHeader {
    uint32_t magic; // 'T','C','H','V' = 0x56484354
    uint32_t version;
    std::atomic<uint32_t> active_slot; // 0 or 1
    std::atomic<uint64_t> frame_seq;   // incremented after slot flip
    std::atomic<uint32_t> writer_pid;
    uint32_t reserved;
    VcamSlotMeta slots[2];
};

constexpr uint32_t VCAM_SHM_MAGIC = 0x56484354;
constexpr uint32_t VCAM_SHM_VERSION = 1;
constexpr size_t   VCAM_SHM_TOTAL_BYTES = sizeof(VcamSharedHeader) + (size_t)VCAM_MAX_SLOT_BYTES * 2;

inline uint8_t* vcamSlotPtr(VcamSharedHeader* hdr, uint32_t slotIndex) {
    uint8_t* base = reinterpret_cast<uint8_t*>(hdr) + sizeof(VcamSharedHeader);
    return base + (size_t)(slotIndex & 1) * VCAM_MAX_SLOT_BYTES;
}

} // namespace tch
