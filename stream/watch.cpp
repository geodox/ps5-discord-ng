#include "watch.h"
#include "dave_link.h"
#include "stream_bridge.h"
#include "stream_chat.h"
#include "watch_media.h"

extern "C" {
#include "stream_gw.h"
#include "stream_log.h"
#include "stream_rtp.h"
}

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <pthread.h>
#include <time.h>

using json = nlohmann::json;

#define PT_OPUS          120
#define PT_H264          103
#define PT_H264_RTX      104
#define ANSWER_MS        10000
#define KEYFRAME_MS      1000 /* one per HLS segment */
#define KEYFRAME_NOW_MS  500
#define AUDIO_DELAY_PTS  27000 /* wait this long for sound before filling in silence */
#define PTS_PER_MS       90
#define OPUS_TO_PTS(ts)  ((int64_t)(ts) * 15 / 8)

struct streamer {
    std::string guild_id, channel_id, name;
};

/* What the UI asked for, and Discord's answers. */
struct watch_request {
    unsigned id = 0; /* changes with every start and stop, which ends the old session */
    std::string key, user_id, name;
    std::string server_id, channel_id, endpoint, token;
    std::string state = "idle", problem;
    uint64_t asked_ms = 0;
};

static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static std::map<std::string, streamer> g_live;
static watch_request g_watch;
static std::shared_ptr<hls_muxer> g_hls;

struct lock_guard {
    pthread_mutex_t *m;
    explicit lock_guard(pthread_mutex_t *mtx) : m(mtx) { pthread_mutex_lock(m); }
    ~lock_guard() { pthread_mutex_unlock(m); }
};

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* ---- Who is live ---- */

void watch_voice_state(const json &state, const std::string &guild_id) {
    std::string user = chat_str(state, "user_id"), channel = chat_str(state, "channel_id"), name;
    if (user.empty()) return;
    if (state.contains("member") && state["member"].is_object()) {
        const json &member = state["member"];
        name = chat_str(member, "nick");
        if (name.empty() && member.contains("user")) name = chat_str(member["user"], "global_name");
        if (name.empty() && member.contains("user")) name = chat_str(member["user"], "username");
    }
    lock_guard l(&g_mtx);
    if (channel.empty() || !(state.contains("self_stream") && state["self_stream"] == true)) {
        g_live.erase(user);
        return;
    }
    streamer &s = g_live[user];
    s.guild_id = guild_id;
    s.channel_id = channel;
    if (!name.empty()) s.name = name;
}

static std::string stream_key(const std::string &user, const streamer &s) {
    if (s.guild_id.empty()) return "call:" + s.channel_id + ":" + user;
    return "guild:" + s.guild_id + ":" + s.channel_id + ":" + user;
}

extern "C" int stream_watch_list(char **out) {
    stream_status_t st;
    stream_gw_get_status(&st);
    json streams = json::array();
    lock_guard l(&g_mtx);
    for (const auto &s : g_live) {
        if (!st.in_voice || s.second.channel_id != st.channel_id || s.first == st.user_id) continue;
        streams.push_back({{"key", stream_key(s.first, s.second)}, {"user_id", s.first}, {"name", s.second.name.empty() ? "Someone" : s.second.name}});
    }
    return chat_reply(out, 200, {{"ok", true}, {"streams", streams}});
}

/* ---- Session ---- */

/* Returns false once this session was stopped or replaced. */
static bool set_state(unsigned id, const char *state, const std::string &problem = "") {
    lock_guard l(&g_mtx);
    if (g_watch.id != id) return false;
    if (g_watch.state != state) slog("[watch] %s%s%s\n", state, problem.empty() ? "" : ": ", problem.c_str());
    g_watch.state = state;
    g_watch.problem = problem;
    return true;
}

class watch_session {
public:
    watch_session(const watch_request &request, std::shared_ptr<hls_muxer> muxer) : req(request), hls(muxer) {}
    ~watch_session();

    /* Runs until it is stopped or fails. */
    void run();

private:
    std::string watch();
    bool connect();
    void on_message(const json &msg);
    void on_ready(const json &d);
    void on_description(const json &d);
    void on_video(const json &d);
    void receive_media(uint64_t now);
    void on_packet(const stream_rtp_packet_t &p, uint64_t now);
    void ask_keyframe(uint64_t now, uint64_t interval);
    std::string decrypt(bool video, const uint8_t *data, size_t len);

    watch_request req;
    std::shared_ptr<hls_muxer> hls;
    std::string user_id, session_id, problem;
    dave_link link = {};
    stream_rtp_t *rtp = nullptr;
    frame_assembler frames;
    audio_track sound;
    uint32_t their_audio = 0, their_video = 0, their_rtx = 0;
    int64_t seq_ack = -1, video_base = -1, audio_base = -1, last_video_pts = 0;
    uint32_t video_first = 0, audio_first = 0;
    uint64_t heartbeat_ms = 15000, last_heartbeat = 0, last_keyframe_ask = 0, last_report = 0, started = 0;
    unsigned packets = 0, video_frames = 0, undecrypted = 0, other_types[128] = {0};
    bool have_keyframe = false;
};

watch_session::~watch_session() {
    if (rtp) stream_rtp_close(rtp);
    if (link.dave) stream_dave_destroy(link.dave);
    if (link.ws) stream_ws_close(link.ws);
}

/* The endpoint is host[:port][/path], and the path matters. */
bool watch_session::connect() {
    size_t slash = req.endpoint.find('/');
    std::string host = req.endpoint.substr(0, slash), path = slash == std::string::npos ? "/" : req.endpoint.substr(slash);
    uint16_t port = 443;
    size_t colon = host.rfind(':');
    if (colon != std::string::npos) {
        port = (uint16_t)atoi(host.c_str() + colon + 1);
        host.resize(colon);
    }
    if (path.back() != '/') path += '/';
    link.ws = stream_ws_connect(host.c_str(), port, (path + "?v=8").c_str());
    link.dave = stream_dave_create();
    if (!link.ws || !link.dave) return false;

    stream_gw_voice_identity(user_id, session_id);
    link.user_id = user_id;
    link.group_id = dave_group_id(req.channel_id, req.server_id);
    stream_dave_watch(link.dave, req.user_id.c_str());
    stream_dave_add_user(link.dave, user_id.c_str());
    stream_dave_add_user(link.dave, req.user_id.c_str());
    ws_send_json(link.ws, {{"op", 0}, {"d", {
        {"server_id", req.server_id}, {"user_id", user_id}, {"session_id", session_id}, {"token", req.token},
        {"video", true}, {"streams", json::array({{{"type", "video"}, {"rid", "100"}, {"quality", 100}}})},
        {"max_dave_protocol_version", 1},
    }}});
    return true;
}

void watch_session::on_ready(const json &d) {
    std::string ip = chat_str(d, "ip");
    uint16_t port = (uint16_t)d.value("port", 0), own_port = 0;
    link.audio_ssrc = d.value("ssrc", 0u);
    link.video_ssrc = link.audio_ssrc + 1;
    char own_ip[64] = {0};
    rtp = stream_rtp_open(ip.c_str(), port, link.video_ssrc, link.audio_ssrc, 0);
    if (!rtp || stream_rtp_ip_discovery(rtp, link.audio_ssrc, own_ip, &own_port) != 0) {
        problem = "Can't reach the stream's server.";
        return;
    }
    ws_send_json(link.ws, {{"op", 1}, {"d", {
        {"protocol", "udp"},
        {"data", {{"address", own_ip}, {"port", own_port}, {"mode", "aead_aes256_gcm_rtpsize"}}},
        {"codecs", json::array({
            {{"name", "opus"}, {"type", "audio"}, {"priority", 1000}, {"payload_type", PT_OPUS}},
            {{"name", "H264"}, {"type", "video"}, {"priority", 1000}, {"payload_type", PT_H264},
             {"rtx_payload_type", PT_H264_RTX}, {"encode", false}, {"decode", true}},
        })},
    }}});
}

void watch_session::on_description(const json &d) {
    uint8_t key[32];
    if (!rtp || !d.contains("secret_key") || !d["secret_key"].is_array() || d["secret_key"].size() != sizeof(key)) {
        problem = "The stream's server sent no key.";
        return;
    }
    for (size_t i = 0; i < sizeof(key); i++) key[i] = d["secret_key"][i].get<uint8_t>();
    stream_rtp_set_key(rtp, key);
    uint16_t version = (uint16_t)d.value("dave_protocol_version", 0);
    slog("[watch] session ready, video codec %s, dave v%u\n", chat_str(d, "video_codec").c_str(), (unsigned)version);
    dave_link_start(link, version);
    ws_send_json(link.ws, {{"op", 12}, {"d", {{"audio_ssrc", link.audio_ssrc}, {"video_ssrc", 0}, {"rtx_ssrc", 0}, {"streams", json::array()}}}});
    ws_send_json(link.ws, {{"op", 15}, {"d", {{"any", 100}}}});
    set_state(req.id, "buffering");
}

/* Tells which packets are the streamer's. */
void watch_session::on_video(const json &d) {
    if (chat_str(d, "user_id") != req.user_id) return;
    their_audio = d.value("audio_ssrc", their_audio);
    their_video = d.value("video_ssrc", their_video);
    their_rtx = d.value("rtx_ssrc", their_rtx);
    if (d.contains("streams") && d["streams"].is_array()) {
        for (const json &s : d["streams"]) {
            if (!s.is_object() || !s.value("active", true) || s.value("ssrc", 0u) == 0) continue;
            their_video = s.value("ssrc", 0u);
            their_rtx = s.value("rtx_ssrc", their_rtx);
        }
    }
    slog("[watch] streamer sends video=%u rtx=%u audio=%u\n", their_video, their_rtx, their_audio);
    if (their_video) ws_send_json(link.ws, {{"op", 15}, {"d", {{"any", 100}, {std::to_string(their_video), 100}}}});
}

void watch_session::on_message(const json &msg) {
    if (!msg.is_object() || !msg.contains("op") || !msg["op"].is_number_integer()) return;
    if (msg.contains("seq") && msg["seq"].is_number_integer()) seq_ack = msg["seq"].get<int64_t>();
    static const json none = json::object();
    const json &d = msg.contains("d") && msg["d"].is_object() ? msg["d"] : none;
    int op = msg["op"].get<int>();
    if (op == 2) on_ready(d);
    else if (op == 4) on_description(d);
    else if (op == 8) heartbeat_ms = (uint64_t)d.value("heartbeat_interval", 15000.0);
    else if (op == 11 && d.contains("user_ids") && d["user_ids"].is_array()) {
        for (const json &u : d["user_ids"]) {
            if (u.is_string()) stream_dave_add_user(link.dave, u.get<std::string>().c_str());
        }
    }
    else if (op == 12) on_video(d);
    else if (op == 13) stream_dave_remove_user(link.dave, chat_str(d, "user_id").c_str());
    else if (dave_link_json(link, op, d)) last_keyframe_ask = 0;
}

void watch_session::ask_keyframe(uint64_t now, uint64_t interval) {
    if (!their_video || (last_keyframe_ask && now - last_keyframe_ask < interval)) return;
    last_keyframe_ask = now;
    stream_rtp_send_pli(rtp, their_video);
}

std::string watch_session::decrypt(bool video, const uint8_t *data, size_t len) {
    std::string out(len + 64, '\0');
    size_t n = 0;
    if (stream_dave_decrypt(link.dave, video, data, len, (uint8_t *)&out[0], out.size(), &n) != 0) {
        undecrypted++;
        return "";
    }
    out.resize(n);
    return out;
}

/* Sound and picture have unrelated clocks, so each is placed by when its first
 * packet came in. */
void watch_session::on_packet(const stream_rtp_packet_t &p, uint64_t now) {
    packets++;
    if (p.pt < 128 && p.pt != PT_OPUS && p.pt != PT_H264 && p.pt != PT_H264_RTX && other_types[p.pt]++ == 0)
        slog("[watch] packets of type %u\n", p.pt);
    if (p.pt == PT_H264 && p.ssrc == their_video) {
        frames.add(p.seq, p.ts, p.marker, p.payload, p.len, now);
    } else if (p.pt == PT_H264_RTX && p.ssrc == their_rtx && p.len > 2) {
        uint16_t original = (uint16_t)(p.payload[0] << 8 | p.payload[1]);
        frames.add(original, p.ts, p.marker, p.payload + 2, p.len - 2, now);
    } else if (p.pt == PT_OPUS && p.ssrc == their_audio && video_base >= 0) {
        if (audio_base < 0) {
            audio_base = (int64_t)(now - started) * PTS_PER_MS;
            audio_first = p.ts;
        }
        std::string opus = decrypt(false, p.payload, p.len);
        lock_guard l(&g_mtx);
        if (!opus.empty())
            sound.add((const uint8_t *)opus.data(), opus.size(), audio_base + OPUS_TO_PTS((uint32_t)(p.ts - audio_first)), *hls);
    }
}

void watch_session::receive_media(uint64_t now) {
    stream_rtp_packet_t p;
    while (stream_rtp_recv(rtp, &p) > 0) on_packet(p, now);
    std::vector<uint16_t> missing = frames.missing(now);
    if (!missing.empty() && their_video) stream_rtp_send_nack(rtp, their_video, missing.data(), missing.size());

    video_frame f;
    while (frames.next(now, f)) {
        std::string h264 = decrypt(true, (const uint8_t *)f.data.data(), f.data.size());
        if (h264.empty()) continue;
        have_keyframe = have_keyframe || is_keyframe(h264);
        if (!have_keyframe) continue;
        if (video_base < 0) {
            video_base = (int64_t)(now - started) * PTS_PER_MS;
            video_first = f.rtp_ts;
        }
        video_frames++;
        last_video_pts = video_base + (int64_t)(uint32_t)(f.rtp_ts - video_first);
        lock_guard l(&g_mtx);
        hls->video(h264, last_video_pts);
    }
    if (frames.take_lost()) ask_keyframe(now, KEYFRAME_NOW_MS);
    ask_keyframe(now, have_keyframe ? KEYFRAME_MS : KEYFRAME_NOW_MS);

    if (video_base < 0) return;
    lock_guard l(&g_mtx);
    sound.fill((int64_t)(now - started) * PTS_PER_MS - AUDIO_DELAY_PTS, *hls);
}

/* Returns what went wrong, or "" when it was stopped. */
std::string watch_session::watch() {
    started = last_heartbeat = last_report = now_ms();
    if (!connect()) return "Can't connect to the stream.";
    while (problem.empty()) {
        uint64_t now = now_ms();
        bool ready;
        {
            lock_guard l(&g_mtx);
            if (g_watch.id != req.id) return "";
            ready = hls->ready();
        }
        if (ready) set_state(req.id, "live");
        else if (now - started > 3 * ANSWER_MS) return "No picture came in. The streamer's app may use a format the PS5 can't play.";
        if (now - last_heartbeat >= heartbeat_ms) {
            last_heartbeat = now;
            ws_send_json(link.ws, {{"op", 3}, {"d", {{"t", now}, {"seq_ack", seq_ack}}}});
        }
        if (now - last_report >= 5000) {
            slog("[watch] %u packets, %u frames, %u undecrypted, keyframe=%d\n", packets, video_frames, undecrypted, have_keyframe);
            packets = video_frames = undecrypted = 0;
            last_report = now;
        }

        uint8_t type = 0, *buf = NULL;
        size_t len = 0;
        uint16_t code = 0;
        int rc = stream_ws_recv(link.ws, 5, &type, &buf, &len, &code);
        std::unique_ptr<uint8_t, void (*)(void *)> owner(buf, free);
        if (rc < 0) {
            slog("[watch] server closed the connection (%u)\n", (unsigned)code);
            return "The stream ended.";
        }
        if (rc > 0 && type == WS_OP_TEXT) on_message(json::parse((const char *)buf, (const char *)buf + len, nullptr, false));
        if (rc > 0 && type == WS_OP_BINARY && len >= 3) {
            seq_ack = buf[0] << 8 | buf[1];
            if (dave_link_binary(link, buf[2], buf + 3, len - 3)) last_keyframe_ask = 0;
        }
        if (rtp) receive_media(now);
    }
    return problem;
}

void watch_session::run() {
    std::string ended;
    try {
        ended = watch();
    } catch (const json::exception &e) {
        slog("[watch] unexpected message: %s\n", e.what());
        ended = "The stream's server sent something unexpected.";
    }
    if (!ended.empty()) set_state(req.id, "error", ended);
    slog("[watch] session over\n");
}

static void *watch_thread(void *arg) {
    std::unique_ptr<watch_session> session((watch_session *)arg);
    session->run();
    return NULL;
}

/* ---- Requests ---- */

bool watch_waiting(void) {
    lock_guard l(&g_mtx);
    if (g_watch.state != "asking") return false;
    if (now_ms() - g_watch.asked_ms <= ANSWER_MS) return true;
    g_watch.state = "error";
    g_watch.problem = "Discord didn't answer. You have to be in the call on this PS5.";
    slog("[watch] no answer from Discord\n");
    return false;
}

/* Call with g_mtx held, once an answer came in. */
static void start_when_complete(void) {
    if (g_watch.server_id.empty() || g_watch.endpoint.empty() || g_watch.state != "asking") return;
    g_watch.state = "connecting";
    g_hls = std::make_shared<hls_muxer>();
    watch_session *session = new watch_session(g_watch, g_hls);
    pthread_attr_t attr;
    pthread_t th;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 1024 * 1024);
    if (pthread_create(&th, &attr, watch_thread, session) != 0) {
        delete session;
        g_watch.state = "error";
        g_watch.problem = "Can't start watching.";
    }
    pthread_attr_destroy(&attr);
}

bool watch_on_create(const std::string &key, const std::string &server_id, const std::string &channel_id) {
    lock_guard l(&g_mtx);
    if (key.empty() || key != g_watch.key) return false;
    slog("[watch] STREAM_CREATE, server %s\n", server_id.empty() ? "missing" : "given");
    g_watch.server_id = server_id;
    g_watch.channel_id = channel_id;
    start_when_complete();
    return true;
}

bool watch_on_server(const std::string &key, const std::string &endpoint, const std::string &token) {
    lock_guard l(&g_mtx);
    if (key.empty() || key != g_watch.key) return false;
    slog("[watch] STREAM_SERVER_UPDATE, endpoint %s\n", endpoint.empty() ? "missing" : "given");
    g_watch.endpoint = endpoint;
    g_watch.token = token;
    start_when_complete();
    return true;
}

extern "C" int stream_watch_start(const char *request, char **out) {
    json req = json::parse(request ? request : "", nullptr, false);
    std::string key = chat_str(req, "key");
    char *ignored = NULL;
    stream_watch_stop(&ignored);
    free(ignored);
    {
        lock_guard l(&g_mtx);
        auto s = std::find_if(g_live.begin(), g_live.end(), [&](const auto &e) { return stream_key(e.first, e.second) == key; });
        if (s == g_live.end()) return chat_reply_error(out, 404, "This stream is over.");
        unsigned id = g_watch.id;
        g_watch = watch_request();
        g_watch.id = id + 1;
        g_watch.key = key;
        g_watch.user_id = s->first;
        g_watch.name = s->second.name;
        g_watch.state = "asking";
        g_watch.asked_ms = now_ms();
    }
    if (!stream_gw_bridge_request({{"op", 20}, {"d", {{"stream_key", key}}}})) {
        lock_guard l(&g_mtx);
        g_watch.state = "error";
        g_watch.problem = "You have to be in the call on this PS5.";
    }
    return stream_watch_status(out);
}

extern "C" int stream_watch_stop(char **out) {
    std::string key;
    {
        lock_guard l(&g_mtx);
        if (g_watch.state != "idle") key = g_watch.key;
        g_watch.id++;
        g_watch.key.clear();
        g_watch.state = "idle";
        g_watch.problem = "";
    }
    if (!key.empty()) stream_gw_bridge_request({{"op", 19}, {"d", {{"stream_key", key}}}});
    return stream_watch_status(out);
}

extern "C" int stream_watch_status(char **out) {
    lock_guard l(&g_mtx);
    return chat_reply(out, 200, {{"ok", true}, {"state", g_watch.state}, {"problem", g_watch.problem}, {"name", g_watch.name}});
}

extern "C" char *stream_watch_file(const char *name, size_t *len, const char **ctype) {
    std::string data;
    {
        lock_guard l(&g_mtx);
        if (!g_hls) return NULL;
        bool list = strncmp(name, "index.m3u8", 10) == 0;
        data = list ? g_hls->playlist() : g_hls->segment((uint32_t)strtoul(name, NULL, 10));
        *ctype = list ? "application/vnd.apple.mpegurl" : "video/mp2t";
    }
    char *copy = data.empty() ? NULL : (char *)malloc(data.size());
    if (copy) memcpy(copy, data.data(), data.size());
    *len = data.size();
    return copy;
}
