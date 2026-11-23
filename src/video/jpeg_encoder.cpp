#include "video/jpeg_encoder.h"

#include "core/log.h"
#include "video/ffmpeg_common.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cmath>

namespace vid::video {

struct JpegEncoder::State {
    SwsContext* sws = nullptr;
    AVCodecContext* ctx = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* packet = nullptr;
    int width = 0, height = 0, quality = 0;

    ~State()
    {
        sws_freeContext(sws);
        avcodec_free_context(&ctx);
        av_frame_free(&frame);
        av_packet_free(&packet);
    }

    // (Re)opens the encoder for this output size and quality.
    bool open(int w, int h, int q)
    {
        if (ctx && w == width && h == height && q == quality) return true;
        avcodec_free_context(&ctx);
        av_frame_free(&frame);
        const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
        if (!codec) {
            core::coreLog()->warn("JPEG: FFmpeg was built without the MJPEG encoder");
            return false;
        }
        ctx = avcodec_alloc_context3(codec);
        ctx->width = w;
        ctx->height = h;
        ctx->pix_fmt = AV_PIX_FMT_YUVJ420P; // full-range 4:2:0, as JPEG viewers expect
        ctx->color_range = AVCOL_RANGE_JPEG;
        ctx->time_base = {1, 25};
        ctx->flags |= AV_CODEC_FLAG_QSCALE;
        ctx->global_quality = FF_QP2LAMBDA * q;
        if (const int r = avcodec_open2(ctx, codec, nullptr); r < 0) {
            core::coreLog()->warn("JPEG: can't open the encoder: {}", detail::errorText(r));
            avcodec_free_context(&ctx);
            return false;
        }
        frame = av_frame_alloc();
        frame->format = AV_PIX_FMT_YUVJ420P;
        frame->width = w;
        frame->height = h;
        frame->color_range = AVCOL_RANGE_JPEG;
        if (av_frame_get_buffer(frame, 0) < 0) {
            avcodec_free_context(&ctx);
            av_frame_free(&frame);
            return false;
        }
        if (!packet) packet = av_packet_alloc();
        width = w;
        height = h;
        quality = q;
        return true;
    }
};

JpegEncoder::JpegEncoder() : s_(std::make_unique<State>()) { detail::initFfmpeg(); }

JpegEncoder::~JpegEncoder() = default;

bool JpegEncoder::encode(const Picture& p, int maxWidth, int quality, std::vector<std::uint8_t>& out)
{
    out.clear();
    if (p.width <= 0 || p.height <= 0 || p.y.size() < static_cast<std::size_t>(p.width) * p.height) return false;

    // Output size: the shown shape (display aspect), no wider than maxWidth, even.
    const double aspect = p.displayAspect > 0 ? p.displayAspect : static_cast<double>(p.width) / p.height;
    int h = p.height;
    int w = static_cast<int>(std::lround(h * aspect));
    if (maxWidth > 0 && w > maxWidth) {
        w = maxWidth;
        h = static_cast<int>(std::lround(w / aspect));
    }
    w = std::max(16, w & ~1);
    h = std::max(16, h & ~1);
    if (!s_->open(w, h, std::clamp(quality, 1, 31))) return false;

    // Limited or full range, BT.601 or 709 in; full-range JPEG out.
    s_->sws = sws_getCachedContext(s_->sws, p.width, p.height, AV_PIX_FMT_YUV420P, w, h, AV_PIX_FMT_YUVJ420P,
                                   SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!s_->sws) return false;
    const int* coeffs = sws_getCoefficients(p.bt709 ? SWS_CS_ITU709 : SWS_CS_ITU601);
    sws_setColorspaceDetails(s_->sws, coeffs, p.fullRange ? 1 : 0, coeffs, 1, 0, 1 << 16, 1 << 16);

    const int cw = (p.width + 1) / 2;
    const std::uint8_t* src[4] = {p.y.data(), p.u.data(), p.v.data(), nullptr};
    const int srcPitch[4] = {p.width, cw, cw, 0};
    if (av_frame_make_writable(s_->frame) < 0) return false;
    sws_scale(s_->sws, src, srcPitch, 0, p.height, s_->frame->data, s_->frame->linesize);

    if (avcodec_send_frame(s_->ctx, s_->frame) < 0) return false;
    bool ok = false;
    while (avcodec_receive_packet(s_->ctx, s_->packet) == 0) {
        out.assign(s_->packet->data, s_->packet->data + s_->packet->size);
        av_packet_unref(s_->packet);
        ok = true;
    }
    return ok;
}

} // namespace vid::video
