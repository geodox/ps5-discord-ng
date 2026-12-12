#ifndef STREAM_RTP_H
#define STREAM_RTP_H

#include <stddef.h>
#include <stdint.h>

typedef struct stream_rtp stream_rtp_t;

/* Video send and repair counters since the last stream_rtp_take_stats. */
typedef struct {
    uint32_t video_packets;  /* video RTP packets handed to the socket */
    uint32_t send_failures;  /* of those, refused by the socket */
    int last_errno;
    uint32_t rtcp_in;        /* RTCP packets received */
    uint32_t rtcp_bad;       /* RTCP packets that did not decrypt */
    uint32_t nacked;         /* packets viewers asked for again */
    uint32_t rtx_sent;       /* resent on the RTX SSRC */
    uint32_t rtx_missed;     /* asked for but no longer cached */
    uint32_t rtx_skipped;    /* resent too recently or over budget */
} stream_rtp_stats_t;

/* Create UDP socket connected to Discord SFU ip:port. rtx_ssrc (0 = none)
 * carries retransmissions of video packets that viewers NACK. */
stream_rtp_t *stream_rtp_open(const char *ip, uint16_t port,
                              uint32_t video_ssrc, uint32_t audio_ssrc,
                              uint32_t rtx_ssrc);

void stream_rtp_close(stream_rtp_t *r);

/* Run Discord 74-byte UDP IP Discovery to learn our external IP & port. */
int stream_rtp_ip_discovery(stream_rtp_t *r, uint32_t ssrc,
                            char out_ip[64], uint16_t *out_port);

/* Install the 32-byte secret_key from OP 4 SESSION_DESCRIPTION (aead_aes256_gcm_rtpsize). */
int stream_rtp_set_key(stream_rtp_t *r, const uint8_t key[32]);

/* Packetize an Annex-B H.264 frame (already DAVE-encrypted if DAVE active) into
 * RFC 6184 Single-NAL / FU-A RTP packets (PT=103), encrypt with aead_aes256_gcm_rtpsize,
 * and send over UDP.
 * Returns number of RTP packets sent, or <0 on error.
 */
int stream_rtp_send_h264(stream_rtp_t *r, const uint8_t *annexb, size_t len, uint32_t rtp_ts);

/* Send one Opus audio frame (already DAVE-encrypted if DAVE active) over RTP (PT=120). */
int stream_rtp_send_opus(stream_rtp_t *r, const uint8_t *opus, size_t len, uint32_t rtp_ts);

/* Non-blocking drain of incoming UDP packets (RTCP). Decrypts them, resends
 * NACKed video packets on the RTX SSRC (same thread as stream_rtp_send_h264).
 * Returns 1 if a PLI (PT=206 FMT=1) or FIR (PT=206 FMT=4) keyframe request was received.
 */
int stream_rtp_poll_rtcp(stream_rtp_t *r);

/* Copies the counters into *out and resets them (video thread). */
void stream_rtp_take_stats(stream_rtp_t *r, stream_rtp_stats_t *out);

#endif
