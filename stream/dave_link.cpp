#include "dave_link.h"

#include <cstdlib>
#include <cstring>
#include <vector>

using json = nlohmann::json;

void ws_send_json(stream_ws_t *ws, const json &j) {
    if (!ws) return;
    std::string s = j.dump();
    stream_ws_send_text(ws, s.c_str(), s.size());
}

/* Sends malloc'd DAVE data as a binary message and frees it. */
static void send_binary(stream_ws_t *ws, uint8_t op, uint8_t *payload, size_t len) {
    if (payload && len > 0) {
        std::vector<uint8_t> buf(1 + len);
        buf[0] = op;
        memcpy(buf.data() + 1, payload, len);
        stream_ws_send_binary(ws, buf.data(), buf.size());
    }
    free(payload);
}

uint64_t dave_group_id(const std::string &channel_id, const std::string &server_id) {
    if (!channel_id.empty()) return strtoull(channel_id.c_str(), NULL, 10);
    return server_id.empty() ? 0 : strtoull(server_id.c_str(), NULL, 10) - 1;
}

void dave_link_start(dave_link &l, uint16_t version) {
    uint8_t *kp = NULL;
    size_t len = 0;
    stream_dave_init(l.dave, version, l.group_id, l.user_id.c_str(), l.video_ssrc, l.audio_ssrc, &kp, &len);
    send_binary(l.ws, 26, kp, len);
}

static void send_ready(dave_link &l, uint16_t transition) {
    ws_send_json(l.ws, {{"op", 23}, {"d", {{"transition_id", transition}}}});
}

bool dave_link_binary(dave_link &l, uint8_t op, const uint8_t *payload, size_t len) {
    if (op == 25) {
        stream_dave_on_external_sender(l.dave, payload, len);
    } else if (op == 27) {
        uint8_t *cw = NULL;
        size_t cw_len = 0;
        stream_dave_on_proposals(l.dave, payload, len, &cw, &cw_len);
        send_binary(l.ws, 28, cw, cw_len);
    } else if (op == 29 || op == 30) {
        uint16_t transition = 0;
        int ready = 0, invalid = 0;
        auto process = op == 29 ? stream_dave_on_commit : stream_dave_on_welcome;
        process(l.dave, payload, len, &transition, &ready, &invalid);
        if (invalid) {
            ws_send_json(l.ws, {{"op", 31}, {"d", {{"transition_id", transition}}}});
            dave_link_start(l, 1);
        } else if (ready) {
            send_ready(l, transition);
        } else {
            return transition == 0;
        }
    }
    return false;
}

bool dave_link_json(dave_link &l, int op, const json &d) {
    if (op != 21 && op != 22 && op != 24) return false;
    uint16_t transition = (uint16_t)d.value("transition_id", 0), version = (uint16_t)d.value("protocol_version", 0);
    if (op == 21) {
        if (!stream_dave_prepare_transition(l.dave, transition, version)) return transition == 0;
        send_ready(l, transition);
        return false;
    }
    if (op == 22) {
        stream_dave_execute_transition(l.dave, transition);
        return true;
    }
    uint8_t *kp = NULL;
    size_t len = 0;
    stream_dave_prepare_epoch(l.dave, (uint16_t)d.value("epoch", 0), version, &kp, &len);
    send_binary(l.ws, 26, kp, len);
    return false;
}
