#include "stream_audio.h"
#include "stream_chat.h"

extern "C" {
#include "stream_log.h"
#include "stream_ws.h"
}

#define DR_FLAC_IMPLEMENTATION
#define DR_MP3_IMPLEMENTATION
#define DR_WAV_IMPLEMENTATION
#include <dr_flac.h>
#include <dr_mp3.h>
#include <dr_wav.h>
#include <opus/opus.h>
#define STB_VORBIS_HEADER_ONLY
#include <stb_vorbis.c>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <pthread.h>
#include <vector>

using json = nlohmann::json;

#ifndef WEBM_PATH
#define WEBM_PATH STREAM_AUDIO_WEBM
#endif
#define MAX_FILE_BYTES (32u * 1024u * 1024u)
#define MAX_SECONDS    1800
#define OPUS_RATE      48000
#define OPUS_FRAME     960 /* 20 ms */
#define OPUS_BITRATE   128000
#define SAMPLES_PER_MS 48

static pthread_mutex_t g_convert_mtx = PTHREAD_MUTEX_INITIALIZER;

/* Opus packets and the OpusHead that describes them. */
struct opus_audio {
    std::string head;
    std::vector<std::string> packets;
};

/* ---- Ogg Opus, which voice messages use. Its packets are kept as they are. ---- */

static opus_audio read_ogg(const uint8_t *data, size_t len) {
    std::vector<std::string> packets;
    std::string packet;
    size_t pos = 0;
    while (pos + 27 <= len && memcmp(data + pos, "OggS", 4) == 0) {
        size_t segments = data[pos + 26], body = pos + 27 + segments;
        if (body > len) break;
        for (size_t i = 0; i < segments && body + data[pos + 27 + i] <= len; i++) {
            size_t n = data[pos + 27 + i];
            packet.append((const char *)data + body, n);
            body += n;
            if (n == 255) continue;
            packets.push_back(std::move(packet));
            packet.clear();
        }
        pos = body;
    }
    /* The first two packets are the head and the tags. */
    if (packets.size() < 3 || packets[0].size() < 19 || packets[0].compare(0, 8, "OpusHead") != 0) return {};
    return {packets[0], {packets.begin() + 2, packets.end()}};
}

/* ---- MP3, WAV, FLAC and Ogg Vorbis, which are encoded to Opus ---- */

/* read fills interleaved frames and returns how many, 0 at the end. */
struct audio_source {
    std::function<size_t(int16_t *out, size_t frames)> read;
    int rate = 0;
    int channels = 0;
};

static audio_source make_source(std::function<size_t(int16_t *, size_t)> read, uint32_t rate, uint32_t channels) {
    audio_source src;
    src.read = read;
    src.rate = (int)rate;
    src.channels = (int)channels;
    return src;
}

static audio_source open_mp3(const uint8_t *data, size_t len) {
    std::shared_ptr<drmp3> d(new drmp3(), [](drmp3 *p) { drmp3_uninit(p); delete p; });
    if (!drmp3_init_memory(d.get(), data, len, NULL)) return {};
    return make_source([d](int16_t *out, size_t n) { return (size_t)drmp3_read_pcm_frames_s16(d.get(), n, out); },
                       d->sampleRate, d->channels);
}

static audio_source open_wav(const uint8_t *data, size_t len) {
    std::shared_ptr<drwav> d(new drwav(), [](drwav *p) { drwav_uninit(p); delete p; });
    if (!drwav_init_memory(d.get(), data, len, NULL)) return {};
    return make_source([d](int16_t *out, size_t n) { return (size_t)drwav_read_pcm_frames_s16(d.get(), n, out); },
                       d->sampleRate, d->channels);
}

static audio_source open_flac(const uint8_t *data, size_t len) {
    std::shared_ptr<drflac> d(drflac_open_memory(data, len, NULL), [](drflac *p) { if (p) drflac_close(p); });
    if (!d) return {};
    return make_source([d](int16_t *out, size_t n) { return (size_t)drflac_read_pcm_frames_s16(d.get(), n, out); },
                       d->sampleRate, d->channels);
}

static audio_source open_vorbis(const uint8_t *data, size_t len) {
    std::shared_ptr<stb_vorbis> d(stb_vorbis_open_memory(data, (int)len, NULL, NULL), stb_vorbis_close);
    if (!d) return {};
    stb_vorbis_info info = stb_vorbis_get_info(d.get());
    int channels = info.channels;
    return make_source([d, channels](int16_t *out, size_t n) {
        return (size_t)stb_vorbis_get_samples_short_interleaved(d.get(), channels, out, (int)n * channels);
    }, info.sample_rate, (uint32_t)channels);
}

static audio_source open_audio(const uint8_t *data, size_t len) {
    if (len >= 4 && memcmp(data, "RIFF", 4) == 0) return open_wav(data, len);
    if (len >= 4 && memcmp(data, "fLaC", 4) == 0) return open_flac(data, len);
    if (len >= 4 && memcmp(data, "OggS", 4) == 0) return open_vorbis(data, len);
    return open_mp3(data, len);
}

/* Converts a source to 48 kHz stereo by linear interpolation. */
class resampler {
public:
    explicit resampler(const audio_source &source)
        : src(source), block(1024 * (size_t)source.channels), step((double)source.rate / OPUS_RATE) {}

    size_t read(int16_t *out, size_t frames) {
        for (size_t i = 0; i < frames; i++) {
            while (offset >= 1.0) {
                if (!next_frame()) return i;
                offset -= 1.0;
            }
            for (int c = 0; c < 2; c++) out[i * 2 + c] = (int16_t)(prev[c] + (cur[c] - prev[c]) * offset);
            offset += step;
        }
        return frames;
    }

private:
    bool next_frame() {
        if (block_pos == block_frames) {
            block_frames = src.read(block.data(), block.size() / (size_t)src.channels);
            block_pos = 0;
            if (block_frames == 0) return false;
        }
        const int16_t *f = &block[block_pos++ * (size_t)src.channels];
        memcpy(prev, cur, sizeof(prev));
        cur[0] = f[0];
        cur[1] = src.channels > 1 ? f[1] : f[0];
        return true;
    }

    audio_source src;
    std::vector<int16_t> block;
    size_t block_frames = 0, block_pos = 0;
    int16_t prev[2] = {0, 0}, cur[2] = {0, 0};
    double step, offset = 1.0;
};

static opus_audio encode_opus(const audio_source &source) {
    int err = 0, lookahead = 0;
    if (!source.read || source.rate <= 0 || source.channels <= 0) return {};
    std::unique_ptr<OpusEncoder, void (*)(OpusEncoder *)> enc(
        opus_encoder_create(OPUS_RATE, 2, OPUS_APPLICATION_AUDIO, &err), opus_encoder_destroy);
    if (err != OPUS_OK) return {};
    opus_encoder_ctl(enc.get(), OPUS_SET_BITRATE(OPUS_BITRATE));
    opus_encoder_ctl(enc.get(), OPUS_SET_COMPLEXITY(5));
    opus_encoder_ctl(enc.get(), OPUS_GET_LOOKAHEAD(&lookahead));

    opus_audio out;
    out.head = std::string("OpusHead\x01\x02", 10) + (char)lookahead + (char)(lookahead >> 8) +
               std::string("\x80\xbb\0\0\0\0\0", 7);
    resampler pcm(source);
    int16_t frame[OPUS_FRAME * 2];
    unsigned char packet[1500];
    while (size_t n = pcm.read(frame, OPUS_FRAME)) {
        std::fill(frame + n * 2, frame + OPUS_FRAME * 2, (int16_t)0);
        int bytes = opus_encode(enc.get(), frame, OPUS_FRAME, packet, sizeof(packet));
        if (bytes <= 0 || out.packets.size() >= MAX_SECONDS * (OPUS_RATE / OPUS_FRAME)) break;
        out.packets.emplace_back((char *)packet, (size_t)bytes);
    }
    return out;
}

/* ---- WebM ---- */

/* A black 64x64 VP9 keyframe, shown again every second. */
static const uint8_t BLACK_FRAME[] = {
    0x82, 0x49, 0x83, 0x42, 0x00, 0x03, 0xf0, 0x03, 0xf6, 0x00, 0x38, 0x24, 0x1c, 0x18, 0x4a, 0x00,
    0x00, 0x30, 0x60, 0x00, 0x00, 0x67, 0x3f, 0xff, 0xff, 0x56, 0x45, 0x64, 0xee, 0xcc, 0x00,
};

enum : uint32_t {
    EBML = 0x1A45DFA3, SEGMENT = 0x18538067, SEEK_HEAD = 0x114D9B74, SEEK = 0x4DBB, SEEK_ID = 0x53AB, SEEK_POS = 0x53AC,
    INFO = 0x1549A966, TRACKS = 0x1654AE6B, TRACK = 0xAE, CLUSTER = 0x1F43B675, TIMECODE = 0xE7, SIMPLE_BLOCK = 0xA3,
    CUES = 0x1C53BB6B, CUE = 0xBB, CUE_TIME = 0xB3, CUE_TRACK_POS = 0xB7, CUE_TRACK = 0xF7, CUE_CLUSTER = 0xF1,
};

static std::string big_endian(uint64_t v, int bytes) {
    std::string s;
    for (int i = bytes - 1; i >= 0; i--) s += (char)(v >> (8 * i));
    return s;
}

/* An element with an 8-byte size, so sizes never depend on their values. */
static std::string element(uint32_t id, const std::string &body) {
    int id_bytes = id > 0xFFFFFF ? 4 : id > 0xFFFF ? 3 : id > 0xFF ? 2 : 1;
    return big_endian(id, id_bytes) + big_endian(0x01ull << 56 | body.size(), 8) + body;
}

static std::string number(uint32_t id, uint64_t v) {
    return element(id, big_endian(v, 8));
}

static std::string real(uint32_t id, double v) {
    uint64_t bits;
    memcpy(&bits, &v, sizeof(bits));
    return number(id, bits);
}

static std::string block(int track, int ms, const std::string &data) {
    return element(SIMPLE_BLOCK, (char)(0x80 | track) + big_endian((uint16_t)ms, 2) + (char)0x80 + data);
}

static std::string make_webm(const opus_audio &audio) {
    const std::string black((const char *)BLACK_FRAME, sizeof(BLACK_FRAME));
    int channels = (uint8_t)audio.head[9];
    uint64_t skip = (uint8_t)audio.head[10] | (uint64_t)(uint8_t)audio.head[11] << 8, samples = 0;

    std::vector<std::string> clusters;
    for (const std::string &p : audio.packets) {
        uint64_t ms = samples / SAMPLES_PER_MS;
        if (ms / 1000 >= clusters.size()) clusters.push_back(number(TIMECODE, clusters.size() * 1000) + block(1, 0, black));
        clusters.back() += block(2, (int)(ms - (clusters.size() - 1) * 1000), p);
        int n = opus_packet_get_nb_samples((const unsigned char *)p.data(), (opus_int32)p.size(), OPUS_RATE);
        samples += n > 0 ? (uint64_t)n : 0;
    }
    if (samples == 0) return "";

    std::string info = element(INFO, number(0x2AD7B1, 1000000) + element(0x4D80, "dng") + element(0x5741, "dng") +
                                     real(0x4489, (double)samples / SAMPLES_PER_MS));
    std::string video = number(0xD7, 1) + number(0x73C5, 1) + number(0x83, 1) + number(0x9C, 0) + element(0x86, "V_VP9") +
                        number(0x23E383, 1000000000) + element(0xE0, number(0xB0, 64) + number(0xBA, 64));
    std::string sound = number(0xD7, 2) + number(0x73C5, 2) + number(0x83, 2) + number(0x9C, 0) + element(0x86, "A_OPUS") +
                        number(0x56AA, skip * 1000000 / SAMPLES_PER_MS) + number(0x56BB, 80000000) + element(0x63A2, audio.head) +
                        element(0xE1, number(0x9F, (uint64_t)channels) + real(0xB5, OPUS_RATE));
    std::string tracks = element(TRACKS, element(TRACK, video) + element(TRACK, sound));

    auto seek_head = [](uint64_t info_at, uint64_t tracks_at, uint64_t cues_at) {
        std::string body;
        for (const auto &s : {std::make_pair(INFO, info_at), std::make_pair(TRACKS, tracks_at), std::make_pair(CUES, cues_at)})
            body += element(SEEK, element(SEEK_ID, big_endian(s.first, 4)) + number(SEEK_POS, s.second));
        return element(SEEK_HEAD, body);
    };
    uint64_t info_at = seek_head(0, 0, 0).size(), tracks_at = info_at + info.size(), at = tracks_at + tracks.size();
    std::string media, cues;
    for (size_t i = 0; i < clusters.size(); i++) {
        cues += element(CUE, number(CUE_TIME, i * 1000) + element(CUE_TRACK_POS, number(CUE_TRACK, 1) +
                                                                                  number(CUE_CLUSTER, at + media.size())));
        media += element(CLUSTER, clusters[i]);
    }
    std::string head = element(EBML, number(0x4286, 1) + number(0x42F7, 1) + number(0x42F2, 4) + number(0x42F3, 8) +
                                     element(0x4282, "webm") + number(0x4287, 4) + number(0x4285, 2));
    return head + element(SEGMENT, seek_head(info_at, tracks_at, at + media.size()) + info + tracks + media + element(CUES, cues));
}

/* ---- Request ---- */

/* Only Discord's own file hosts are allowed. */
static bool split_url(const std::string &url, std::string &host, std::string &path) {
    static const char *const HOSTS[] = {"cdn.discordapp.com", "media.discordapp.net"};
    for (const char *h : HOSTS) {
        std::string prefix = std::string("https://") + h;
        if (url.compare(0, prefix.size() + 1, prefix + "/") != 0) continue;
        host = h;
        path = url.substr(prefix.size());
        return path.find_first_of(" \r\n") == std::string::npos;
    }
    return false;
}

static bool save_file(const std::string &data) {
    pthread_mutex_lock(&g_convert_mtx);
    FILE *f = fopen(WEBM_PATH ".tmp", "wb");
    bool ok = f && fwrite(data.data(), 1, data.size(), f) == data.size();
    if (f && fclose(f) != 0) ok = false;
    ok = ok && rename(WEBM_PATH ".tmp", WEBM_PATH) == 0;
    pthread_mutex_unlock(&g_convert_mtx);
    return ok;
}

extern "C" int stream_audio_convert(const char *request, char **out) {
    json req = json::parse(request ? request : "", nullptr, false);
    std::string host, path;
    if (!split_url(chat_str(req, "url"), host, path)) return chat_reply_error(out, 400, "This audio can't be played.");
    char *body = NULL;
    size_t len = 0;
    int status = stream_https_get(host.c_str(), path.c_str(), &body, &len, MAX_FILE_BYTES);
    std::unique_ptr<char, void (*)(void *)> owner(body, free);
    if (status != 200) return chat_reply_error(out, 502, "Can't load this audio.");

    const uint8_t *data = (const uint8_t *)body;
    opus_audio audio = read_ogg(data, len);
    if (audio.packets.empty()) audio = encode_opus(open_audio(data, len));
    std::string webm = audio.packets.empty() ? "" : make_webm(audio);
    if (webm.empty()) return chat_reply_error(out, 415, "This audio format isn't supported.");
    if (!save_file(webm)) return chat_reply_error(out, 500, "Can't save the converted audio.");
    return chat_reply(out, 200, {{"ok", true}});
}
