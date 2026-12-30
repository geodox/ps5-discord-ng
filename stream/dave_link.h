#ifndef DAVE_LINK_H
#define DAVE_LINK_H

extern "C" {
#include "stream_dave.h"
#include "stream_ws.h"
}

#include <nlohmann/json.hpp>
#include <string>

/* The DAVE key exchange on a stream's voice WebSocket, the same for sending a
 * stream and watching one. */
struct dave_link {
    stream_ws_t *ws;
    stream_dave_t *dave;
    uint64_t group_id;
    std::string user_id;
    uint32_t video_ssrc, audio_ssrc;
};

void ws_send_json(stream_ws_t *ws, const nlohmann::json &j);

/* DAVE's group for a stream, from the IDs in STREAM_CREATE. */
uint64_t dave_group_id(const std::string &channel_id, const std::string &server_id);

/* After SESSION_DESCRIPTION. */
void dave_link_start(dave_link &l, uint16_t version);

/* Both return true when new keys are in use from now on, which needs a
 * keyframe. Messages that aren't about DAVE are ignored. */
bool dave_link_binary(dave_link &l, uint8_t op, const uint8_t *payload, size_t len);
bool dave_link_json(dave_link &l, int op, const nlohmann::json &d);

#endif
