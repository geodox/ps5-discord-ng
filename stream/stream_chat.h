#ifndef STREAM_CHAT_H
#define STREAM_CHAT_H

/* Discord text chat for Game Base: the text channels and DMs the account can
 * open, recent messages of the open channel, and sending. */

#ifdef __cplusplus
#include <nlohmann/json.hpp>
#include <string>

struct chat_message {
    std::string id;
    std::string author_id;
    std::string author;
    std::string avatar;
    std::string text;
    std::string time;
    nlohmann::json media;
    nlohmann::json reactions;
};

/* Returns j[key] when it is a string, "" otherwise. */
std::string chat_str(const nlohmann::json &j, const char *key);

/* Parses a message object from the gateway or the REST API. */
chat_message chat_parse_message(const nlohmann::json &d);

/* Feed every gateway dispatch event here. */
void chat_on_event(const std::string &evt, const nlohmann::json &d, const std::string &token);

/* Fills *out for the calls below and returns status. */
int chat_reply(char **out, int status, const nlohmann::json &j);
int chat_reply_error(char **out, int status, const char *message);

/* Signed-in Discord API call. Returns the HTTP status, with 204 as 200. */
int chat_request(const char *method, const std::string &path, const std::string &token,
                 const nlohmann::json *body, nlohmann::json &out);
const char *chat_error_text(int status);

/* Returns 200 and the token if the account can write in the channel, or
 * replies with the reason it can't. */
int chat_check_send(const char *channel_id, std::string &token, char **out);

/* Posts a message and adds it to the open channel. reply_to can be "". */
int chat_post_message(const std::string &channel, const std::string &reply_to, const std::string &token,
                      nlohmann::json message);

extern "C" {
#endif

/* Each call returns the HTTP status for the reply and a malloc'd JSON body in
 * *out (caller frees). All but the channel lists can block on Discord for seconds. */
int stream_chat_channels(char **out);
/* Voice and stage channels of one server, by category. */
int stream_chat_voice_channels(const char *guild_id, char **out);
/* before is a message ID to load older messages from, or "" for the latest. */
int stream_chat_messages(const char *channel_id, const char *before, char **out);
int stream_chat_send(const char *channel_id, const char *reply_to, const char *text, char **out);
/* emoji_id is "" for standard emoji. */
int stream_chat_react(const char *channel_id, const char *message_id, const char *emoji,
                      const char *emoji_id, int on, char **out);
/* GIFs matching query, or the trending ones when it is "". */
int stream_chat_gifs(const char *query, char **out);

#ifdef __cplusplus
}
#endif

#endif
