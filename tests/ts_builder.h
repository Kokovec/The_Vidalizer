#pragma once
// Helpers that build synthetic MPEG-TS streams for tests.

#include "core/crc32.h"
#include "core/types.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace vid::test {

using core::Pid;
using Packet = std::array<std::uint8_t, 188>;
using Bytes = std::vector<std::uint8_t>;

inline Pid pidOf(const Packet& p) { return static_cast<Pid>(((p[1] & 0x1F) << 8) | p[2]); }
inline std::uint8_t ccOf(const Packet& p) { return p[3] & 0x0F; }
inline void setCc(Packet& p, std::uint8_t cc) { p[3] = static_cast<std::uint8_t>((p[3] & 0xF0) | (cc & 0x0F)); }

struct PacketOptions {
    bool pusi = false;
    std::optional<std::uint64_t> pcr;
    bool discontinuity = false;
    std::uint8_t scrambling = 0;
};

// Builds one packet. The payload (<= 184 bytes, <= 176 with a PCR) is padded with
// adaptation-field stuffing.
inline Packet makePacket(Pid pid, std::uint8_t cc, const Bytes& payload, const PacketOptions& o = {})
{
    Packet p{};
    p.fill(0xFF);
    const bool needAf = o.pcr || o.discontinuity || payload.size() < 184;
    const std::uint8_t afc = payload.empty() ? 0x2 : (needAf ? 0x3 : 0x1);
    p[0] = 0x47;
    p[1] = static_cast<std::uint8_t>((o.pusi ? 0x40 : 0) | ((pid >> 8) & 0x1F));
    p[2] = static_cast<std::uint8_t>(pid & 0xFF);
    p[3] = static_cast<std::uint8_t>((o.scrambling << 6) | (afc << 4) | (cc & 0x0F));

    std::size_t pos = 4;
    if (needAf) {
        const std::size_t afLen = 184 - payload.size() - 1;
        assert(afLen >= (o.pcr ? 7u : (o.discontinuity ? 1u : 0u)));
        p[4] = static_cast<std::uint8_t>(afLen);
        if (afLen > 0) {
            p[5] = static_cast<std::uint8_t>((o.discontinuity ? 0x80 : 0) | (o.pcr ? 0x10 : 0));
            if (o.pcr) {
                const std::uint64_t base = *o.pcr / 300, ext = *o.pcr % 300;
                p[6] = static_cast<std::uint8_t>(base >> 25);
                p[7] = static_cast<std::uint8_t>(base >> 17);
                p[8] = static_cast<std::uint8_t>(base >> 9);
                p[9] = static_cast<std::uint8_t>(base >> 1);
                p[10] = static_cast<std::uint8_t>(((base & 1) << 7) | 0x7E | (ext >> 8));
                p[11] = static_cast<std::uint8_t>(ext & 0xFF);
            }
        }
        pos = 5 + afLen;
    }
    std::copy(payload.begin(), payload.end(), p.begin() + static_cast<std::ptrdiff_t>(pos));
    return p;
}

// Appends the CRC and fixes up section_length. `body` starts at table_id and has
// placeholder length bytes.
inline Bytes finishSection(Bytes s)
{
    const std::size_t len = s.size() - 3 + 4;
    s[1] = static_cast<std::uint8_t>((s[1] & 0xF0) | ((len >> 8) & 0x0F));
    s[2] = static_cast<std::uint8_t>(len & 0xFF);
    const std::uint32_t crc = core::crc32Mpeg2(s);
    for (int shift = 24; shift >= 0; shift -= 8) s.push_back(static_cast<std::uint8_t>(crc >> shift));
    return s;
}

inline Bytes makePat(std::uint16_t tsid, std::uint8_t version,
                     const std::vector<std::pair<std::uint16_t, Pid>>& programs, std::uint8_t tableId = 0x00)
{
    Bytes s{tableId, 0xB0, 0x00, static_cast<std::uint8_t>(tsid >> 8), static_cast<std::uint8_t>(tsid),
            static_cast<std::uint8_t>(0xC1 | (version << 1)), 0x00, 0x00};
    for (auto [num, pid] : programs) {
        s.push_back(static_cast<std::uint8_t>(num >> 8));
        s.push_back(static_cast<std::uint8_t>(num));
        s.push_back(static_cast<std::uint8_t>(0xE0 | (pid >> 8)));
        s.push_back(static_cast<std::uint8_t>(pid));
    }
    return finishSection(std::move(s));
}

inline Bytes makePmt(std::uint16_t program, std::uint8_t version, Pid pcrPid,
                     const std::vector<std::pair<std::uint8_t, Pid>>& streams)
{
    Bytes s{0x02, 0xB0, 0x00, static_cast<std::uint8_t>(program >> 8), static_cast<std::uint8_t>(program),
            static_cast<std::uint8_t>(0xC1 | (version << 1)), 0x00, 0x00,
            static_cast<std::uint8_t>(0xE0 | (pcrPid >> 8)), static_cast<std::uint8_t>(pcrPid), 0xF0, 0x00};
    for (auto [type, pid] : streams) {
        s.push_back(type);
        s.push_back(static_cast<std::uint8_t>(0xE0 | (pid >> 8)));
        s.push_back(static_cast<std::uint8_t>(pid));
        s.push_back(0xF0);
        s.push_back(0x00);
    }
    return finishSection(std::move(s));
}

// DVB SI (EN 300 468), minimal but valid, for Priority 3.
inline Bytes makeNit(std::uint16_t networkId)
{
    return finishSection({0x40, 0xF0, 0x00, static_cast<std::uint8_t>(networkId >> 8), static_cast<std::uint8_t>(networkId),
                          0xC1, 0x00, 0x00, 0xF0, 0x00, 0xF0, 0x00});
}
inline Bytes makeSdt(std::uint16_t tsid, std::uint16_t onid, const std::vector<std::uint16_t>& services,
                     std::uint8_t tableId = 0x42, bool eitPf = true)
{
    Bytes s{tableId, 0xF0, 0x00, static_cast<std::uint8_t>(tsid >> 8), static_cast<std::uint8_t>(tsid), 0xC1, 0x00, 0x00,
            static_cast<std::uint8_t>(onid >> 8), static_cast<std::uint8_t>(onid), 0xFF};
    for (std::uint16_t sid : services) {
        // service_descriptor: digital TV, provider "Vidalizer", name "Service <sid>".
        const std::string provider = "Vidalizer", name = "Service " + std::to_string(sid);
        Bytes desc{0x48, static_cast<std::uint8_t>(3 + provider.size() + name.size()), 0x01,
                   static_cast<std::uint8_t>(provider.size())};
        desc.insert(desc.end(), provider.begin(), provider.end());
        desc.push_back(static_cast<std::uint8_t>(name.size()));
        desc.insert(desc.end(), name.begin(), name.end());
        // reserved bits, EIT_schedule_flag 0, EIT_present_following_flag
        s.insert(s.end(), {static_cast<std::uint8_t>(sid >> 8), static_cast<std::uint8_t>(sid),
                           static_cast<std::uint8_t>(eitPf ? 0xFD : 0xFC),
                           static_cast<std::uint8_t>(0x80 | (desc.size() >> 8)), static_cast<std::uint8_t>(desc.size())});
        s.insert(s.end(), desc.begin(), desc.end());
    }
    return finishSection(std::move(s));
}
// EIT present/following actual (0x4E): section 0 = present, 1 = following.
inline Bytes makeEitPf(std::uint16_t serviceId, std::uint16_t tsid, std::uint16_t onid, std::uint8_t section,
                       std::uint8_t lastSection = 1, std::uint8_t tableId = 0x4E)
{
    return finishSection({tableId, 0xF0, 0x00, static_cast<std::uint8_t>(serviceId >> 8),
                          static_cast<std::uint8_t>(serviceId), 0xC1, section, lastSection,
                          static_cast<std::uint8_t>(tsid >> 8), static_cast<std::uint8_t>(tsid),
                          static_cast<std::uint8_t>(onid >> 8), static_cast<std::uint8_t>(onid), lastSection, tableId});
}
// TDT: short section, no CRC. 2023-11-18 (MJD 60266) 12:00:00 UTC plus `seconds` (< 12 h).
inline Bytes makeTdt(int seconds = 0)
{
    auto bcd = [](int v) { return static_cast<std::uint8_t>(((v / 10) << 4) | (v % 10)); };
    const int t = 12 * 3600 + seconds;
    return {0x70, 0x70, 0x05, 0xEB, 0x6A, bcd(t / 3600), bcd((t / 60) % 60), bcd(t % 60)};
}

// Tracks continuity counters and splits sections into packets.
class Packetizer {
public:
    std::uint8_t nextCc(Pid pid) { return cc_[pid]++ & 0x0F; }

    void section(std::vector<Packet>& out, Pid pid, const Bytes& sec)
    {
        Bytes data{0x00}; // pointer_field
        data.insert(data.end(), sec.begin(), sec.end());
        for (std::size_t off = 0; off < data.size(); off += 184) {
            Bytes chunk(data.begin() + static_cast<std::ptrdiff_t>(off),
                        data.begin() + static_cast<std::ptrdiff_t>(std::min(off + 184, data.size())));
            chunk.resize(184, 0xFF); // PSI stuffing in the payload
            out.push_back(makePacket(pid, nextCc(pid), chunk, {.pusi = off == 0}));
        }
    }

private:
    std::map<Pid, std::uint8_t> cc_;
};

struct ProgramSpec {
    std::uint16_t number = 1;
    Pid pmtPid = 0x100;
    Pid pcrPid = 0x101;
    std::vector<std::pair<std::uint8_t, Pid>> streams; // stream_type, PID
};

struct StreamSpec {
    std::uint16_t tsid = 1;
    std::vector<ProgramSpec> programs;
    int durationMs = 3000;
    int patIntervalMs = 100;
    int pmtIntervalMs = 100;
    // DVB SI for Priority 3: NIT, SDT and EIT p/f (both sections) every second, a TDT
    // every 5 s. Off: a plain stream with only PSI.
    bool dvbSi = true;
    int siIntervalMs = 1000;
    int tdtIntervalMs = 5000;
    static constexpr std::uint16_t kNetworkId = 0x0001;
    static constexpr int kTickMs = 10;
    static constexpr int kPacketsPerTick = 40; // 4000 packets/s, about 6 Mbit/s
};

inline ProgramSpec defaultProgram(std::uint16_t number = 1, Pid base = 0x100)
{
    return {number, base, static_cast<Pid>(base + 1),
            {{0x1B, static_cast<Pid>(base + 1)}, {0x0F, static_cast<Pid>(base + 2)}}};
}

// A PES header with a PTS (90 kHz), padded to `size` bytes with 0xAA.
inline Bytes pesWithPts(std::uint8_t streamId, std::uint64_t pts, std::size_t size)
{
    Bytes b{0x00, 0x00, 0x01, streamId, 0x00, 0x00, 0x80, 0x80, 0x05,
            static_cast<std::uint8_t>(0x21 | ((pts >> 29) & 0x0E)), static_cast<std::uint8_t>(pts >> 22),
            static_cast<std::uint8_t>(0x01 | ((pts >> 14) & 0xFE)), static_cast<std::uint8_t>(pts >> 7),
            static_cast<std::uint8_t>(0x01 | ((pts << 1) & 0xFE))};
    b.resize(size, 0xAA);
    return b;
}

// Constant-bitrate stream: every 10 ms tick holds PSI (when due), one packet per
// elementary stream (the PCR PID's packet carries an exact PCR), then null packets.
// Every 40 ms each elementary stream's packet starts a PES with a PTS (2.5).
inline std::vector<Packet> makeStream(const StreamSpec& spec)
{
    constexpr std::uint64_t kPcrPerPacket = 27'000ull * StreamSpec::kTickMs / StreamSpec::kPacketsPerTick;
    constexpr int kPesEveryMs = 40;
    std::vector<Packet> out;
    Packetizer pk;
    const Bytes esPayload(184, 0xAA);
    const Bytes pcrPayload(176, 0xAA);

    std::vector<std::pair<std::uint16_t, Pid>> patPrograms;
    for (const auto& p : spec.programs) patPrograms.emplace_back(p.number, p.pmtPid);
    const Bytes pat = makePat(spec.tsid, 0, patPrograms);

    for (int t = 0; t < spec.durationMs; t += StreamSpec::kTickMs) {
        const std::size_t tickStart = out.size();
        if (t % spec.patIntervalMs == 0) pk.section(out, core::kPatPid, pat);
        if (t % spec.pmtIntervalMs == 0)
            for (const auto& p : spec.programs) pk.section(out, p.pmtPid, makePmt(p.number, 0, p.pcrPid, p.streams));
        if (spec.dvbSi && t % spec.siIntervalMs == 0) {
            std::vector<std::uint16_t> services;
            for (const auto& p : spec.programs) services.push_back(p.number);
            pk.section(out, 0x0010, makeNit(StreamSpec::kNetworkId));
            pk.section(out, 0x0011, makeSdt(spec.tsid, StreamSpec::kNetworkId, services));
            for (std::uint16_t sid : services) {
                pk.section(out, 0x0012, makeEitPf(sid, spec.tsid, StreamSpec::kNetworkId, 0));
                pk.section(out, 0x0012, makeEitPf(sid, spec.tsid, StreamSpec::kNetworkId, 1));
            }
        }
        if (spec.dvbSi && t % spec.tdtIntervalMs == 0) pk.section(out, 0x0014, makeTdt(t / 1000));
        const bool pesStart = t % kPesEveryMs == 0;
        const std::uint64_t pts = static_cast<std::uint64_t>(t) * 90; // 90 kHz
        for (const auto& p : spec.programs) {
            for (auto [type, pid] : p.streams) {
                const std::uint8_t streamId = (type == 0x01 || type == 0x02 || type == 0x1B || type == 0x24) ? 0xE0 : 0xC0;
                if (pid == p.pcrPid) {
                    const std::uint64_t pcr = static_cast<std::uint64_t>(out.size()) * kPcrPerPacket;
                    out.push_back(makePacket(pid, pk.nextCc(pid), pesStart ? pesWithPts(streamId, pts, 176) : pcrPayload,
                                             {.pusi = pesStart, .pcr = pcr}));
                } else {
                    out.push_back(makePacket(pid, pk.nextCc(pid), pesStart ? pesWithPts(streamId, pts, 184) : esPayload,
                                             {.pusi = pesStart}));
                }
            }
        }
        assert(out.size() - tickStart <= StreamSpec::kPacketsPerTick);
        while (out.size() - tickStart < StreamSpec::kPacketsPerTick)
            out.push_back(makePacket(core::kNullPid, 0, Bytes(184, 0xFF)));
    }
    return out;
}

inline Bytes flatten(const std::vector<Packet>& packets, std::size_t packetSize = 188)
{
    Bytes out;
    out.reserve(packets.size() * packetSize);
    for (const auto& p : packets) {
        out.insert(out.end(), p.begin(), p.end());
        out.resize(out.size() + (packetSize - 188), 0x00); // RS parity placeholder for 204
    }
    return out;
}

// Renumbers CCs of `pid` sequentially starting at packet index `from`.
inline void renumberCc(std::vector<Packet>& packets, Pid pid, std::size_t from = 0, std::uint8_t start = 0)
{
    std::uint8_t cc = start;
    for (std::size_t i = from; i < packets.size(); ++i)
        if (pidOf(packets[i]) == pid) setCc(packets[i], cc++);
}

inline std::size_t findPacket(const std::vector<Packet>& packets, Pid pid, std::size_t from = 0)
{
    for (std::size_t i = from; i < packets.size(); ++i)
        if (pidOf(packets[i]) == pid) return i;
    return packets.size();
}

} // namespace vid::test
