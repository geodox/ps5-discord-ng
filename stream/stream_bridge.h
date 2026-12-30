#ifndef STREAM_BRIDGE_H
#define STREAM_BRIDGE_H

#include <nlohmann/json.hpp>
#include <string>

/* Sends a gateway message through the PS5's own Discord client, the one that
 * is in the call. False when it isn't connected. */
bool stream_gw_bridge_request(const nlohmann::json &j);

/* The account and voice session of that client. */
void stream_gw_voice_identity(std::string &user_id, std::string &session_id);

#endif
