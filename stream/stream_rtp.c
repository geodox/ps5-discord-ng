#include "stream_rtp.h"
#include "stream_log.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <openssl/aead.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define RTP_PT_H264 103
#define RTP_PT_H264_RTX 104 /* advertised as rtx_payload_type in SELECT_PROTOCOL */
#define RTP_PT_OPUS 120
#define H264_MAX_RTP_PAYLOAD 1150

/* Retransmission (RFC 4588). The SFU relays viewers' generic NACKs; without an
 * answer every lost UDP packet corrupts the picture until the next keyframe, which
 * viewers see as a freeze of a second or more on Wi-Fi. Keep the last RTX_PACKETS
 * video packets (after DAVE, before transport encryption) and resend them on the
 * RTX SSRC. Budget per 5 s window: a quarter of the video packets sent in this
 * window or the previous one, whichever is larger (so a fresh window does not
 * start at zero), never less than RTX_MIN_BUDGET; the same packet at most once
 * per 100 ms. */
#define RTX_PACKETS 1024
#define RTX_WINDOW_MS 5000
#define RTX_MIN_GAP_MS 100
#define RTX_MIN_BUDGET 32
#define RTCP_NACK_MAX 256

/* Pacing: a 1080p keyframe is 100-400 KB (hundreds of packets) and used to leave
 * in a single burst, which Wi-Fi and home routers drop. Send video in batches of
 * PACE_BATCH packets at no more than PACE_BITS_PER_S; the schedule carries over
 * between frames so back-to-back frames never catch up in a burst. 120 Mbit/s
 * keeps a 10 Mbit/s 60 fps P-frame under 2 ms and a 300 KB keyframe near 20 ms. */
#define PACE_BATCH 8
#define PACE_BITS_PER_S 120000000LL

typedef struct {
    uint16_t len; /* 0 = empty slot */
    uint16_t seq;
    uint32_t ts;
    uint8_t marker;
    int64_t last_rtx_ms; /* -1 until first resend */
    uint8_t payload[H264_MAX_RTP_PAYLOAD + 2];
} rtx_slot_t;
/* 13.60's hardware encoder slices every macroblock row, so one 1080p frame
 * carries ~70 NAL units (SPS+PPS+68 slices) instead of a handful. Keep enough
 * slots for the whole frame: send_h264 used to stop at 32, which dropped the
 * tail of every frame (and the DAVE supplemental trailer with it), leaving the
 * viewer with undecryptable video — black picture, audio fine, PLI storm. */
#define H264_MAX_NALS 1024

struct stream_rtp {
    int fd;
    struct sockaddr_in peer;
    uint32_t video_ssrc;
    uint32_t audio_ssrc;
    uint32_t rtx_ssrc;

    uint16_t video_seq;
    uint16_t audio_seq;
    uint16_t rtx_seq;

    pthread_mutex_t tx_mtx;
    int has_key;
    EVP_AEAD_CTX aead;
    uint32_t nonce_counter;

    /* Video thread only (send_h264 and poll_rtcp both run on it). */
    int64_t pace_next_us;
    int64_t rtx_window_ms;
    uint32_t rtx_window_video, rtx_window_attempts, rtx_prev_video;
    stream_rtp_stats_t stats;
    rtx_slot_t rtx[RTX_PACKETS];
};

static int64_t mono_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static inline void put_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xff);
}
static inline void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v & 0xff);
}

stream_rtp_t *stream_rtp_open(const char *ip, uint16_t port,
                              uint32_t video_ssrc, uint32_t audio_ssrc,
                              uint32_t rtx_ssrc) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return NULL;

    int sndbuf = 2 * 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    stream_rtp_t *r = calloc(1, sizeof(*r));
    if (!r) { close(fd); return NULL; }
    r->fd = fd;
    r->video_ssrc = video_ssrc;
    r->audio_ssrc = audio_ssrc;
    r->rtx_ssrc = rtx_ssrc;
    r->peer.sin_family = AF_INET;
    r->peer.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &r->peer.sin_addr) != 1) {
        slog("[rtp] invalid SFU IP: %s\n", ip);
        close(fd);
        free(r);
        return NULL;
    }

    if (connect(fd, (struct sockaddr *)&r->peer, sizeof(r->peer)) != 0) {
        slog("[rtp] UDP connect(%s:%u) failed: errno=%d\n", ip, (unsigned)port, errno);
        close(fd);
        free(r);
        return NULL;
    }

    pthread_mutex_init(&r->tx_mtx, NULL);
    EVP_AEAD_CTX_zero(&r->aead);
    slog("[rtp] UDP ready -> %s:%u (v_ssrc=%u a_ssrc=%u rtx_ssrc=%u, pacing %lld Mbit/s, rtx cache %d)\n",
         ip, (unsigned)port, video_ssrc, audio_ssrc, rtx_ssrc,
         (long long)(PACE_BITS_PER_S / 1000000), RTX_PACKETS);
    return r;
}

void stream_rtp_close(stream_rtp_t *r) {
    if (!r) return;
    pthread_mutex_lock(&r->tx_mtx);
    if (r->has_key) {
        EVP_AEAD_CTX_cleanup(&r->aead);
        r->has_key = 0;
    }
    if (r->fd >= 0) close(r->fd);
    r->fd = -1;
    pthread_mutex_unlock(&r->tx_mtx);
    pthread_mutex_destroy(&r->tx_mtx);
    free(r);
}

int stream_rtp_ip_discovery(stream_rtp_t *r, uint32_t ssrc,
                            char out_ip[64], uint16_t *out_port) {
    if (!r || r->fd < 0) return -1;
    uint8_t req[74];
    memset(req, 0, sizeof(req));
    put_be16(req + 0, 1);   /* Type: Request */
    put_be16(req + 2, 70);  /* Length */
    put_be32(req + 4, ssrc);

    for (int attempt = 0; attempt < 3; attempt++) {
        if (send(r->fd, req, sizeof(req), 0) != (ssize_t)sizeof(req)) {
            slog("[rtp] IP discovery send failed: errno=%d\n", errno);
            return -1;
        }
        struct pollfd pfd = { .fd = r->fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 2000);
        if (pr <= 0) continue;

        uint8_t resp[128];
        ssize_t n = recv(r->fd, resp, sizeof(resp), 0);
        if (n >= 74 && resp[0] == 0 && resp[1] == 2) {
            memcpy(out_ip, resp + 8, 63);
            out_ip[63] = '\0';
            *out_port = (uint16_t)(((uint16_t)resp[72] << 8) | resp[73]);
            slog("[rtp] IP discovery -> %s:%u\n", out_ip, (unsigned)*out_port);
            return 0;
        }
    }
    slog("[rtp] IP discovery timed out\n");
    return -1;
}

int stream_rtp_set_key(stream_rtp_t *r, const uint8_t key[32]) {
    if (!r) return -1;
    pthread_mutex_lock(&r->tx_mtx);
    if (r->has_key) {
        EVP_AEAD_CTX_cleanup(&r->aead);
        r->has_key = 0;
    }
    if (!EVP_AEAD_CTX_init(&r->aead, EVP_aead_aes_256_gcm(), key, 32, 16, NULL)) {
        pthread_mutex_unlock(&r->tx_mtx);
        slog("[rtp] EVP_AEAD_CTX_init failed\n");
        return -1;
    }
    r->has_key = 1;
    r->nonce_counter = 0;
    pthread_mutex_unlock(&r->tx_mtx);
    slog("[rtp] aead_aes256_gcm_rtpsize key installed\n");
    return 0;
}

/* Seal and send one RTP packet under aead_aes256_gcm_rtpsize:
 *   [12-byte RTP header (AAD)][ciphertext + 16-byte GCM tag][4-byte BE counter]
 *   12-byte nonce = [4-byte BE counter, 0,0,0,0, 0,0,0,0]
 */
static int rtp_send_packet(stream_rtp_t *r, uint8_t pt, int marker,
                           uint16_t seq, uint32_t ts, uint32_t ssrc,
                           const uint8_t *payload, size_t plen) {
    uint8_t pkt[12 + 1400 + 16 + 4];
    if (plen > 1400) return -1;

    pkt[0] = 0x80; /* V=2, P=0, X=0, CC=0 */
    pkt[1] = (uint8_t)((marker ? 0x80 : 0x00) | (pt & 0x7f));
    put_be16(pkt + 2, seq);
    put_be32(pkt + 4, ts);
    put_be32(pkt + 8, ssrc);

    pthread_mutex_lock(&r->tx_mtx);
    if (!r->has_key || r->fd < 0) {
        pthread_mutex_unlock(&r->tx_mtx);
        return -1;
    }

    uint32_t ctr = ++r->nonce_counter;
    uint8_t nonce[12];
    memset(nonce, 0, sizeof(nonce));
    put_be32(nonce, ctr);

    size_t ct_len = 0;
    int ok = EVP_AEAD_CTX_seal(&r->aead,
                               pkt + 12, &ct_len, sizeof(pkt) - 12 - 4,
                               nonce, sizeof(nonce),
                               payload, plen,
                               pkt, 12 /* AAD = RTP header */);
    if (!ok) {
        pthread_mutex_unlock(&r->tx_mtx);
        return -1;
    }

    memcpy(pkt + 12 + ct_len, nonce, 4);
    size_t total = 12 + ct_len + 4;
    ssize_t sent = send(r->fd, pkt, total, 0);
    if (sent < 0 && (errno == ENOBUFS || errno == EAGAIN)) {
        /* Interface queue full (Wi-Fi): give it a moment and resend the same
         * sealed bytes once instead of losing the packet. */
        pthread_mutex_unlock(&r->tx_mtx);
        usleep(1000);
        pthread_mutex_lock(&r->tx_mtx);
        sent = (r->fd >= 0) ? send(r->fd, pkt, total, 0) : -1;
    }
    pthread_mutex_unlock(&r->tx_mtx);
    return (sent == (ssize_t)total) ? 0 : -1;
}

/* Video thread only. Opens the 5 s RTX budget window. */
static void rtx_window(stream_rtp_t *r, int64_t now_ms) {
    if (now_ms - r->rtx_window_ms >= RTX_WINDOW_MS) {
        /* Carry the last full window's count: without it the budget would be
         * zero until a few video packets go out in the new window. */
        r->rtx_prev_video = (now_ms - r->rtx_window_ms < 2 * RTX_WINDOW_MS) ? r->rtx_window_video : 0;
        r->rtx_window_ms = now_ms;
        r->rtx_window_video = r->rtx_window_attempts = 0;
    }
}

static uint32_t rtx_budget(const stream_rtp_t *r) {
    uint32_t v = r->rtx_window_video > r->rtx_prev_video ? r->rtx_window_video : r->rtx_prev_video;
    uint32_t b = v / 4;
    return b < RTX_MIN_BUDGET ? RTX_MIN_BUDGET : b;
}

/* Video thread only: one video packet, cached for NACKs before it is sent, so a
 * packet the socket refused can still be repaired. */
static int send_video_packet(stream_rtp_t *r, int marker, uint32_t ts,
                             const uint8_t *payload, size_t plen) {
    uint16_t seq = r->video_seq++;
    rtx_slot_t *s = &r->rtx[seq % RTX_PACKETS];
    if (plen <= sizeof(s->payload)) {
        memcpy(s->payload, payload, plen);
        s->len = (uint16_t)plen;
        s->seq = seq;
        s->ts = ts;
        s->marker = (uint8_t)(marker != 0);
        s->last_rtx_ms = -1;
    }
    rtx_window(r, mono_us() / 1000);
    r->rtx_window_video++;
    r->stats.video_packets++;
    if (rtp_send_packet(r, RTP_PT_H264, marker, seq, ts, r->video_ssrc, payload, plen) != 0) {
        r->stats.send_failures++;
        r->stats.last_errno = errno;
        return -1;
    }
    return 0;
}

/* Video thread only: before the next video packet, wait so the stream never
 * leaves faster than PACE_BITS_PER_S (checked every PACE_BATCH packets). */
static void pace(stream_rtp_t *r, int *in_batch) {
    if (++*in_batch < PACE_BATCH) return;
    *in_batch = 0;
    int64_t now = mono_us();
    if (r->pace_next_us > now) {
        usleep((useconds_t)(r->pace_next_us - now));
    } else {
        r->pace_next_us = now; /* behind or idle: never a catch-up burst */
    }
    r->pace_next_us += PACE_BATCH * (H264_MAX_RTP_PAYLOAD + 12 + 20 + 28) * 8 * 1000000LL / PACE_BITS_PER_S;
}

/* Find next Annex-B start code (00 00 01 or 00 00 00 01) starting at offset pos.
 * Returns offset of start code, or len if none found. Sets *sc_len to 3 or 4.
 */
static size_t find_start_code(const uint8_t *buf, size_t len, size_t pos, size_t *sc_len) {
    for (size_t i = pos; i + 3 <= len; i++) {
        if (buf[i] == 0 && buf[i + 1] == 0) {
            if (buf[i + 2] == 1) {
                *sc_len = 3;
                return i;
            }
            if (i + 4 <= len && buf[i + 2] == 0 && buf[i + 3] == 1) {
                *sc_len = 4;
                return i;
            }
        }
    }
    *sc_len = 0;
    return len;
}

int stream_rtp_send_h264(stream_rtp_t *r, const uint8_t *annexb, size_t len, uint32_t rtp_ts) {
    if (!r || !annexb || len == 0) return -1;

    /* Collect NAL unit slices in this frame. 13.60 sends one slice per
     * macroblock row (SPS + PPS + ~68 slices), not 1..4 NALs. */
    static const uint8_t *nal_ptr[H264_MAX_NALS];
    static size_t nal_len[H264_MAX_NALS];
    int nal_cnt = 0;

    size_t sc_len = 0;
    size_t pos = find_start_code(annexb, len, 0, &sc_len);
    if (pos == len) {
        /* Raw single NAL without start code */
        nal_ptr[0] = annexb;
        nal_len[0] = len;
        nal_cnt = 1;
    } else {
        int overflow = 0;
        while (pos < len) {
            size_t start = pos + sc_len;
            size_t next_sc_len = 0;
            size_t next = find_start_code(annexb, len, start, &next_sc_len);
            if (next > start) {
                if (nal_cnt >= H264_MAX_NALS) { overflow = 1; break; }
                nal_ptr[nal_cnt] = annexb + start;
                nal_len[nal_cnt] = next - start;
                nal_cnt++;
            }
            pos = next;
            sc_len = next_sc_len;
        }
        if (overflow) {
            /* More slices than the table holds. Send the frame as one unit:
             * every byte (including the DAVE trailer) stays in order, and the
             * receiving depacketizer reassembles it byte-for-byte. */
            nal_ptr[0] = annexb;
            nal_len[0] = len;
            nal_cnt = 1;
            slog("[rtp] H.264 frame exceeds %d NALs, sending as one unit\n",
                 H264_MAX_NALS);
        }
    }

    static int nals_logged;
    if (!nals_logged && nal_cnt > 1) {
        nals_logged = 1;
        slog("[rtp] H.264 frame carries %d NAL units\n", nal_cnt);
    }

    int pkts = 0;
    int failed = 0;
    int in_batch = PACE_BATCH - 1; /* start on a batch boundary: the frame's first packets keep the pace */
    uint8_t fua[H264_MAX_RTP_PAYLOAD + 2];

    /* A failed packet no longer abandons the rest of the frame: the viewer can
     * NACK one hole, but a missing tail (with the marker and the DAVE trailer)
     * is a lost frame and a keyframe request. */
    for (int i = 0; i < nal_cnt; i++) {
        const uint8_t *nal = nal_ptr[i];
        size_t nlen = nal_len[i];
        int is_last_nal = (i == nal_cnt - 1);
        if (nlen == 0) continue;

        if (nlen <= H264_MAX_RTP_PAYLOAD) {
            /* Single NAL Unit Packet */
            pace(r, &in_batch);
            if (send_video_packet(r, is_last_nal, rtp_ts, nal, nlen) != 0) failed = 1;
            pkts++;
        } else {
            /* RFC 6184 FU-A Fragmentation */
            uint8_t nal_hdr = nal[0];
            uint8_t fu_ind  = (uint8_t)((nal_hdr & 0xe0) | 28); /* F | NRI | Type=28 (FU-A) */
            uint8_t nal_type = nal_hdr & 0x1f;
            size_t off = 1;
            size_t rem = nlen - 1;
            int first = 1;

            while (rem > 0) {
                size_t chunk = rem > (H264_MAX_RTP_PAYLOAD - 2) ? (H264_MAX_RTP_PAYLOAD - 2) : rem;
                int last_frag = (chunk == rem);
                uint8_t fu_hdr = nal_type;
                if (first) fu_hdr |= 0x80;     /* S bit */
                if (last_frag) fu_hdr |= 0x40; /* E bit */

                fua[0] = fu_ind;
                fua[1] = fu_hdr;
                memcpy(fua + 2, nal + off, chunk);

                int marker = (is_last_nal && last_frag);
                pace(r, &in_batch);
                if (send_video_packet(r, marker, rtp_ts, fua, chunk + 2) != 0) failed = 1;
                pkts++;
                off += chunk;
                rem -= chunk;
                first = 0;
            }
        }
    }
    return failed ? -1 : pkts;
}

int stream_rtp_send_opus(stream_rtp_t *r, const uint8_t *opus, size_t len, uint32_t rtp_ts) {
    if (!r || !opus || len == 0) return -1;
    uint16_t seq = r->audio_seq++;
    return rtp_send_packet(r, RTP_PT_OPUS, 0, seq, rtp_ts, r->audio_ssrc, opus, len);
}

/* rtpsize RTCP from the SFU: [8-byte clear header + sender SSRC (AAD)]
 * [ciphertext + 16-byte tag][4-byte BE nonce counter]. Returns the plain
 * compound length (header included), 0 if it does not open. */
static size_t rtcp_open(stream_rtp_t *r, const uint8_t *in, size_t len,
                        uint8_t *out, size_t cap) {
    if (len < 8 + 16 + 4) return 0;
    size_t ct_len = len - 8 - 4; /* ciphertext + tag */
    uint8_t nonce[12];
    memset(nonce, 0, sizeof(nonce));
    memcpy(nonce, in + len - 4, 4);
    size_t out_len = 0;
    pthread_mutex_lock(&r->tx_mtx);
    int ok = r->has_key &&
             EVP_AEAD_CTX_open(&r->aead, out + 8, &out_len, cap - 8,
                               nonce, sizeof(nonce), in + 8, ct_len, in, 8);
    pthread_mutex_unlock(&r->tx_mtx);
    if (!ok) return 0;
    memcpy(out, in, 8);
    return 8 + out_len;
}

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* Walks a plain compound RTCP packet: collects generic NACKs (RFC 4585) for the
 * video SSRC and reports whether a PLI or FIR asked for a keyframe. */
static void rtcp_parse(stream_rtp_t *r, const uint8_t *p, size_t len,
                       uint16_t *nacks, size_t *n_nacks, int *need_keyframe) {
    while (len >= 4) {
        if ((p[0] >> 6) != 2) return;
        unsigned fmt = p[0] & 0x1f, pt = p[1];
        size_t n = 4 * ((size_t)(p[2] << 8 | p[3]) + 1);
        if (n > len) return;
        size_t end = n;
        if (p[0] & 0x20) { /* padding: last member only */
            if (n != len || !p[n - 1] || p[n - 1] > n - 4) return;
            end -= p[n - 1];
        }
        if (pt == 205 && fmt == 1 && end >= 12 && be32(p + 8) == r->video_ssrc) {
            for (size_t at = 12; at + 4 <= end; at += 4) {
                uint16_t pid = (uint16_t)(p[at] << 8 | p[at + 1]);
                unsigned blp = (unsigned)(p[at + 2] << 8 | p[at + 3]);
                if (*n_nacks < RTCP_NACK_MAX) nacks[(*n_nacks)++] = pid;
                for (unsigned bit = 0; bit < 16; bit++)
                    if ((blp & (1u << bit)) && *n_nacks < RTCP_NACK_MAX)
                        nacks[(*n_nacks)++] = (uint16_t)(pid + bit + 1);
            }
        } else if (pt == 206 && (fmt == 1 || fmt == 4)) {
            *need_keyframe = 1;
        }
        p += n;
        len -= n;
    }
}

/* Video thread only: resend NACKed packets on the RTX SSRC (RFC 4588: original
 * sequence number, then the original payload), paced like the video. */
static void retransmit(stream_rtp_t *r, const uint16_t *nacks, size_t n) {
    if (!r->rtx_ssrc) return;
    int64_t now = mono_us() / 1000;
    rtx_window(r, now);
    int in_batch = 0;
    uint8_t buf[2 + sizeof(((rtx_slot_t *)0)->payload)];
    for (size_t i = 0; i < n; i++) {
        r->stats.nacked++;
        rtx_slot_t *s = &r->rtx[nacks[i] % RTX_PACKETS];
        if (!s->len || s->seq != nacks[i]) {
            r->stats.rtx_missed++; /* already overwritten: too old */
            continue;
        }
        if ((s->last_rtx_ms >= 0 && now - s->last_rtx_ms < RTX_MIN_GAP_MS) ||
            r->rtx_window_attempts >= rtx_budget(r)) {
            r->stats.rtx_skipped++;
            continue;
        }
        pace(r, &in_batch);
        buf[0] = (uint8_t)(s->seq >> 8);
        buf[1] = (uint8_t)s->seq;
        memcpy(buf + 2, s->payload, s->len);
        s->last_rtx_ms = now;
        r->rtx_window_attempts++;
        if (rtp_send_packet(r, RTP_PT_H264_RTX, s->marker, r->rtx_seq++, s->ts, r->rtx_ssrc,
                            buf, (size_t)s->len + 2) == 0)
            r->stats.rtx_sent++;
    }
}

int stream_rtp_poll_rtcp(stream_rtp_t *r) {
    if (!r || r->fd < 0) return 0;
    int need_keyframe = 0;
    uint8_t buf[1500], plain[1500];
    uint16_t nacks[RTCP_NACK_MAX];

    for (int i = 0; i < 64; i++) {
        ssize_t n = recv(r->fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n <= 0) break;
        if (n < 8 || buf[1] < 200 || buf[1] > 206) continue; /* not RTCP */
        r->stats.rtcp_in++;
        size_t m = rtcp_open(r, buf, (size_t)n, plain, sizeof(plain));
        if (!m) {
            /* Could not decrypt: keep the old clear-header check so a PLI or
             * FIR still gets its keyframe. */
            r->stats.rtcp_bad++;
            uint8_t fmt = buf[0] & 0x1f;
            if (buf[1] == 206 && (fmt == 1 || fmt == 4)) need_keyframe = 1;
            continue;
        }
        size_t n_nacks = 0;
        rtcp_parse(r, plain, m, nacks, &n_nacks, &need_keyframe);
        if (n_nacks) retransmit(r, nacks, n_nacks);
    }
    return need_keyframe;
}

void stream_rtp_take_stats(stream_rtp_t *r, stream_rtp_stats_t *out) {
    if (!r || !out) return;
    *out = r->stats;
    memset(&r->stats, 0, sizeof(r->stats));
}
