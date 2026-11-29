#pragma once

#include "../../shared/protocol.h"
#include "vcam_writer.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

struct AVCodecContext;
struct AVBufferRef;
struct AVFrame;
struct AVPacket;
struct SwsContext;

namespace tch {

class VideoDecoder {
public:
    using PreviewCallback = std::function<void(const uint8_t* bgra, int width, int height, int strideBytes)>;

    VideoDecoder();
    ~VideoDecoder();

    void setVcamWriter(VcamWriter* writer) { vcam_ = writer; }
    void setPreviewCallback(PreviewCallback cb) {
        std::lock_guard<std::mutex> lock(cbMu_);
        previewCb_ = std::move(cb);
    }

    bool configure(VideoCodec codec, int width, int height, int fps);
    void decodeFrame(const uint8_t* annexB, size_t size, uint64_t ptsUs, bool isKeyframe);
    void reset();

    bool isHardwareAccelerated() const { return usingHw_.load(std::memory_order_relaxed); }
    int width() const { return width_.load(std::memory_order_relaxed); }
    int height() const { return height_.load(std::memory_order_relaxed); }

private:
    bool initDecoder(VideoCodec codec);
    void freeDecoder();
    void outputDecodedFrame(AVFrame* frame, uint64_t ptsUs);

    VcamWriter* vcam_ = nullptr;
    std::mutex cbMu_;
    PreviewCallback previewCb_;

    std::mutex decodeMu_;
    AVCodecContext* ctx_ = nullptr;
    AVBufferRef* hwDevCtx_ = nullptr;
    AVFrame* hwFrame_ = nullptr;
    AVFrame* swFrame_ = nullptr;
    AVPacket* pkt_ = nullptr;
    SwsContext* swsYuy2_ = nullptr;
    SwsContext* swsBgra_ = nullptr;

    std::vector<uint8_t> yuy2Buf_;
    std::vector<uint8_t> bgraBuf_;

    VideoCodec codec_ = VideoCodec::H264;
    std::atomic<int> width_{0};
    std::atomic<int> height_{0};
    int fps_ = 60;
    std::atomic<bool> usingHw_{false};
    int swsSrcW_ = 0;
    int swsSrcH_ = 0;
    int swsSrcFmt_ = -1;
};

} // namespace tch
