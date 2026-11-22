#include "video/audio_decoder.h"

#include "core/log.h"
#include "video/ffmpeg_common.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
}

#include <algorithm>
#include <utility>

namespace vid::video {

using core::AudioCoding;
using core::coreLog;
using detail::errorText;

namespace {

constexpr std::size_t kTs = core::kTsPacketSize;
constexpr std::int64_t kPtsMask = (std::int64_t{1} << 33) - 1;

AVCodecID codecId(AudioCoding c)
{
    switch (c) {
    case AudioCoding::Mpeg: return AV_CODEC_ID_MP2; // the parser switches to MP1/MP3 if needed
    case AudioCoding::AacAdts: return AV_CODEC_ID_AAC;
    case AudioCoding::AacLatm: return AV_CODEC_ID_AAC_LATM;
    case AudioCoding::Ac3: return AV_CODEC_ID_AC3;
    case AudioCoding::Eac3: return AV_CODEC_ID_EAC3;
    default: return AV_CODEC_ID_NONE;
    }
}

// One sample of channel `ch`, frame `i`, as float.
float sampleAt(const AVFrame* f, int ch, int i, int channels)
{
    const auto fmt = static_cast<AVSampleFormat>(f->format);
    const bool planar = av_sample_fmt_is_planar(fmt);
    const std::size_t idx = planar ? static_cast<std::size_t>(i) : static_cast<std::size_t>(i) * channels + ch;
    const std::uint8_t* plane = f->extended_data[planar ? ch : 0];
    switch (av_get_packed_sample_fmt(fmt)) {
    case AV_SAMPLE_FMT_FLT: return reinterpret_cast<const float*>(plane)[idx];
    case AV_SAMPLE_FMT_DBL: return static_cast<float>(reinterpret_cast<const double*>(plane)[idx]);
    case AV_SAMPLE_FMT_S16: return reinterpret_cast<const std::int16_t*>(plane)[idx] / 32768.0f;
    case AV_SAMPLE_FMT_S32: return static_cast<float>(reinterpret_cast<const std::int32_t*>(plane)[idx] / 2147483648.0);
    case AV_SAMPLE_FMT_U8: return (plane[idx] - 128) / 128.0f;
    default: return 0.0f;
    }
}

} // namespace

struct AudioDecoder::Codecs {
    AudioCoding coding = AudioCoding::None;
    core::Pid pid = 0;
    AVCodecContext* ctx = nullptr;
    AVCodecParserContext* parser = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;

    std::vector<std::uint8_t> pes; // PES being assembled
    bool inPes = false;
    std::optional<std::int64_t> nextPts; // where the next frame starts, for frames without a PTS
    AudioStats stats;
    bool loggedFormat = false;

    void close()
    {
        if (parser) av_parser_close(parser);
        parser = nullptr;
        avcodec_free_context(&ctx);
        av_packet_free(&packet);
        av_frame_free(&frame);
        pes.clear();
        inPes = false;
        nextPts.reset();
        coding = AudioCoding::None;
    }
    ~Codecs() { close(); }
};

AudioDecoder::AudioDecoder() : thread_(&AudioDecoder::threadMain, this) {}

AudioDecoder::~AudioDecoder()
{
    {
        std::lock_guard lock(mutex_);
        stopThread_ = true;
    }
    wake_.notify_one();
    thread_.join();
}

bool AudioDecoder::canDecode(AudioCoding coding) { return codecId(coding) != AV_CODEC_ID_NONE; }

bool AudioDecoder::start(core::Pid pid, AudioCoding coding)
{
    if (!canDecode(coding)) {
        stop();
        return false;
    }
    {
        std::lock_guard lock(mutex_);
        request_ = Request{pid, coding};
        clear_ = false;
        queue_.clear();
        resync_ = false;
        activePid_ = pid;
    }
    {
        std::lock_guard lock(outMutex_);
        pending_.clear();
        pendingTicks_ = 0;
    }
    wake_.notify_one();
    return true;
}

void AudioDecoder::stop()
{
    {
        std::lock_guard lock(mutex_);
        activePid_ = -1;
        request_.reset();
        clear_ = true;
        queue_.clear();
    }
    {
        std::lock_guard lock(outMutex_);
        pending_.clear();
        pendingTicks_ = 0;
    }
    wake_.notify_one();
}

std::optional<core::Pid> AudioDecoder::pid() const
{
    const int p = activePid_.load();
    return p < 0 ? std::nullopt : std::optional<core::Pid>(static_cast<core::Pid>(p));
}

void AudioDecoder::pushPacket(std::span<const std::uint8_t> packet, core::Pid pid)
{
    if (static_cast<int>(pid) != activePid_.load(std::memory_order_relaxed) || packet.size() < kTs) return;
    bool wasEmpty = false;
    {
        std::lock_guard lock(mutex_);
        if (static_cast<int>(pid) != activePid_.load()) return;
        if (queue_.size() + kTs > kMaxQueueBytes) {
            queue_.clear();
            resync_ = true;
        }
        wasEmpty = queue_.empty();
        queue_.insert(queue_.end(), packet.begin(), packet.begin() + kTs);
    }
    if (wasEmpty) wake_.notify_one();
}

void AudioDecoder::takeChunks(std::vector<AudioChunk>& out)
{
    std::lock_guard lock(outMutex_);
    for (auto& chunk : pending_) out.push_back(std::move(chunk));
    pending_.clear();
    pendingTicks_ = 0;
}

AudioStats AudioDecoder::stats() const
{
    std::lock_guard lock(outMutex_);
    return stats_;
}

void AudioDecoder::threadMain()
{
    detail::initFfmpeg();
    Codecs c;
    std::vector<std::uint8_t> batch;
    while (true) {
        std::optional<Request> request;
        bool clear = false;
        bool resync = false;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [&] { return stopThread_ || request_ || clear_ || !queue_.empty(); });
            if (stopThread_) break;
            request.swap(request_);
            clear = std::exchange(clear_, false);
            resync = std::exchange(resync_, false);
            batch.clear();
            batch.swap(queue_);
        }
        if (clear) {
            c.close();
            std::lock_guard lock(outMutex_);
            stats_ = {};
            continue;
        }
        if (request) configure(c, request->pid, request->coding);
        if (c.coding == AudioCoding::None) continue;
        if (resync) {
            ++c.stats.overflows;
            c.pes.clear();
            c.inPes = false;
            c.nextPts.reset();
            avcodec_flush_buffers(c.ctx);
        }
        for (std::size_t i = 0; i + kTs <= batch.size(); i += kTs) processPacket(c, batch.data() + i);
    }
    c.close();
}

void AudioDecoder::configure(Codecs& c, core::Pid pid, AudioCoding coding)
{
    c.close();
    c.stats = {};
    c.stats.coding = coding;
    c.stats.pid = pid;
    c.pid = pid;
    c.loggedFormat = false;
    auto publish = [&] {
        std::lock_guard lock(outMutex_);
        stats_ = c.stats;
    };
    const AVCodec* decoder = avcodec_find_decoder(codecId(coding));
    c.ctx = decoder ? avcodec_alloc_context3(decoder) : nullptr;
    c.parser = av_parser_init(codecId(coding));
    c.packet = av_packet_alloc();
    c.frame = av_frame_alloc();
    if (!c.ctx || !c.parser || !c.packet || !c.frame) {
        coreLog()->error("Audio: no {} decoder available", core::audioCodingName(coding));
        c.stats.lastError = "decoder not available";
        c.close();
        publish();
        return;
    }
    if (const int err = avcodec_open2(c.ctx, decoder, nullptr); err < 0) {
        coreLog()->error("Audio: cannot open the {} decoder: {}", core::audioCodingName(coding), errorText(err));
        c.stats.lastError = errorText(err);
        c.close();
        publish();
        return;
    }
    c.coding = coding;
    publish();
    coreLog()->info("Audio: decoding {} on PID {:#06x}", core::audioCodingName(coding), pid);
}

void AudioDecoder::processPacket(Codecs& c, const std::uint8_t* p)
{
    const bool pusi = (p[1] & 0x40) != 0;
    const int afc = (p[3] >> 4) & 0x03;
    std::size_t offset = 4;
    if (afc & 0x02) offset += 1 + std::size_t{p[4]};
    if (!(afc & 0x01) || offset >= kTs) return;

    if (pusi) {
        if (c.inPes && !c.pes.empty()) processPes(c);
        c.pes.clear();
        c.inPes = true;
    }
    if (!c.inPes) return;
    c.pes.insert(c.pes.end(), p + offset, p + kTs);
    if (c.pes.size() >= 6) { // audio PES usually have a length: decode as soon as complete
        const std::size_t length = (std::size_t{c.pes[4]} << 8) | c.pes[5];
        if (length && c.pes.size() >= 6 + length) {
            processPes(c);
            c.pes.clear();
            c.inPes = false;
        }
    }
}

void AudioDecoder::processPes(Codecs& c)
{
    auto& d = c.pes;
    if (d.size() < 9 || d[0] != 0 || d[1] != 0 || d[2] != 1) return;
    const std::size_t length = (std::size_t{d[4]} << 8) | d[5];
    const std::size_t headerEnd = 9 + std::size_t{d[8]};
    const std::size_t end = length ? std::min(d.size(), 6 + length) : d.size();
    if (headerEnd >= end) return;
    std::optional<std::int64_t> pts;
    if ((d[7] & 0x80) && d.size() >= 14) pts = detail::readTimestamp(&d[9]);
    ++c.stats.pesPackets;
    const std::size_t size = end - headerEnd;
    d.resize(end + AV_INPUT_BUFFER_PADDING_SIZE);
    std::fill(d.begin() + static_cast<std::ptrdiff_t>(end), d.end(), 0);
    decode(c, d.data() + headerEnd, size, pts);
}

void AudioDecoder::decode(Codecs& c, const std::uint8_t* data, std::size_t size, std::optional<std::int64_t> pts)
{
    std::int64_t p = pts.value_or(AV_NOPTS_VALUE);
    while (size > 0) {
        std::uint8_t* out = nullptr;
        int outSize = 0;
        const int used = av_parser_parse2(c.parser, c.ctx, &out, &outSize, data, static_cast<int>(size), p, p, 0);
        if (used < 0) break;
        p = AV_NOPTS_VALUE; // the PES's PTS is for its first frame
        data += used;
        size -= static_cast<std::size_t>(used);
        if (outSize <= 0) continue;
        c.packet->data = out;
        c.packet->size = outSize;
        c.packet->pts = c.parser->pts;
        c.packet->dts = c.parser->pts;
        const int err = avcodec_send_packet(c.ctx, c.packet);
        if (err < 0 && err != AVERROR(EAGAIN)) {
            ++c.stats.decodeErrors;
            c.stats.lastError = errorText(err);
        }
        receiveFrames(c);
    }
}

void AudioDecoder::receiveFrames(Codecs& c)
{
    while (avcodec_receive_frame(c.ctx, c.frame) == 0) {
        AVFrame* f = c.frame;
        const int channels = f->ch_layout.nb_channels;
        if (channels <= 0 || f->sample_rate <= 0 || f->nb_samples <= 0) {
            av_frame_unref(f);
            continue;
        }
        AudioChunk chunk;
        chunk.sampleRate = f->sample_rate;
        chunk.channels = channels;
        if (f->pts != AV_NOPTS_VALUE)
            chunk.pts = f->pts & kPtsMask;
        else if (c.nextPts)
            chunk.pts = *c.nextPts;
        chunk.samples.resize(static_cast<std::size_t>(f->nb_samples) * static_cast<std::size_t>(channels));
        float* dst = chunk.samples.data();
        for (int i = 0; i < f->nb_samples; ++i)
            for (int ch = 0; ch < channels; ++ch) *dst++ = std::clamp(sampleAt(f, ch, i, channels), -1.0f, 1.0f);
        if (chunk.pts) c.nextPts = (*chunk.pts + chunk.duration()) & kPtsMask;

        AudioStats& s = c.stats;
        ++s.frames;
        const bool changed = s.sampleRate != f->sample_rate || s.channels != channels;
        s.sampleRate = f->sample_rate;
        s.channels = channels;
        s.bitrate = c.ctx->bit_rate;
        char layout[64] = {};
        av_channel_layout_describe(&f->ch_layout, layout, sizeof(layout));
        s.layout = layout;
        const char* profile = avcodec_profile_name(c.ctx->codec_id, c.ctx->profile);
        s.profile = profile ? profile : "";
        if (changed || !c.loggedFormat) {
            coreLog()->info("Audio: {} {} Hz {}{}{}", core::audioCodingName(c.coding), s.sampleRate, s.layout,
                            s.profile.empty() ? "" : " ", s.profile);
            c.loggedFormat = true;
        }
        {
            std::lock_guard lock(outMutex_);
            pendingTicks_ += chunk.duration();
            pending_.push_back(std::move(chunk));
            while (pendingTicks_ > kMaxPendingTicks && pending_.size() > 1) { // nobody is playing it
                pendingTicks_ -= pending_.front().duration();
                pending_.pop_front();
                ++s.dropped;
            }
            stats_ = s;
        }
        av_frame_unref(f);
    }
}

} // namespace vid::video
