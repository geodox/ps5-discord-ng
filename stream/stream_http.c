#include "stream_http.h"
#include "stream_audio.h"
#include "stream_chat.h"
#include "stream_gw.h"
#include "stream_log.h"
#include "stream_upload.h"
#include "update_check.h"
#include "watch.h"
#include "version.h"
#include "web_panel.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *state_str(stream_state_t s) {
    switch (s) {
        case STREAM_STATE_IDLE:       return "idle";
        case STREAM_STATE_CONNECTING: return "connecting";
        case STREAM_STATE_LIVE:       return "live";
        case STREAM_STATE_STOPPING:   return "stopping";
        case STREAM_STATE_ERROR:      return "error";
        default:                      return "unknown";
    }
}

static int g_ov_loaded = 0;
static int g_ov_enabled = 1;
static int g_ov_show_self = 1;
static int g_ov_chat = 1;
static char g_ov_pos[16] = "topRight";

static void ov_load_cfg(void) {
    if (g_ov_loaded) return;
    g_ov_loaded = 1;
    FILE *fp = fopen("/data/discord-ng/overlay.cfg", "r");
    if (!fp) return;
    int en = 1, sl = 1, ch = 1;
    char pos[16] = "topRight";
    int n = fscanf(fp, "%d %d %15s %d", &en, &sl, pos, &ch);
    if (n >= 2) {
        g_ov_enabled = en ? 1 : 0;
        g_ov_show_self = sl ? 1 : 0;
        if (n >= 4) g_ov_chat = ch ? 1 : 0;
        if (strcmp(pos, "topRight") == 0 || strcmp(pos, "topLeft") == 0 ||
            strcmp(pos, "bottomRight") == 0 || strcmp(pos, "bottomLeft") == 0) {
            snprintf(g_ov_pos, sizeof(g_ov_pos), "%s", pos);
        }
    }
    fclose(fp);
}

static void ov_save_cfg(void) {
    FILE *fp = fopen("/data/discord-ng/overlay.cfg", "w");
    if (!fp) return;
    fprintf(fp, "%d %d %s %d\n", g_ov_enabled, g_ov_show_self, g_ov_pos, g_ov_chat);
    fclose(fp);
}

#define HOME_STREAM_CFG "/data/discord-ng/home_stream.cfg"

static void home_stream_load_cfg(void) {
    FILE *fp = fopen(HOME_STREAM_CFG, "r");
    if (!fp) return;
    int on = 0;
    if (fscanf(fp, "%d", &on) == 1) stream_gw_set_home_stream(on);
    fclose(fp);
}

static void home_stream_save_cfg(int on) {
    FILE *fp = fopen(HOME_STREAM_CFG, "w");
    if (!fp) return;
    fprintf(fp, "%d\n", on ? 1 : 0);
    fclose(fp);
}

#define VOICE_CLIPS_CFG "/data/discord-ng/voice_clips.cfg"

static void voice_clips_load_cfg(void) {
    FILE *fp = fopen(VOICE_CLIPS_CFG, "r");
    if (!fp) return;
    int on = 0;
    if (fscanf(fp, "%d", &on) == 1) stream_gw_set_voice_clips(on);
    fclose(fp);
}

static void voice_clips_save_cfg(int on) {
    FILE *fp = fopen(VOICE_CLIPS_CFG, "w");
    if (!fp) return;
    fprintf(fp, "%d\n", on ? 1 : 0);
    fclose(fp);
}

static void send_http(int fd, int code, const char *ctype, const char *body, size_t blen) {
    char hdr[320];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n\r\n",
        code, code == 200 ? "OK" : (code == 204 ? "No Content" : "Bad Request"), ctype, blen);
    send(fd, hdr, (size_t)hlen, 0);
    if (blen > 0) send(fd, body, blen, 0);
}

static int g_preset_idx = 3; /* default: 3 = 1080p60 */
static const struct { uint32_t w, h, fps, bps; } G_PRESETS[] = {
    { 1280,  720, 30,  5000000 },
    { 1280,  720, 60,  8000000 },
    { 1920, 1080, 30,  8000000 },
    { 1920, 1080, 60, 10000000 },
    { 1280,  720, 30,  2500000 },
    { 2560, 1440, 30, 12000000 },
    { 2560, 1440, 60, 15000000 },
    { 3840, 2160, 30, 15000000 },
    { 3840, 2160, 60, 20000000 },
};
#define N_PRESETS ((int)(sizeof(G_PRESETS) / sizeof(G_PRESETS[0])))

static uint32_t parse_qparam(const char *path, const char *key, uint32_t def) {
    char pat[32];
    snprintf(pat, sizeof(pat), "%s=", key);
    const char *p = strstr(path, pat);
    if (!p) return def;
    p += strlen(pat);
    char *end = NULL;
    uint32_t v = (uint32_t)strtoul(p, &end, 10);
    return (end != p) ? v : def;
}

static void parse_qstr(const char *path, const char *key, char *out, size_t cap) {
    out[0] = '\0';
    char pat[32];
    snprintf(pat, sizeof(pat), "%s=", key);
    const char *p = strstr(path, pat);
    if (!p) return;
    p += strlen(pat);
    size_t n = 0;
    while (*p && *p != '&' && *p != ' ' && n + 1 < cap) {
        if (*p == '%' && p[1] && p[2]) {
            char hx[3] = { p[1], p[2], 0 };
            out[n++] = (char)strtoul(hx, NULL, 16);
            p += 3;
        } else {
            out[n++] = (*p == '+') ? ' ' : *p;
            p++;
        }
    }
    out[n] = '\0';
}

static stream_http_logout_fn g_logout_fn;
static stream_http_logout_fn g_reload_ui_fn;

void stream_http_set_logout_handler(stream_http_logout_fn fn) { g_logout_fn = fn; }
void stream_http_set_reload_ui_handler(stream_http_logout_fn fn) { g_reload_ui_fn = fn; }

/* Browsers only let a page add this header with our permission, which we never
 * give. Looks at the headers only, since a page controls the body. */
static int has_action(const char *req, const char *action) {
    char line[64];
    snprintf(line, sizeof(line), "\r\nX-DNG-Action: %s", action);
    const char *hit = strcasestr(req, line), *end = strstr(req, "\r\n\r\n");
    return hit && (!end || hit < end);
}

/* Copies a header's value, or "" when the request doesn't have it. */
static void get_header(const char *req, const char *name, char *out, size_t cap) {
    char line[32];
    snprintf(line, sizeof(line), "\r\n%s: ", name);
    const char *v = strcasestr(req, line), *end = strstr(req, "\r\n\r\n");
    out[0] = '\0';
    if (v && (!end || v < end)) snprintf(out, cap, "%.*s", (int)strcspn(v + strlen(line), "\r\n"), v + strlen(line));
}

/* Browsers name the page a request comes from. Only our own may use the API. */
static int from_other_site(const char *req) {
    char origin[128], host[96], own[112];
    get_header(req, "Origin", origin, sizeof(origin));
    get_header(req, "Host", host, sizeof(host));
    snprintf(own, sizeof(own), "http://%s", host);
    return origin[0] && strcmp(origin, own) != 0;
}

/* These have to be POST, since browsers leave Origin out of plain GETs. */
static int changes_state(const char *path) {
    static const char *const ACTIONS[] = {
        "/api/toggle", "/api/preset", "/api/start", "/api/stop", "/api/vc/", "/api/vc_cmd/ack",
    };
    for (size_t i = 0; i < sizeof(ACTIONS) / sizeof(ACTIONS[0]); i++) {
        if (strncmp(path, ACTIONS[i], strlen(ACTIONS[i])) == 0) return 1;
    }
    return 0;
}

#define CHAT_STACK_BYTES (1024 * 1024) /* encoding audio doesn't fit in the default 64 KB */

struct chat_request {
    int fd;
    size_t len;
    char data[16384];
};

/* Reads the rest of a request whose headers and body arrived in pieces.
 * Cuts the headers off at the blank line and returns the body, or NULL when it
 * is incomplete or too big. */
static char *read_body(struct chat_request *r) {
    char *sep;
    while (!(sep = strstr(r->data, "\r\n\r\n"))) {
        ssize_t n = recv(r->fd, r->data + r->len, sizeof(r->data) - 1 - r->len, 0);
        if (n <= 0) return NULL;
        r->len += (size_t)n;
        r->data[r->len] = '\0';
    }
    char *body = sep + 4;
    const char *cl = strcasestr(r->data, "\r\nContent-Length:");
    size_t want = cl && cl < sep ? strtoul(cl + 17, NULL, 10) : 0;
    if (want >= sizeof(r->data) - (size_t)(body - r->data)) return NULL;
    while (r->len < (size_t)(body - r->data) + want) {
        ssize_t n = recv(r->fd, r->data + r->len, sizeof(r->data) - 1 - r->len, 0);
        if (n <= 0) return NULL;
        r->len += (size_t)n;
        r->data[r->len] = '\0';
    }
    *sep = '\0';
    body[want] = '\0';
    return body;
}

static int from_console(int fd) {
    struct sockaddr_in peer;
    socklen_t len = sizeof(peer);
    return getpeername(fd, (struct sockaddr *)&peer, &len) == 0 && ntohl(peer.sin_addr.s_addr) == INADDR_LOOPBACK;
}

/* The console's own UI is the only client allowed to read or send chat. The
 * custom header keeps web pages open in the console's browser out. */
static int chat_allowed(int fd, const char *req) {
    return from_console(fd) && has_action(req, "chat");
}

/* Serves a file with byte ranges, which media players ask for. */
static void send_file(int fd, const char *req, const char *path, const char *ctype) {
    FILE *f = fopen(path, "rb");
    struct stat st;
    if (!f || fstat(fileno(f), &st) != 0 || st.st_size == 0) {
        if (f) fclose(f);
        send_http(fd, 404, "text/plain", "Not Found", 9);
        return;
    }
    long long size = st.st_size, from = 0, to = size - 1;
    char range[64], content_range[96] = "", buf[16384];
    get_header(req, "Range", range, sizeof(range));
    int partial = sscanf(range, "bytes=%lld-%lld", &from, &to) >= 1;
    if (from < 0 || from >= size) from = 0;
    if (to < from || to >= size) to = size - 1;
    if (partial)
        snprintf(content_range, sizeof(content_range), "Content-Range: bytes %lld-%lld/%lld\r\n", from, to, size);
    int hlen = snprintf(buf, sizeof(buf),
        "HTTP/1.1 %s\r\n"
        "Content-Type: %s\r\n"
        "Accept-Ranges: bytes\r\n"
        "%s"
        "Content-Length: %lld\r\n"
        "Connection: close\r\n\r\n", partial ? "206 Partial Content" : "200 OK", ctype, content_range, to - from + 1);
    long long left = strncmp(req, "HEAD ", 5) == 0 ? 0 : to - from + 1;
    int ok = send(fd, buf, (size_t)hlen, 0) == hlen && fseek(f, (long)from, SEEK_SET) == 0;
    while (ok && left > 0) {
        size_t n = fread(buf, 1, left < (long long)sizeof(buf) ? (size_t)left : sizeof(buf), f);
        ok = n > 0 && send(fd, buf, n, 0) == (ssize_t)n;
        left -= (long long)n;
    }
    fclose(f);
}

/* Runs on its own thread, since Discord can take seconds to answer and the
 * overlay polls this server the whole time. */
static void *chat_thread(void *arg) {
    struct chat_request *r = arg;
    char method[16] = {0}, path[384] = {0}, channel[24], message[24], emoji[64], emoji_id[24], query[128], guild[24];
    char *out = NULL, *body = read_body(r);
    int status = 404;
    sscanf(r->data, "%15s %383s", method, path);
    parse_qstr(path, "channel", channel, sizeof(channel));
    parse_qstr(path, "message", message, sizeof(message));
    parse_qstr(path, "emoji", emoji, sizeof(emoji));
    parse_qstr(path, "emoji_id", emoji_id, sizeof(emoji_id));
    parse_qstr(path, "q", query, sizeof(query));
    parse_qstr(path, "guild", guild, sizeof(guild));
    int post = strcmp(method, "POST") == 0;

    /* The player can't add our header, so this only checks who is asking. */
    if (body && from_console(r->fd) && strncmp(path, "/api/chat/audio.webm", 21) == 0) {
        send_file(r->fd, r->data, STREAM_AUDIO_WEBM, "video/webm");
        close(r->fd);
        free(r);
        return NULL;
    }

    if (body && from_console(r->fd) && strncmp(path, "/api/chat/live/", 15) == 0) {
        size_t len = 0;
        const char *ctype = "text/plain";
        char *file = stream_watch_file(path + 15, &len, &ctype);
        send_http(r->fd, file ? 200 : 404, ctype, file ? file : "", file ? len : 0);
        free(file);
        close(r->fd);
        free(r);
        return NULL;
    }

    if (!body) status = 400;
    else if (!chat_allowed(r->fd, r->data)) status = 403;
    else if (strcmp(path, "/api/chat/channels") == 0) status = stream_chat_channels(&out);
    else if (strncmp(path, "/api/chat/voice_channels?", 25) == 0) status = stream_chat_voice_channels(guild, &out);
    else if (strncmp(path, "/api/chat/messages?", 19) == 0) status = stream_chat_messages(channel, message, &out);
    else if (strncmp(path, "/api/chat/gifs?", 15) == 0) status = stream_chat_gifs(query, &out);
    else if (post && strncmp(path, "/api/chat/send?", 15) == 0) status = stream_chat_send(channel, message, body, &out);
    else if (strcmp(path, "/api/chat/files") == 0) status = stream_upload_files(&out);
    else if (strcmp(path, "/api/chat/upload_status") == 0) status = stream_upload_status(&out);
    else if (post && strcmp(path, "/api/chat/upload_cancel") == 0) status = stream_upload_cancel(&out);
    else if (post && strncmp(path, "/api/chat/upload?", 17) == 0) status = stream_upload_start(channel, message, body, &out);
    else if (strcmp(path, "/api/chat/streams") == 0) status = stream_watch_list(&out);
    else if (strcmp(path, "/api/chat/watch") == 0) status = post ? stream_watch_start(body, &out) : stream_watch_status(&out);
    else if (post && strcmp(path, "/api/chat/unwatch") == 0) status = stream_watch_stop(&out);
    else if (post && strcmp(path, "/api/chat/audio") == 0) status = stream_audio_convert(body, &out);
    else if (post && strncmp(path, "/api/chat/react?", 16) == 0)
        status = stream_chat_react(channel, message, emoji, emoji_id, (int)parse_qparam(path, "on", 1), &out);

    const char *resp = out ? out : "{\"ok\":false,\"error\":\"Request refused.\"}";
    send_http(r->fd, status, "application/json", resp, strlen(resp));
    free(out);
    close(r->fd);
    free(r);
    return NULL;
}

/* Takes over cfd. */
static void start_chat_thread(int cfd, const char *req, size_t n) {
    struct chat_request *r = calloc(1, sizeof(*r));
    pthread_attr_t attr;
    pthread_t th;
    if (r) {
        r->fd = cfd;
        r->len = n;
        memcpy(r->data, req, n);
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attr, CHAT_STACK_BYTES);
        int rc = pthread_create(&th, &attr, chat_thread, r);
        pthread_attr_destroy(&attr);
        if (rc == 0) return;
    }
    free(r);
    close(cfd);
}

static void handle_client(int cfd) {
    char req[2048];
    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ssize_t n = recv(cfd, req, sizeof(req) - 1, 0);
    if (n <= 0) { close(cfd); return; }
    req[n] = '\0';

    char method[16] = {0}, path[256] = {0};
    sscanf(req, "%15s %255s", method, path);

    if (strncmp(path, "/api/chat/", 10) == 0) {
        start_chat_thread(cfd, req, (size_t)n);
        return;
    }

    if (strcmp(path, "/api/noop") == 0) {
        send_http(cfd, 200, "application/json", "{}", 2);
    } else if (from_other_site(req) || (changes_state(path) && strcmp(method, "POST") != 0)) {
        slog("[http] refused %s %s\n", method, path);
        send_http(cfd, 403, "application/json", "{\"ok\":false}", 12);
    } else if (strcmp(path, "/") == 0 || strncmp(path, "/index", 6) == 0) {
        send_http(cfd, 200, "text/html; charset=utf-8", WEB_PANEL_HTML, sizeof(WEB_PANEL_HTML) - 1);
    } else if (strcmp(path, "/api/log") == 0) {
        FILE *lf = fopen(DNG_LOG_PATH, "rb");
        if (!lf) {
            send_http(cfd, 404, "text/plain", "Log file not found.\n", 20);
        } else {
            fseek(lf, 0, SEEK_END);
            long sz = ftell(lf);
            if (sz < 0) sz = 0;
            if (sz > 2 * 1024 * 1024) { fseek(lf, sz - 2 * 1024 * 1024, SEEK_SET); sz = 2 * 1024 * 1024; }
            else fseek(lf, 0, SEEK_SET);
            char *lbuf = (char *)malloc((size_t)sz + 1);
            if (lbuf) {
                size_t got = fread(lbuf, 1, (size_t)sz, lf);
                char hdr[320];
                int hlen = snprintf(hdr, sizeof(hdr),
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: text/plain; charset=utf-8\r\n"
                    "Content-Disposition: attachment; filename=\"discord-ng.log\"\r\n"
                    "Content-Length: %zu\r\n"
                    "Connection: close\r\n\r\n", got);
                send(cfd, hdr, (size_t)hlen, 0);
                size_t sent = 0;
                while (sent < got) {
                    ssize_t w = send(cfd, lbuf + sent, got - sent, 0);
                    if (w <= 0) break;
                    sent += (size_t)w;
                }
                free(lbuf);
            }
            fclose(lf);
        }
    } else if (strcmp(path, "/api/status") == 0) {
        stream_status_t st;
        update_info_t ui;
        stream_gw_get_status(&st);
        update_check_get(&ui);
        char json_buf[1536];
        int jlen = snprintf(json_buf, sizeof(json_buf),
            "{\"version\":\"%s\",\"gw_connected\":%s,\"username\":\"%s\",\"user_id\":\"%s\","
            "\"guild_id\":\"%s\",\"channel_id\":\"%s\",\"in_voice\":%s,"
            "\"game_title_id\":\"%s\",\"game_title\":\"%s\","
            "\"state\":\"%s\",\"paused\":%s,\"preset\":%d,\"last_error\":\"%s\","
            "\"width\":%u,\"height\":%u,\"fps\":%u,\"bitrate\":%u,"
            "\"dave_version\":%u,\"viewer_count\":%u,"
            "\"video_frames\":%llu,\"video_keyframes\":%llu,\"video_bytes\":%llu,"
            "\"audio_packets\":%llu,\"audio_bytes\":%llu,"
            "\"live_video_kbps\":%u,\"live_fps\":%u,\"vc_bridge_ready\":%s,\"home_stream\":%s,\"voice_clips\":%s,"
            "\"update_available\":%s,\"latest_version\":\"%s\",\"latest_tag\":\"%s\",\"update_url\":\"%s\"}",
            DNG_VERSION_FULL, st.gw_connected ? "true" : "false", st.username, st.user_id,
            st.guild_id, st.channel_id, st.in_voice ? "true" : "false",
            st.game_title_id, st.game_title,
            state_str(st.state), st.paused ? "true" : "false", g_preset_idx, st.last_error,
            st.width, st.height, st.fps, st.bitrate,
            (unsigned)st.dave_version, st.viewer_count,
            (unsigned long long)st.video_frames,
            (unsigned long long)st.video_keyframes,
            (unsigned long long)st.video_bytes,
            (unsigned long long)st.audio_packets,
            (unsigned long long)st.audio_bytes,
            st.live_video_kbps, st.live_fps, st.vc_bridge_ready ? "true" : "false",
            stream_gw_get_home_stream() ? "true" : "false",
            stream_gw_get_voice_clips() ? "true" : "false",
            ui.update_available ? "true" : "false",
            ui.latest_version, ui.latest_tag, ui.release_url);
        send_http(cfd, 200, "application/json", json_buf, (size_t)jlen);
    } else if (strncmp(path, "/api/toggle", 11) == 0) {
        stream_status_t st;
        stream_gw_get_status(&st);
        if (st.state == STREAM_STATE_LIVE || st.state == STREAM_STATE_CONNECTING) {
            slog("[http] POST /api/toggle -> stop (state=%s)\n", state_str(st.state));
            stream_gw_request_stop();
            send_http(cfd, 200, "application/json", "{\"ok\":true,\"action\":\"stop\"}", 27);
        } else {
            int p = g_preset_idx;
            if (p < 0 || p >= N_PRESETS) p = 3;
            int rc = stream_gw_request_start(G_PRESETS[p].w, G_PRESETS[p].h,
                                             G_PRESETS[p].fps, G_PRESETS[p].bps);
            slog("[http] POST /api/toggle -> start preset=%d rc=%d in_voice=%d gw=%d\n",
                 p, rc, st.in_voice, st.gw_connected);
            const char *resp = (rc == 0) ? "{\"ok\":true,\"action\":\"start\"}" : "{\"ok\":false}";
            send_http(cfd, 200, "application/json", resp, strlen(resp));
        }
    } else if (strcmp(method, "POST") == 0 && strncmp(path, "/api/home_stream?", 17) == 0) {
        int on = parse_qparam(path, "on", 0) ? 1 : 0;
        stream_gw_set_home_stream(on);
        home_stream_save_cfg(on);
        char resp[48];
        int rlen = snprintf(resp, sizeof(resp), "{\"ok\":true,\"home_stream\":%s}", on ? "true" : "false");
        send_http(cfd, 200, "application/json", resp, (size_t)rlen);
    } else if (strcmp(method, "POST") == 0 && strncmp(path, "/api/voice_clips?", 17) == 0) {
        int on = parse_qparam(path, "on", 0) ? 1 : 0;
        stream_gw_set_voice_clips(on);
        voice_clips_save_cfg(on);
        char resp[48];
        int rlen = snprintf(resp, sizeof(resp), "{\"ok\":true,\"voice_clips\":%s}", on ? "true" : "false");
        send_http(cfd, 200, "application/json", resp, (size_t)rlen);
    } else if (strncmp(path, "/api/preset", 11) == 0) {
        int p = (int)parse_qparam(path, "i", 99);
        if (p == 99) p = (g_preset_idx + 1) % N_PRESETS;
        if (p >= 0 && p < N_PRESETS) g_preset_idx = p;
        slog("[http] POST %s -> preset=%d\n", path, g_preset_idx);
        char resp[64];
        int rlen = snprintf(resp, sizeof(resp), "{\"ok\":true,\"preset\":%d}", g_preset_idx);
        send_http(cfd, 200, "application/json", resp, (size_t)rlen);
    } else if (strncmp(path, "/api/start", 10) == 0) {
        uint32_t w   = parse_qparam(path, "w", 1280);
        uint32_t h   = parse_qparam(path, "h", 720);
        uint32_t fps = parse_qparam(path, "fps", 30);
        uint32_t bps = parse_qparam(path, "bps", 5000000);
        int rc = stream_gw_request_start(w, h, fps, bps);
        const char *resp = (rc == 0) ? "{\"ok\":true}" : "{\"ok\":false}";
        send_http(cfd, 200, "application/json", resp, strlen(resp));
    } else if (strncmp(path, "/api/stop", 9) == 0) {
        stream_gw_request_stop();
        send_http(cfd, 200, "application/json", "{\"ok\":true}", 11);
    } else if (strcmp(path, "/api/channels") == 0) {
        char *cbuf = NULL;
        int clen = stream_gw_get_channels_json_alloc(&cbuf);
        if (clen >= 0 && cbuf) {
            send_http(cfd, 200, "application/json", cbuf, (size_t)clen);
        } else {
            send_http(cfd, 500, "application/json", "{\"guilds\":[]}", 13);
        }
        free(cbuf);
    } else if (strncmp(path, "/api/vc/join", 12) == 0) {
        char gid[48], cid[48];
        parse_qstr(path, "guild", gid, sizeof(gid));
        parse_qstr(path, "channel", cid, sizeof(cid));
        uint32_t seq = stream_gw_request_vc_join(gid, cid);
        char resp[64];
        int rlen = snprintf(resp, sizeof(resp), "{\"ok\":%s,\"seq\":%u}", seq ? "true" : "false", seq);
        send_http(cfd, seq ? 200 : 400, "application/json", resp, (size_t)rlen);
    } else if (strncmp(path, "/api/vc/leave", 13) == 0) {
        uint32_t seq = stream_gw_request_vc_leave();
        char resp[64];
        int rlen = snprintf(resp, sizeof(resp), "{\"ok\":true,\"seq\":%u}", seq);
        send_http(cfd, 200, "application/json", resp, (size_t)rlen);
    } else if (strcmp(path, "/api/vc_cmd") == 0) {
        char jbuf[256];
        int jlen = stream_gw_get_vc_cmd_json(jbuf, sizeof(jbuf));
        if (jlen >= 0) send_http(cfd, 200, "application/json", jbuf, (size_t)jlen);
        else send_http(cfd, 200, "application/json", "{\"seq\":0,\"action\":\"\"}", 21);
    } else if (strncmp(path, "/api/vc_cmd/ack", 15) == 0) {
        uint32_t seq = parse_qparam(path, "seq", 0);
        int ok = (int)parse_qparam(path, "ok", 1);
        char err[96];
        parse_qstr(path, "err", err, sizeof(err));
        stream_gw_ack_vc_cmd(seq, ok, err);
        send_http(cfd, 200, "application/json", "{\"ok\":true}", 11);
    } else if (strncmp(path, "/api/overlay", 12) == 0 && (path[12] == '\0' || path[12] == '?')) {
        ov_load_cfg();
        if (strcmp(method, "POST") == 0 && path[12] == '?') {
            if (strstr(path, "enabled=")) g_ov_enabled = parse_qparam(path, "enabled", 1) ? 1 : 0;
            if (strstr(path, "self="))    g_ov_show_self = parse_qparam(path, "self", 1) ? 1 : 0;
            if (strstr(path, "chat="))    g_ov_chat = parse_qparam(path, "chat", 1) ? 1 : 0;
            char pbuf[24] = {0};
            parse_qstr(path, "pos", pbuf, sizeof(pbuf));
            if (pbuf[0]) {
                if (strcmp(pbuf, "topRight") == 0 || strcmp(pbuf, "topLeft") == 0 ||
                    strcmp(pbuf, "bottomRight") == 0 || strcmp(pbuf, "bottomLeft") == 0) {
                    snprintf(g_ov_pos, sizeof(g_ov_pos), "%s", pbuf);
                }
            }
            ov_save_cfg();
        }
        stream_status_t st;
        stream_gw_get_status(&st);
        int in_game = (st.game_title_id[0] != '\0');
        int ov_sup = (access("/system_ex/rnps/apps/NPXS40297/manifest.json", F_OK) == 0);
        char msgs[2048] = "[]";
        if (g_ov_chat) stream_gw_get_chat_toasts_json(msgs, sizeof(msgs));
        char resp[2560];
        int rlen = snprintf(resp, sizeof(resp),
            "{\"supported\":%s,\"enabled\":%s,\"pos\":\"%s\",\"show_self\":%s,\"chat_toasts\":%s,"
            "\"in_game\":%s,\"idle_opacity\":0.45,\"other_idle_opacity\":0.58,\"talk_opacity\":0.95,"
            "\"stream_state\":\"%s\",\"stream_paused\":%s,\"viewer_count\":%u,\"messages\":%s}",
            ov_sup ? "true" : "false",
            g_ov_enabled ? "true" : "false", g_ov_pos,
            g_ov_show_self ? "true" : "false", g_ov_chat ? "true" : "false",
            in_game ? "true" : "false",
            state_str(st.state), st.paused ? "true" : "false", st.viewer_count, msgs);
        send_http(cfd, 200, "application/json", resp, (size_t)rlen);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/reload_shellui") == 0) {
        char msg[256] = "Reload is not available.";
        int ok = 0;
        if (!has_action(req, "reload_shellui")) {
            snprintf(msg, sizeof(msg), "Missing confirmation header.");
        } else if (g_reload_ui_fn) {
            ok = (g_reload_ui_fn(msg, sizeof(msg)) == 0);
        }
        for (char *p = msg; *p; p++) if (*p == '"' || *p == '\\' || (unsigned char)*p < 0x20) *p = ' ';
        char resp[320];
        int rlen = snprintf(resp, sizeof(resp), "{\"ok\":%s,\"message\":\"%s\"}",
                            ok ? "true" : "false", msg);
        send_http(cfd, ok ? 200 : 400, "application/json", resp, (size_t)rlen);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/logout") == 0) {
        /* The custom header makes browsers preflight cross-site requests, which this
         * server never approves, so another web page can't sign the user out. */
        char msg[256] = "Sign-out is not available.", resp[400];
        int ok = 0;
        if (!has_action(req, "logout")) {
            snprintf(msg, sizeof(msg), "Missing confirmation header.");
        } else if (g_logout_fn) {
            ok = (g_logout_fn(msg, sizeof(msg)) == 0);
        }
        for (char *p = msg; *p; p++) if (*p == '"' || *p == '\\' || (unsigned char)*p < 0x20) *p = ' ';
        int rlen = snprintf(resp, sizeof(resp), "{\"ok\":%s,\"message\":\"%s\"}", ok ? "true" : "false", msg);
        send_http(cfd, ok ? 200 : 400, "application/json", resp, (size_t)rlen);
    } else {
        send_http(cfd, 404, "text/plain", "Not Found", 9);
    }
    close(cfd);
}

/* Open the listening socket; -1 on failure (errno set). */
static int http_listen(uint16_t port) {
    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sfd < 0) return -1;
    int one = 1;
    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
    setsockopt(sfd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = INADDR_ANY;

    int bound = 0;
    for (int attempt = 0; attempt < 15; attempt++) {
        if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            bound = 1;
            break;
        }
        usleep(100000);
    }
    if (!bound || listen(sfd, 8) != 0) {
        int e = errno;
        close(sfd);
        errno = e;
        return -1;
    }
    return sfd;
}

int stream_http_run(uint16_t port, volatile int *stop_flag) {
    int sfd = http_listen(port);
    if (sfd < 0) {
        slog("[http] listen on :%u failed: errno=%d\n", (unsigned)port, errno);
        return -1;
    }
    slog("[http] Go Live Web UI listening on http://0.0.0.0:%u/\n", (unsigned)port);
    home_stream_load_cfg();
    voice_clips_load_cfg();

    /* The PS5 can abort the listening socket when the network drops, which
     * left the web UI refusing connections until the payload was restarted.
     * Watch for that and open a new listener. */
    int accept_fails = 0;
    int idle_polls = 0;
    while (!(*stop_flag)) {
        struct pollfd pfd = { .fd = sfd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 500);
        int err = errno;
        int broken = 0;
        if (pr < 0) {
            broken = (err != EINTR);
        } else if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            broken = 1;
        } else if (pr > 0) {
            idle_polls = 0;
            int cfd = accept(sfd, NULL, NULL);
            err = errno;
            if (cfd >= 0) {
                accept_fails = 0;
                handle_client(cfd);
            } else if (err != EINTR && err != EAGAIN && err != EWOULDBLOCK) {
                broken = (++accept_fails >= 5);
            }
        } else if (++idle_polls >= 10) {
            /* Every ~5 s with no traffic, check the socket is still listening. */
            idle_polls = 0;
            int acc = 0;
            socklen_t alen = sizeof(acc);
            if (getsockopt(sfd, SOL_SOCKET, SO_ACCEPTCONN, &acc, &alen) != 0 || !acc) {
                err = errno;
                broken = 1;
            }
        }
        if (!broken) continue;

        slog("[http] listener failed (errno=%d revents=%#x) -> reopening :%u\n",
             err, (unsigned)pfd.revents, (unsigned)port);
        close(sfd);
        while (!(*stop_flag) && (sfd = http_listen(port)) < 0) sleep(1);
        if (sfd < 0) return 0;
        accept_fails = 0;
        idle_polls = 0;
        slog("[http] Go Live Web UI listening again on :%u\n", (unsigned)port);
    }

    close(sfd);
    return 0;
}
