#include "vcam_writer.h"

#include <algorithm>
#include <cstring>

namespace tch {

VcamWriter::~VcamWriter() {
    close();
}

bool VcamWriter::open() {
    if (header_) return true;

    DWORD high = static_cast<DWORD>((VCAM_SHM_TOTAL_BYTES >> 32) & 0xFFFFFFFF);
    DWORD low  = static_cast<DWORD>(VCAM_SHM_TOTAL_BYTES & 0xFFFFFFFF);
    hMap_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, high, low, VCAM_SHM_NAME);
    if (!hMap_) return false;

    void* ptr = MapViewOfFile(hMap_, FILE_MAP_ALL_ACCESS, 0, 0, VCAM_SHM_TOTAL_BYTES);
    if (!ptr) {
        CloseHandle(hMap_);
        hMap_ = nullptr;
        return false;
    }

    hEvent_ = CreateEventW(nullptr, FALSE, FALSE, VCAM_EVENT_NAME);

    header_ = reinterpret_cast<VcamSharedHeader*>(ptr);
    if (header_->magic != VCAM_SHM_MAGIC || header_->version != VCAM_SHM_VERSION) {
        std::memset(header_, 0, sizeof(VcamSharedHeader));
        header_->magic = VCAM_SHM_MAGIC;
        header_->version = VCAM_SHM_VERSION;
        header_->active_slot.store(0, std::memory_order_relaxed);
        header_->frame_seq.store(0, std::memory_order_relaxed);
    }
    header_->writer_pid.store(GetCurrentProcessId(), std::memory_order_release);
    return true;
}

void VcamWriter::close() {
    if (header_) {
        if (header_->writer_pid.load(std::memory_order_acquire) == GetCurrentProcessId()) {
            header_->writer_pid.store(0, std::memory_order_release);
        }
        UnmapViewOfFile(header_);
        header_ = nullptr;
    }
    if (hMap_) {
        CloseHandle(hMap_);
        hMap_ = nullptr;
    }
    if (hEvent_) {
        CloseHandle(hEvent_);
        hEvent_ = nullptr;
    }
}

void VcamWriter::writeYuy2Frame(const uint8_t* data, int strideBytes, uint32_t width, uint32_t height, uint32_t fps, uint64_t ptsUs) {
    if (!header_ && !open()) return;
    if (!data || width == 0 || height == 0) return;

    uint32_t w = (std::min)(width, VCAM_MAX_WIDTH);
    uint32_t h = (std::min)(height, VCAM_MAX_HEIGHT);
    uint32_t dstStride = w * 2;
    uint32_t dataBytes = dstStride * h;
    if (dataBytes > VCAM_MAX_SLOT_BYTES) return;

    uint32_t writeSlot = 1u - (header_->active_slot.load(std::memory_order_acquire) & 1u);
    uint8_t* dst = vcamSlotPtr(header_, writeSlot);

    if (strideBytes == static_cast<int>(dstStride)) {
        std::memcpy(dst, data, dataBytes);
    } else {
        for (uint32_t y = 0; y < h; ++y) {
            std::memcpy(dst + (size_t)y * dstStride, data + (size_t)y * strideBytes, dstStride);
        }
    }

    auto& meta = header_->slots[writeSlot];
    meta.width = w;
    meta.height = h;
    meta.fps = fps > 0 ? fps : 60;
    meta.stride_bytes = dstStride;
    meta.data_bytes = dataBytes;
    meta.format = static_cast<uint32_t>(VcamPixelFormat::YUY2);
    meta.pts_us = ptsUs;

    header_->active_slot.store(writeSlot, std::memory_order_release);
    header_->frame_seq.fetch_add(1, std::memory_order_acq_rel);

    if (hEvent_) {
        SetEvent(hEvent_);
    }
}

} // namespace tch
