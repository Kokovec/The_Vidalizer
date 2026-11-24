#include "video/video_decoder.h"

#include "core/log.h"
#include "video/ffmpeg_common.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstring>
#include <format>
#include <utility>

namespace vid::video {

using core::coreLog;
using detail::errorText;
using detail::initFfmpeg;
using detail::readTimestamp;

namespace {

constexpr std::size_t kTs = core::kTsPacketSize;

AVCodecID codecId(Codec c)
{
    switch (c) {
    case Codec::Mpeg1: return AV_CODEC_ID_MPEG1VIDEO;
    case Codec::Mpeg2: return AV_CODEC_ID_MPEG2VIDEO;
    case Codec::H264: return AV_CODEC_ID_H264;
    case Codec::Hevc: return AV_CODEC_ID_HEVC;
    case Codec::None: break;
    }
    return AV_CODEC_ID_NONE;
}

std::size_t pictureBytes(const Picture& p) { return p.y.size() + p.u.size() + p.v.size(); }

constexpr std::int64_t kPtsMask = (std::int64_t{1} << 33) - 1;
// a - b for 33-bit timestamps, across the wrap.
std::int64_t ptsDiff(std::int64_t a, std::int64_t b)
{
    std::int64_t d = (a - b) & kPtsMask;
    if (d > (kPtsMask >> 1)) d -= kPtsMask + 1;
    return d;
}

// CEA-708 cc_data() triplets (cc_valid, cc_type, two bytes) from A/53 user data: which
// kinds carry anything. CEA-608 pairs of 0x80 0x80 (odd-parity nulls) are padding.
std::uint8_t captionKinds(const std::uint8_t* d, std::size_t size)
{
    std::uint8_t kinds = 0;
    for (std::size_t i = 0; i + 2 < size; i += 3) {
        if (!(d[i] & 0x04)) continue; // cc_valid
        const int type = d[i] & 0x03;
        const std::uint8_t a = d[i + 1] & 0x7F, b = d[i + 2] & 0x7F;
        if (type < 2) {
            if (a || b) kinds |= kCaptions608;
        } else if (d[i + 1] || d[i + 2]) {
            kinds |= kCaptions708;
        }
    }
    return kinds;
}

void copyPlane(std::vector<std::uint8_t>& dst, const std::uint8_t* src, int srcPitch, int width, int height)
{
    dst.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
    for (int row = 0; row < height; ++row)
        std::memcpy(dst.data() + static_cast<std::size_t>(row) * static_cast<std::size_t>(width),
                    src + static_cast<std::ptrdiff_t>(row) * srcPitch, static_cast<std::size_t>(width));
}

} // namespace

Codec codecForStreamType(std::uint8_t t)
{
    switch (t) {
    case 0x01: return Codec::Mpeg1;
    case 0x02: return Codec::Mpeg2;
    case 0x1B: return Codec::H264;
    case 0x24: return Codec::Hevc;
    default: return Codec::None;
    }
}

const char* codecName(Codec c)
{
    switch (c) {
    case Codec::None: return "none";
    case Codec::Mpeg1: return "MPEG-1 video";
    case Codec::Mpeg2: return "MPEG-2 video";
    case Codec::H264: return "H.264/AVC";
    case Codec::Hevc: return "H.265/HEVC";
    }
    return "?";
}

// ---------------------------------------------------------------------------
// FFmpeg state, owned by the decoder thread
// ---------------------------------------------------------------------------

struct VideoDecoder::Codecs {
    Codec codec = Codec::None;
    core::Pid pid = 0;
    AVCodecContext* ctx = nullptr;
    AVCodecParserContext* parser = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;
    SwsContext* sws = nullptr;
    AVFrame* converted = nullptr;

    std::vector<std::uint8_t> pes; // PES being assembled
    bool inPes = false;            // a PES start has been seen
    Picture work;                  // filled here, then queued in ready_

    // Counters (copied to stats_ with each picture).
    DecoderStats stats;
    std::chrono::steady_clock::time_point fpsStart{};
    std::uint64_t fpsFrames = 0;
    bool loggedFormat = false;
    std::optional<std::int64_t> lastPts; // of the last picture, for pictures without one
    std::int64_t frameTicks = 3600;      // 90 kHz per picture, for extrapolating

    void close()
    {
        if (parser) av_parser_close(parser);
        avcodec_free_context(&ctx);
        av_packet_free(&packet);
        av_frame_free(&frame);
        av_frame_free(&converted);
        sws_freeContext(sws);
        parser = nullptr;
        sws = nullptr;
        pes.clear();
        inPes = false;
        codec = Codec::None;
    }
    ~Codecs() { close(); }
};

VideoDecoder::VideoDecoder() : thread_(&VideoDecoder::threadMain, this) {}

VideoDecoder::~VideoDecoder()
{
    {
        std::lock_guard lock(mutex_);
        stopThread_ = true;
    }
    wake_.notify_one();
    thread_.join();
}

bool VideoDecoder::start(core::Pid pid, std::uint8_t streamType)
{
    const Codec codec = codecForStreamType(streamType);
    if (codec == Codec::None) {
        stop();
        return false;
    }
    {
        std::lock_guard lock(mutex_);
        request_ = Request{pid, codec, options_};
        clear_ = false;
        queue_.clear();
        resync_ = false;
        activePid_ = pid;
    }
    wake_.notify_one();
    return true;
}

void VideoDecoder::setOptions(const DecodeOptions& options)
{
    std::lock_guard lock(mutex_);
    options_ = options;
}

void VideoDecoder::stop()
{
    {
        std::lock_guard lock(mutex_);
        activePid_ = -1;
        request_.reset();
        clear_ = true;
        queue_.clear();
    }
    wake_.notify_one();
}

std::optional<core::Pid> VideoDecoder::pid() const
{
    const int p = activePid_.load();
    return p < 0 ? std::nullopt : std::optional<core::Pid>(static_cast<core::Pid>(p));
}

void VideoDecoder::pushPacket(std::span<const std::uint8_t> packet, core::Pid pid)
{
    if (static_cast<int>(pid) != activePid_.load(std::memory_order_relaxed) || packet.size() < kTs) return;
    bool wasEmpty = false;
    {
        std::lock_guard lock(mutex_);
        if (static_cast<int>(pid) != activePid_.load()) return; // changed meanwhile
        if (queue_.size() + kTs > kMaxQueueBytes) {
            // The decoder can't keep up (a file read faster than real time): drop the
            // backlog and resynchronise on the next PES.
            queue_.clear();
            resync_ = true;
        }
        wasEmpty = queue_.empty();
        queue_.insert(queue_.end(), packet.begin(), packet.begin() + kTs);
    }
    if (wasEmpty) wake_.notify_one();
}

void VideoDecoder::endOfStream()
{
    {
        std::lock_guard lock(mutex_);
        if (activePid_.load() < 0) return;
        drain_ = true;
    }
    wake_.notify_one();
}

void VideoDecoder::recycle(Picture&& p)
{
    if (spare_.size() < 4) spare_.push_back(std::move(p));
}

void VideoDecoder::clearReady()
{
    while (!ready_.empty()) {
        recycle(std::move(ready_.front()));
        ready_.pop_front();
    }
    readyBytes_ = 0;
}

bool VideoDecoder::takePicture(Picture& out, std::optional<std::int64_t> clock)
{
    constexpr std::int64_t kJump = 5 * 90'000; // further than this from the clock: a jump, show it
    std::lock_guard lock(pictureMutex_);
    if (ready_.empty()) return false;
    std::size_t pick = ready_.size() - 1; // without a clock: the newest
    if (clock) {
        pick = ready_.size(); // none due yet
        for (std::size_t i = 0; i < ready_.size(); ++i) {
            const auto& pts = ready_[i].pts;
            const std::int64_t ahead = pts ? ptsDiff(*pts, *clock) : 0;
            if (ahead > 0 && ahead < kJump) break; // not yet (pictures are in display order)
            pick = i;
        }
        if (pick == ready_.size()) return false;
    }
    stats_.skipped += pick;
    for (std::size_t i = 0; i < pick; ++i) {
        readyBytes_ -= pictureBytes(ready_.front());
        recycle(std::move(ready_.front()));
        ready_.pop_front();
    }
    readyBytes_ -= pictureBytes(ready_.front());
    recycle(std::move(out));
    out = std::move(ready_.front());
    ready_.pop_front();
    return true;
}

bool VideoDecoder::takeOldest(Picture& out)
{
    std::lock_guard lock(pictureMutex_);
    if (ready_.empty()) return false;
    readyBytes_ -= pictureBytes(ready_.front());
    recycle(std::move(out));
    out = std::move(ready_.front());
    ready_.pop_front();
    return true;
}

DecoderStats VideoDecoder::stats() const
{
    std::lock_guard lock(pictureMutex_);
    return stats_;
}

// ---------------------------------------------------------------------------
// Decoder thread
// ---------------------------------------------------------------------------

void VideoDecoder::threadMain()
{
    initFfmpeg();
    Codecs c;
    std::vector<std::uint8_t> batch;
    while (true) {
        std::optional<Request> request;
        bool clear = false;
        bool resync = false;
        bool drain = false;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [&] { return stopThread_ || request_ || clear_ || drain_ || !queue_.empty(); });
            if (stopThread_) break;
            request.swap(request_);
            clear = std::exchange(clear_, false);
            resync = std::exchange(resync_, false);
            drain = std::exchange(drain_, false);
            batch.clear();
            batch.swap(queue_);
        }

        if (clear) {
            c.close();
            std::lock_guard lock(pictureMutex_);
            stats_ = {};
            clearReady();
            continue;
        }
        if (request) configure(c, *request);
        if (c.codec == Codec::None) continue;
        if (resync) {
            ++c.stats.overflows;
            flush(c);
        }
        for (std::size_t i = 0; i + kTs <= batch.size(); i += kTs) processPacket(c, batch.data() + i);
        if (drain) this->drain(c);
    }
    c.close();
}

void VideoDecoder::configure(Codecs& c, const Request& r)
{
    const core::Pid pid = r.pid;
    const Codec codec = r.codec;
    c.close();
    c.stats = {};
    c.stats.codec = codec;
    c.stats.pid = pid;
    c.pid = pid;
    c.loggedFormat = false;
    c.fpsStart = std::chrono::steady_clock::now();
    c.fpsFrames = 0;
    c.lastPts.reset();
    {
        std::lock_guard lock(pictureMutex_);
        stats_ = c.stats;
        clearReady();
    }

    const AVCodec* decoder = avcodec_find_decoder(codecId(codec));
    c.ctx = decoder ? avcodec_alloc_context3(decoder) : nullptr;
    c.parser = av_parser_init(codecId(codec));
    c.packet = av_packet_alloc();
    c.frame = av_frame_alloc();
    c.converted = av_frame_alloc();
    if (!c.ctx || !c.parser || !c.packet || !c.frame || !c.converted) {
        coreLog()->error("Video: no {} decoder available", codecName(codec));
        c.stats.lastError = "decoder not available";
        c.close();
        std::lock_guard lock(pictureMutex_);
        stats_ = c.stats;
        return;
    }
    c.ctx->thread_count = r.options.threads > 0 ? r.options.threads
                                                : static_cast<int>(std::clamp(std::thread::hardware_concurrency(), 1u, 8u));
    if (r.options.skipNonReference) c.ctx->skip_frame = AVDISCARD_NONREF;
    c.ctx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
    if (const int err = avcodec_open2(c.ctx, decoder, nullptr); err < 0) {
        coreLog()->error("Video: cannot open the {} decoder: {}", codecName(codec), errorText(err));
        c.stats.lastError = errorText(err);
        c.close();
        std::lock_guard lock(pictureMutex_);
        stats_ = c.stats;
        return;
    }
    c.codec = codec;
    coreLog()->info("Video: decoding {} on PID {:#06x}", codecName(codec), pid);
}

void VideoDecoder::flush(Codecs& c)
{
    c.pes.clear();
    c.inPes = false;
    if (c.ctx) avcodec_flush_buffers(c.ctx);
}

void VideoDecoder::drain(Codecs& c)
{
    // The last PES has no successor to show it's complete (video PES usually carry
    // no length), and a clip cut at an arbitrary point ends mid-frame. Decoding it
    // would show a half picture as damaged, so it's dropped: at worst a complete
    // file loses its last picture. (A PES with a length was decoded when complete.)
    if (c.inPes && !c.pes.empty())
        coreLog()->debug("Video: end of input; dropping the last, unterminated PES ({} bytes)", c.pes.size());
    c.pes.clear();
    c.inPes = false;
    // Flush the parser (it holds the last frame), then the decoder.
    std::uint8_t* out = nullptr;
    int outSize = 0;
    av_parser_parse2(c.parser, c.ctx, &out, &outSize, nullptr, 0, AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
    if (outSize > 0) {
        c.packet->data = out;
        c.packet->size = outSize;
        c.packet->pts = c.parser->pts;
        c.packet->dts = c.parser->dts;
        if (avcodec_send_packet(c.ctx, c.packet) < 0) ++c.stats.decodeErrors;
        receiveFrames(c);
    }
    avcodec_send_packet(c.ctx, nullptr);
    receiveFrames(c);
    avcodec_flush_buffers(c.ctx); // ready for more input (a restarted stream)
}

void VideoDecoder::processPacket(Codecs& c, const std::uint8_t* p)
{
    const bool pusi = (p[1] & 0x40) != 0;
    const int afc = (p[3] >> 4) & 0x03;
    std::size_t offset = 4;
    if (afc & 0x02) offset += 1 + std::size_t{p[4]};
    if (!(afc & 0x01) || offset >= kTs) return; // no payload

    if (pusi) {
        if (c.inPes && !c.pes.empty()) processPes(c);
        c.pes.clear();
        c.inPes = true;
    }
    if (!c.inPes) return; // wait for the start of a PES
    c.pes.insert(c.pes.end(), p + offset, p + kTs);

    // A PES with a length can be decoded as soon as it's complete.
    if (c.pes.size() >= 6) {
        const std::size_t length = (std::size_t{c.pes[4]} << 8) | c.pes[5];
        if (length && c.pes.size() >= 6 + length) {
            processPes(c);
            c.pes.clear();
            c.inPes = false;
        }
    }
}

void VideoDecoder::processPes(Codecs& c)
{
    auto& d = c.pes;
    if (d.size() < 9 || d[0] != 0 || d[1] != 0 || d[2] != 1) return;
    const std::size_t length = (std::size_t{d[4]} << 8) | d[5];
    const std::uint8_t flags = d[7];
    const std::size_t headerEnd = 9 + std::size_t{d[8]};
    std::size_t end = length ? std::min(d.size(), 6 + length) : d.size();
    if (headerEnd >= end) return;

    std::optional<std::int64_t> pts, dts;
    if ((flags & 0x80) && d.size() >= 14) pts = readTimestamp(&d[9]);
    if ((flags & 0x40) && d.size() >= 19) dts = readTimestamp(&d[14]);
    ++c.stats.pesPackets;

    // Parsers read a little past the end: pad with zeros.
    const std::size_t size = end - headerEnd;
    d.resize(end + AV_INPUT_BUFFER_PADDING_SIZE);
    std::fill(d.begin() + static_cast<std::ptrdiff_t>(end), d.end(), 0);
    decode(c, d.data() + headerEnd, size, pts, dts);
}

void VideoDecoder::decode(Codecs& c, const std::uint8_t* data, std::size_t size, std::optional<std::int64_t> pts,
                          std::optional<std::int64_t> dts)
{
    std::int64_t p = pts.value_or(AV_NOPTS_VALUE);
    std::int64_t q = dts.value_or(AV_NOPTS_VALUE);
    while (size > 0) {
        std::uint8_t* out = nullptr;
        int outSize = 0;
        const int used = av_parser_parse2(c.parser, c.ctx, &out, &outSize, data, static_cast<int>(size), p, q, 0);
        if (used < 0) break;
        p = q = AV_NOPTS_VALUE; // only the first frame of the PES has them
        data += used;
        size -= static_cast<std::size_t>(used);
        if (outSize <= 0) continue;

        c.packet->data = out;
        c.packet->size = outSize;
        c.packet->pts = c.parser->pts;
        c.packet->dts = c.parser->dts;
        c.packet->flags = c.parser->key_frame == 1 ? AV_PKT_FLAG_KEY : 0;
        const int err = avcodec_send_packet(c.ctx, c.packet);
        if (err < 0 && err != AVERROR(EAGAIN)) {
            ++c.stats.decodeErrors;
            c.stats.lastError = errorText(err);
        }
        receiveFrames(c);
        if (err == AVERROR(EAGAIN)) { // output was full; it has room now
            if (avcodec_send_packet(c.ctx, c.packet) < 0) ++c.stats.decodeErrors;
            receiveFrames(c);
        }
    }
}

void VideoDecoder::receiveFrames(Codecs& c)
{
    while (avcodec_receive_frame(c.ctx, c.frame) == 0) {
        AVFrame* f = c.frame;
        Picture& pic = c.work;
        pic.width = f->width;
        pic.height = f->height;
        const AVRational sar = f->sample_aspect_ratio.num > 0 ? f->sample_aspect_ratio : AVRational{1, 1};
        pic.displayAspect = f->height > 0 ? static_cast<double>(f->width) * sar.num / (static_cast<double>(f->height) * sar.den) : 0.0;
        pic.bt709 = f->colorspace == AVCOL_SPC_BT709 ||
                    (f->colorspace == AVCOL_SPC_UNSPECIFIED && f->height >= 720); // HD default
        pic.fullRange = f->color_range == AVCOL_RANGE_JPEG || f->format == AV_PIX_FMT_YUVJ420P;
        pic.interlaced = (f->flags & AV_FRAME_FLAG_INTERLACED) != 0;
        pic.keyFrame = (f->flags & AV_FRAME_FLAG_KEY) != 0;
        pic.corrupt = (f->flags & AV_FRAME_FLAG_CORRUPT) != 0 || f->decode_error_flags != 0;
        const AVFrameSideData* cc = av_frame_get_side_data(f, AV_FRAME_DATA_A53_CC);
        pic.captions = cc ? captionKinds(cc->data, cc->size) : 0;
        // A picture without a PTS (a PES with several frames) follows the previous one.
        const std::int64_t pts = f->pts != AV_NOPTS_VALUE ? f->pts : f->best_effort_timestamp;
        if (c.ctx->framerate.num > 0 && c.ctx->framerate.den > 0)
            c.frameTicks = std::clamp<std::int64_t>(90'000LL * c.ctx->framerate.den / c.ctx->framerate.num, 900, 9000);
        if (pts != AV_NOPTS_VALUE)
            pic.pts = pts & kPtsMask;
        else if (c.lastPts)
            pic.pts = (*c.lastPts + c.frameTicks) & kPtsMask;
        else
            pic.pts.reset();
        c.lastPts = pic.pts;
        const int cw = (f->width + 1) / 2;
        const int ch = (f->height + 1) / 2;

        if (f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P) {
            copyPlane(pic.y, f->data[0], f->linesize[0], f->width, f->height);
            copyPlane(pic.u, f->data[1], f->linesize[1], cw, ch);
            copyPlane(pic.v, f->data[2], f->linesize[2], cw, ch);
        } else { // 4:2:2, 10-bit, ...: convert to 8-bit 4:2:0
            c.sws = sws_getCachedContext(c.sws, f->width, f->height, static_cast<AVPixelFormat>(f->format), f->width,
                                         f->height, AV_PIX_FMT_YUV420P, SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (!c.sws) {
                c.stats.lastError = "unsupported pixel format";
                av_frame_unref(f);
                continue;
            }
            pic.y.resize(static_cast<std::size_t>(f->width) * static_cast<std::size_t>(f->height));
            pic.u.resize(static_cast<std::size_t>(cw) * static_cast<std::size_t>(ch));
            pic.v.resize(pic.u.size());
            std::uint8_t* dst[4] = {pic.y.data(), pic.u.data(), pic.v.data(), nullptr};
            const int dstPitch[4] = {f->width, cw, cw, 0};
            sws_scale(c.sws, f->data, f->linesize, 0, f->height, dst, dstPitch);
        }

        DecoderStats& s = c.stats;
        ++s.frames;
        if (pic.keyFrame) ++s.keyFrames;
        if (pic.corrupt) ++s.corruptFrames;
        pic.number = s.frames;
        const bool formatChanged = s.width != f->width || s.height != f->height;
        s.width = f->width;
        s.height = f->height;
        s.displayAspect = pic.displayAspect;
        s.interlaced = pic.interlaced;
        if (const char* name = av_get_pix_fmt_name(static_cast<AVPixelFormat>(f->format))) s.pixelFormat = name;
        if (s.profile.empty() || formatChanged) {
            const char* profile = avcodec_profile_name(c.ctx->codec_id, c.ctx->profile);
            s.profile = profile ? profile : "";
            if (c.ctx->level > 0 && (c.codec == Codec::H264 || c.codec == Codec::Hevc)) {
                const int level = c.codec == Codec::Hevc ? c.ctx->level / 3 : c.ctx->level; // HEVC: level * 30
                s.profile += std::format("{}level {}.{}", s.profile.empty() ? "" : ", ", level / 10, level % 10);
            }
        }
        if (formatChanged || !c.loggedFormat) {
            coreLog()->info("Video: {}x{} {} {}{}", f->width, f->height, s.pixelFormat, s.profile,
                            pic.interlaced ? ", interlaced" : "");
            c.loggedFormat = true;
        }

        ++c.fpsFrames;
        const auto now = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double>(now - c.fpsStart).count();
        if (elapsed >= 1.0) {
            s.framesPerSecond = static_cast<double>(c.fpsFrames) / elapsed;
            c.fpsFrames = 0;
            c.fpsStart = now;
        }

        {
            std::lock_guard lock(pictureMutex_);
            s.skipped = stats_.skipped; // counted by takePicture() too
            readyBytes_ += pictureBytes(c.work);
            ready_.push_back(std::move(c.work));
            while (ready_.size() > 1 && (readyBytes_ > kMaxReadyBytes || ready_.size() > kMaxReadyPictures)) {
                readyBytes_ -= pictureBytes(ready_.front());
                recycle(std::move(ready_.front()));
                ready_.pop_front();
                ++s.skipped;
            }
            stats_ = s;
            c.work = {};
            if (!spare_.empty()) {
                c.work = std::move(spare_.back());
                spare_.pop_back();
            }
        }
        av_frame_unref(f);
    }
}

} // namespace vid::video
