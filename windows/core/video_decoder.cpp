#include "video_decoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cstring>

namespace tch {

namespace {

enum AVPixelFormat getHwFormat(AVCodecContext*, const enum AVPixelFormat* pixFmts) {
    for (const enum AVPixelFormat* p = pixFmts; *p != AV_PIX_FMT_NONE; ++p) {
        if (*p == AV_PIX_FMT_D3D11) {
            return *p;
        }
    }
    return pixFmts[0];
}

} // namespace

VideoDecoder::VideoDecoder() {
    hwFrame_ = av_frame_alloc();
    swFrame_ = av_frame_alloc();
    pkt_ = av_packet_alloc();
}

VideoDecoder::~VideoDecoder() {
    reset();
    if (hwFrame_) av_frame_free(&hwFrame_);
    if (swFrame_) av_frame_free(&swFrame_);
    if (pkt_) av_packet_free(&pkt_);
}

bool VideoDecoder::configure(VideoCodec codec, int width, int height, int fps) {
    std::lock_guard<std::mutex> lock(decodeMu_);
    fps_ = fps > 0 ? fps : 60;
    width_.store(width, std::memory_order_relaxed);
    height_.store(height, std::memory_order_relaxed);

    if (!ctx_ || codec_ != codec) {
        codec_ = codec;
        return initDecoder(codec);
    }
    return true;
}

void VideoDecoder::reset() {
    std::lock_guard<std::mutex> lock(decodeMu_);
    freeDecoder();
}

bool VideoDecoder::initDecoder(VideoCodec codec) {
    freeDecoder();

    AVCodecID id = (codec == VideoCodec::HEVC) ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
    const AVCodec* dec = avcodec_find_decoder(id);
    if (!dec) return false;

    ctx_ = avcodec_alloc_context3(dec);
    if (!ctx_) return false;

    ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx_->flags2 |= AV_CODEC_FLAG2_FAST;
    ctx_->thread_count = 4;

    if (av_hwdevice_ctx_create(&hwDevCtx_, AV_HWDEVICE_TYPE_D3D11VA, nullptr, nullptr, 0) == 0 && hwDevCtx_) {
        ctx_->hw_device_ctx = av_buffer_ref(hwDevCtx_);
        ctx_->get_format = getHwFormat;
        usingHw_.store(true, std::memory_order_relaxed);
    } else {
        usingHw_.store(false, std::memory_order_relaxed);
    }

    if (avcodec_open2(ctx_, dec, nullptr) < 0) {
        // Retry pure software fallback if hardware open failed
        freeDecoder();
        ctx_ = avcodec_alloc_context3(dec);
        if (!ctx_) return false;
        ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
        ctx_->flags2 |= AV_CODEC_FLAG2_FAST;
        ctx_->thread_count = 4;
        usingHw_.store(false, std::memory_order_relaxed);
        if (avcodec_open2(ctx_, dec, nullptr) < 0) {
            freeDecoder();
            return false;
        }
    }
    return true;
}

void VideoDecoder::freeDecoder() {
    if (swsYuy2_) { sws_freeContext(swsYuy2_); swsYuy2_ = nullptr; }
    if (swsBgra_) { sws_freeContext(swsBgra_); swsBgra_ = nullptr; }
    swsSrcW_ = 0;
    swsSrcH_ = 0;
    swsSrcFmt_ = -1;

    if (ctx_) { avcodec_free_context(&ctx_); }
    if (hwDevCtx_) { av_buffer_unref(&hwDevCtx_); }
}

void VideoDecoder::decodeFrame(const uint8_t* annexB, size_t size, uint64_t ptsUs, bool /*isKeyframe*/) {
    if (!annexB || size == 0) return;

    std::lock_guard<std::mutex> lock(decodeMu_);
    if (!ctx_ && !initDecoder(codec_)) return;

    av_packet_unref(pkt_);
    if (av_new_packet(pkt_, static_cast<int>(size)) < 0) return;
    std::memcpy(pkt_->data, annexB, size);
    pkt_->pts = static_cast<int64_t>(ptsUs);

    int ret = avcodec_send_packet(ctx_, pkt_);
    av_packet_unref(pkt_);
    if (ret < 0) return;

    while (true) {
        av_frame_unref(hwFrame_);
        ret = avcodec_receive_frame(ctx_, hwFrame_);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF || ret < 0) {
            break;
        }

        AVFrame* frameToUse = hwFrame_;
        if (hwFrame_->format == AV_PIX_FMT_D3D11) {
            av_frame_unref(swFrame_);
            if (av_hwframe_transfer_data(swFrame_, hwFrame_, 0) < 0) {
                continue;
            }
            frameToUse = swFrame_;
        }

        outputDecodedFrame(frameToUse, ptsUs);
    }
}

void VideoDecoder::outputDecodedFrame(AVFrame* frame, uint64_t ptsUs) {
    int w = frame->width;
    int h = frame->height;
    if (w <= 0 || h <= 0) return;

    width_.store(w, std::memory_order_relaxed);
    height_.store(h, std::memory_order_relaxed);

    auto srcFmt = static_cast<AVPixelFormat>(frame->format);
    if (swsSrcW_ != w || swsSrcH_ != h || swsSrcFmt_ != frame->format) {
        if (swsYuy2_) sws_freeContext(swsYuy2_);
        if (swsBgra_) sws_freeContext(swsBgra_);

        swsYuy2_ = sws_getContext(w, h, srcFmt, w, h, AV_PIX_FMT_YUYV422, SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
        swsBgra_ = sws_getContext(w, h, srcFmt, w, h, AV_PIX_FMT_BGRA,    SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);

        swsSrcW_ = w;
        swsSrcH_ = h;
        swsSrcFmt_ = frame->format;
    }

    if (vcam_ && swsYuy2_) {
        int yuy2Stride = w * 2;
        size_t need = static_cast<size_t>(yuy2Stride) * h;
        if (yuy2Buf_.size() < need) yuy2Buf_.resize(need);

        uint8_t* dstSlice[4] = { yuy2Buf_.data(), nullptr, nullptr, nullptr };
        int dstStride[4] = { yuy2Stride, 0, 0, 0 };
        sws_scale(swsYuy2_, frame->data, frame->linesize, 0, h, dstSlice, dstStride);

        vcam_->writeYuy2Frame(yuy2Buf_.data(), yuy2Stride, static_cast<uint32_t>(w), static_cast<uint32_t>(h), static_cast<uint32_t>(fps_), ptsUs);
    }

    PreviewCallback cbCopy;
    {
        std::lock_guard<std::mutex> lock(cbMu_);
        cbCopy = previewCb_;
    }

    if (cbCopy && swsBgra_) {
        int bgraStride = w * 4;
        size_t need = static_cast<size_t>(bgraStride) * h;
        if (bgraBuf_.size() < need) bgraBuf_.resize(need);

        uint8_t* dstSlice[4] = { bgraBuf_.data(), nullptr, nullptr, nullptr };
        int dstStride[4] = { bgraStride, 0, 0, 0 };
        sws_scale(swsBgra_, frame->data, frame->linesize, 0, h, dstSlice, dstStride);

        cbCopy(bgraBuf_.data(), w, h, bgraStride);
    }
}

} // namespace tch
