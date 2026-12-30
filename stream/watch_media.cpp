#include "watch_media.h"

#include <opus/opus.h>
extern "C" {
#include <vo-aacenc/cmnMemory.h>
#include <vo-aacenc/voAAC.h>
}

#include <algorithm>
#include <cstdio>
#include <cstring>

#define GIVE_UP_MS      400
#define NACK_AFTER_MS   10
#define NACK_AGAIN_MS   60
#define MAX_WAITING     4096

#define NAL_IDR         5
#define NAL_SPS         7
#define NAL_STAP_A      24
#define NAL_FU_A        28

#define PID_PMT         0x1000
#define PID_VIDEO       0x100
#define PID_AUDIO       0x101
#define TS_PACKET       188
#define SEGMENT_PTS     72000  /* a bit less than the time between keyframes */
#define LONGEST_PTS     450000
#define LEVEL_FULL_HD   42
#define PLAYLIST_LENGTH 6
#define KEPT_SEGMENTS   12
#define START_SEGMENTS  3
#define PTS_OFFSET      126000 /* keeps the clock ahead of the pictures from going negative */
#define PCR_LEAD        45000

#define RATE            48000
#define CHANNELS        2
#define AAC_FRAME       1024
#define AAC_BITRATE     128000
#define MAX_OPUS_FRAME  5760
#define SAMPLES_TO_PTS(n) ((n) * 15 / 8)
#define PTS_TO_SAMPLES(n) ((n) * 8 / 15)
#define MAX_DRIFT       (RATE / 10)

/* ---- RTP to frames ---- */

void frame_assembler::add(uint16_t seq, uint32_t rtp_ts, bool marker, const uint8_t *payload, size_t len, uint64_t now) {
    int64_t full = newest < 0 ? seq : newest + (int16_t)(seq - (uint16_t)newest);
    if (next_seq < 0) next_seq = full;
    if (full < next_seq || len == 0) return;
    for (int64_t s = std::max(newest + 1, next_seq); s < full; s++) gaps[s] = {now, 0};
    newest = std::max(newest, full);
    gaps.erase(full);
    packets[full] = {rtp_ts, marker, std::string((const char *)payload, len)};
}

std::vector<uint16_t> frame_assembler::missing(uint64_t now) {
    std::vector<uint16_t> out;
    for (auto &g : gaps) {
        bool due = g.second.asked ? now - g.second.asked >= NACK_AGAIN_MS : now - g.second.since >= NACK_AFTER_MS;
        if (!due) continue;
        g.second.asked = now;
        out.push_back((uint16_t)g.first);
    }
    return out;
}

bool frame_assembler::take_lost() {
    bool was = lost;
    lost = false;
    return was;
}

static void append_nal(std::string &out, const char *nal, size_t len) {
    out.append("\0\0\0\1", 4);
    out.append(nal, len);
}

/* Adds one RTP payload (RFC 6184) to a frame. */
static void append_payload(std::string &out, const std::string &p) {
    uint8_t type = (uint8_t)p[0] & 0x1f;
    if (type == NAL_FU_A && p.size() > 2) {
        if ((uint8_t)p[1] & 0x80) {
            char header = (char)(((uint8_t)p[0] & 0xe0) | ((uint8_t)p[1] & 0x1f));
            append_nal(out, &header, 1);
        }
        out.append(p, 2, std::string::npos);
    } else if (type == NAL_STAP_A) {
        for (size_t at = 1; at + 2 <= p.size();) {
            size_t len = (size_t)(uint8_t)p[at] << 8 | (uint8_t)p[at + 1];
            if (at + 2 + len > p.size()) return;
            append_nal(out, &p[at + 2], len);
            at += 2 + len;
        }
    } else {
        append_nal(out, p.data(), p.size());
    }
}

bool frame_assembler::next(uint64_t now, video_frame &out) {
    if (!gaps.empty() && (now - gaps.begin()->second.since >= GIVE_UP_MS || packets.size() > MAX_WAITING)) {
        /* Skip past the frame with the hole, to after the next marker. */
        auto end = packets.upper_bound(gaps.begin()->first);
        while (end != packets.end() && !end->second.marker) ++end;
        next_seq = end != packets.end() ? end->first + 1 : newest + 1;
        packets.erase(packets.begin(), packets.lower_bound(next_seq));
        gaps.erase(gaps.begin(), gaps.lower_bound(next_seq));
        lost = true;
    }

    auto end = packets.find(next_seq);
    int64_t expect = next_seq;
    while (end != packets.end() && end->first == expect && !end->second.marker) {
        ++end;
        expect++;
    }
    if (end == packets.end() || end->first != expect) return false;

    ++end;
    out.data.clear();
    for (auto it = packets.begin(); it != end; ++it) {
        out.rtp_ts = it->second.rtp_ts;
        append_payload(out.data, it->second.payload);
    }
    next_seq = expect + 1;
    packets.erase(packets.begin(), end);
    return true;
}

/* Where the first NAL unit of this type starts, or npos. */
static size_t find_nal(const std::string &annexb, uint8_t type) {
    for (size_t at = annexb.find("\0\0\1", 0, 3); at != std::string::npos; at = annexb.find("\0\0\1", at + 3, 3)) {
        if (at + 3 < annexb.size() && ((uint8_t)annexb[at + 3] & 0x1f) == type) return at + 3;
    }
    return std::string::npos;
}

bool is_keyframe(const std::string &annexb) {
    return find_nal(annexb, NAL_IDR) != std::string::npos;
}

/* ---- HLS ---- */

static uint32_t mpeg_crc(const std::string &s) {
    uint32_t crc = 0xffffffffu;
    for (unsigned char c : s) {
        crc ^= (uint32_t)c << 24;
        for (int i = 0; i < 8; i++) crc = crc << 1 ^ (crc & 0x80000000u ? 0x04c11db7u : 0);
    }
    return crc;
}

static std::string bytes(uint64_t v, int count) {
    std::string s;
    for (int i = count - 1; i >= 0; i--) s += (char)(v >> (8 * i));
    return s;
}

void hls_muxer::write_section(uint16_t pid, const std::string &section) {
    std::string packet = bytes(0x47400010u | (uint32_t)pid << 8 | (counters[pid]++ & 15), 4) + '\0' + section +
                         bytes(mpeg_crc(section), 4);
    packet.resize(TS_PACKET, (char)0xff);
    current += packet;
}

void hls_muxer::write_tables() {
    write_section(0, bytes(0x00b00d0001c10000ull, 8) + bytes(1, 2) + bytes(0xe000 | PID_PMT, 2));
    write_section(PID_PMT, bytes(0x02b0170001c10000ull, 8) + bytes(0xe000 | PID_VIDEO, 2) + bytes(0xf000, 2) +
                               bytes(0x1b, 1) + bytes(0xe000 | PID_VIDEO, 2) + bytes(0xf000, 2) +
                               bytes(0x0f, 1) + bytes(0xe000 | PID_AUDIO, 2) + bytes(0xf000, 2));
}

void hls_muxer::write_pes(uint16_t pid, uint8_t stream_id, const std::string &data, int64_t pts, bool with_pcr) {
    uint64_t t = (uint64_t)(pts + PTS_OFFSET) & 0x1ffffffffull;
    size_t length = data.size() + 8;
    std::string pes = bytes(0x000001, 3) + (char)stream_id + bytes(length > 0xffff || with_pcr ? 0 : length, 2) + bytes(0x808005, 3) +
                      (char)(0x21 | (t >> 29 & 0x0e)) + bytes((t >> 15 & 0x7fff) << 1 | 1, 2) + bytes((t & 0x7fff) << 1 | 1, 2) + data;
    for (size_t at = 0; at < pes.size();) {
        std::string field;
        if (at == 0 && with_pcr) field = '\x10' + bytes((t - PCR_LEAD) << 15 | 0x7e00, 6);
        size_t room = TS_PACKET - 4 - (field.empty() ? 0 : field.size() + 1), left = pes.size() - at;
        if (left < room) {
            /* The adaptation field also pads the last packet. */
            if (field.empty()) {
                size_t pad = room - left - 1;
                if (pad > 0) field.assign(1, '\0');
                if (pad > 1) field.append(pad - 1, (char)0xff);
                current += bytes(0x47000030u | (at == 0 ? 0x400000u : 0) | (uint32_t)pid << 8 | (counters[pid]++ & 15), 4);
                current += (char)field.size() + field + pes.substr(at);
                return;
            }
            field.append(room - left, (char)0xff);
            room = left;
        }
        current += bytes(0x47000010u | (field.empty() ? 0 : 0x20u) | (at == 0 ? 0x400000u : 0) | (uint32_t)pid << 8 |
                             (counters[pid]++ & 15), 4);
        if (!field.empty()) current += (char)field.size() + field;
        current.append(pes, at, room);
        at += room;
    }
}

void hls_muxer::cut(int64_t pts) {
    if (started >= 0) {
        done.push_back({next_number++, (double)(pts - started) / 90000, std::move(current)});
        if (done.size() > KEPT_SEGMENTS) done.pop_front();
    }
    current.clear();
    started = pts;
    write_tables();
}

void hls_muxer::video(const std::string &annexb, int64_t pts) {
    /* The player can only start on a keyframe, so segments do too. Without
     * one for long the segment ends anyway, or it would keep growing. */
    bool keyframe = is_keyframe(annexb);
    if (started < 0 ? keyframe : pts - started >= (keyframe ? SEGMENT_PTS : LONGEST_PTS)) cut(pts);
    if (started < 0) return;

    /* Discord declares level 5.2 whatever the size, which the player's Full HD
     * decoder may refuse. */
    std::string frame = std::string("\0\0\0\1\x09\xf0", 6) + annexb;
    size_t sps = find_nal(frame, NAL_SPS);
    if (sps != std::string::npos && sps + 3 < frame.size() && (uint8_t)frame[sps + 3] > LEVEL_FULL_HD) frame[sps + 3] = LEVEL_FULL_HD;
    write_pes(PID_VIDEO, 0xe0, frame, pts, true);
}

void hls_muxer::audio(const std::string &adts, int64_t pts) {
    if (started < 0 || pts < started - SEGMENT_PTS) return;
    write_pes(PID_AUDIO, 0xc0, adts, pts, false);
}

bool hls_muxer::ready() const {
    return next_number >= START_SEGMENTS;
}

std::string hls_muxer::playlist() const {
    size_t first = done.size() > PLAYLIST_LENGTH ? done.size() - PLAYLIST_LENGTH : 0;
    double longest = 1;
    for (const entry &e : done) longest = std::max(longest, e.seconds);
    std::string out = "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:" + std::to_string((int)(longest + 0.5)) +
                      "\n#EXT-X-MEDIA-SEQUENCE:" + std::to_string(done.empty() ? 0 : done[first].number) + "\n";
    for (size_t i = first; i < done.size(); i++) {
        char line[64];
        snprintf(line, sizeof(line), "#EXTINF:%.3f,\n%u.ts\n", done[i].seconds, done[i].number);
        out += line;
    }
    return out;
}

std::string hls_muxer::segment(uint32_t number) const {
    for (const entry &e : done) {
        if (e.number == number) return e.data;
    }
    return "";
}

/* ---- Audio ---- */

static VO_AUDIO_CODECAPI g_aac;
static VO_MEM_OPERATOR g_aac_memory = {cmnMemAlloc, cmnMemFree, cmnMemSet, cmnMemCopy, cmnMemCheck, NULL, NULL};

audio_track::audio_track() {
    int err = 0;
    decoder = opus_decoder_create(RATE, CHANNELS, &err);
    VO_CODEC_INIT_USERDATA user = {VO_IMF_USERMEMOPERATOR, &g_aac_memory, 0, 0};
    AACENC_PARAM params = {RATE, AAC_BITRATE, CHANNELS, 1};
    voGetAACEncAPI(&g_aac);
    if (g_aac.Init(&encoder, VO_AUDIO_CodingAAC, &user) != VO_ERR_NONE) encoder = nullptr;
    if (encoder) g_aac.SetParam(encoder, VO_PID_AAC_ENCPARAM, &params);
}

audio_track::~audio_track() {
    if (decoder) opus_decoder_destroy(decoder);
    if (encoder) g_aac.Uninit(encoder);
}

void audio_track::push(const int16_t *pcm, size_t frames, hls_muxer &out) {
    const size_t block = AAC_FRAME * CHANNELS;
    pending.insert(pending.end(), pcm, pcm + frames * CHANNELS);
    pushed += (int64_t)frames;
    size_t used = 0;
    for (; encoder && used + block <= pending.size(); used += block) {
        uint8_t aac[2048];
        VO_CODECBUFFER in = {(VO_PBYTE)&pending[used], (VO_U32)(block * sizeof(int16_t)), 0}, coded = {aac, sizeof(aac), 0};
        VO_AUDIO_OUTPUTINFO info;
        g_aac.SetInputData(encoder, &in);
        if (g_aac.GetOutputData(encoder, &coded, &info) == VO_ERR_NONE)
            out.audio(std::string((char *)aac, coded.Length), start_pts + SAMPLES_TO_PTS(encoded));
        encoded += AAC_FRAME;
    }
    pending.erase(pending.begin(), pending.begin() + (std::ptrdiff_t)used);
}

void audio_track::fill(int64_t pts, hls_muxer &out) {
    static const int16_t silence[AAC_FRAME * CHANNELS] = {0};
    if (start_pts < 0) start_pts = pts;
    for (int64_t gap = PTS_TO_SAMPLES(pts - start_pts) - pushed; gap > 0; gap -= AAC_FRAME)
        push(silence, (size_t)std::min<int64_t>(gap, AAC_FRAME), out);
}

void audio_track::add(const uint8_t *opus, size_t len, int64_t pts, hls_muxer &out) {
    int16_t pcm[MAX_OPUS_FRAME * CHANNELS];
    if (start_pts < 0) start_pts = pts;
    if (PTS_TO_SAMPLES(pts - start_pts) - pushed > MAX_DRIFT) fill(pts, out);
    int n = decoder ? opus_decode(decoder, opus, (opus_int32)len, pcm, MAX_OPUS_FRAME, 0) : 0;
    /* Late audio is dropped, or it would push everything after it back. */
    if (n > 0 && pushed - PTS_TO_SAMPLES(pts - start_pts) < MAX_DRIFT) push(pcm, (size_t)n, out);
}
