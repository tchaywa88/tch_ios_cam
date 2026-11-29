#pragma once

#include "../../shared/vcam_ipc.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <cstdint>

namespace tch {

class VcamWriter {
public:
    VcamWriter() = default;
    ~VcamWriter();

    bool open();
    void close();
    bool isOpen() const { return header_ != nullptr; }

    // Writes a YUY2 frame into the shared double buffer and signals listeners.
    void writeYuy2Frame(const uint8_t* data, int strideBytes, uint32_t width, uint32_t height, uint32_t fps, uint64_t ptsUs);

private:
    HANDLE hMap_ = nullptr;
    HANDLE hEvent_ = nullptr;
    VcamSharedHeader* header_ = nullptr;
};

} // namespace tch
