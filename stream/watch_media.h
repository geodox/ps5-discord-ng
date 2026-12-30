#ifndef WATCH_MEDIA_H
#define WATCH_MEDIA_H

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <vector>

/* Media side of watching a stream: RTP packets in, live HLS out. Nothing here
 * talks to the network. Times are in milliseconds, PTS in 90 kHz units. */

struct video_frame {
    std::string data; /* Annex B */
    uint32_t rtp_ts;
};

/* Puts H.264 RTP payloads back in order and joins them into frames. */
class frame_assembler {
public:
    void add(uint16_t seq, uint32_t rtp_ts, bool marker, const uint8_t *payload, size_t len, uint64_t now);

    /* Next complete frame in order. Gives up on packets missing for too long,
     * which sets lost. */
    bool next(uint64_t now, video_frame &out);

    /* Missing packets to ask for again now. */
    std::vector<uint16_t> missing(uint64_t now);

    /* True once after frames were dropped, so a keyframe is needed. */
    bool take_lost();

private:
    struct packet {
        uint32_t rtp_ts;
        bool marker;
        std::string payload;
    };
    struct gap {
        uint64_t since, asked;
    };

    std::map<int64_t, packet> packets;
    std::map<int64_t, gap> gaps;
    int64_t next_seq = -1, newest = -1;
    bool lost = false;
};

/* MPEG-TS segments of about a second and the playlist for them. */
class hls_muxer {
public:
    void video(const std::string &annexb, int64_t pts);
    void audio(const std::string &adts, int64_t pts);

    /* False until enough is buffered for a player to start. */
    bool ready() const;
    std::string playlist() const;
    /* Empty when the segment is gone or not there yet. */
    std::string segment(uint32_t number) const;

private:
    struct entry {
        uint32_t number;
        double seconds;
        std::string data;
    };

    void cut(int64_t pts);
    void write_tables();
    void write_section(uint16_t pid, const std::string &section);
    void write_pes(uint16_t pid, uint8_t stream_id, const std::string &data, int64_t pts, bool with_pcr);

    std::deque<entry> done;
    std::string current;
    int64_t started = -1;
    uint32_t next_number = 0;
    std::map<uint16_t, uint8_t> counters;
};

/* Decodes the stream's Opus and encodes it to AAC without holes, because the
 * player stops when one of the two tracks runs dry. */
class audio_track {
public:
    audio_track();
    ~audio_track();
    audio_track(const audio_track &) = delete;
    audio_track &operator=(const audio_track &) = delete;

    /* Audio that belongs at pts. Writes finished AAC frames to out. */
    void add(const uint8_t *opus, size_t len, int64_t pts, hls_muxer &out);

    /* Fills up to pts with silence. */
    void fill(int64_t pts, hls_muxer &out);

private:
    void push(const int16_t *pcm, size_t frames, hls_muxer &out);

    struct OpusDecoder *decoder;
    void *encoder = nullptr;
    std::vector<int16_t> pending;
    int64_t start_pts = -1;
    int64_t pushed = 0, encoded = 0; /* samples */
};

/* Whether an Annex B frame can be decoded without earlier ones. */
bool is_keyframe(const std::string &annexb);

#endif
