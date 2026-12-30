#ifndef WATCH_H
#define WATCH_H

/* Watching another user's Go Live stream. ShellUI plays it as HLS from the
 * local web server. The HTTP calls follow stream_chat.h's convention. */

#ifdef __cplusplus
#include <nlohmann/json.hpp>
#include <string>

/* Feed voice states here to know who is live. */
void watch_voice_state(const nlohmann::json &state, const std::string &guild_id);

/* Gateway answers to our request. Return true if they were for it. */
bool watch_waiting(void);
bool watch_on_create(const std::string &key, const std::string &server_id, const std::string &channel_id);
bool watch_on_server(const std::string &key, const std::string &endpoint, const std::string &token);

extern "C" {
#endif

/* Streams in the call the user is in. */
int stream_watch_list(char **out);
/* request is {"key": ...} from the list. */
int stream_watch_start(const char *request, char **out);
int stream_watch_stop(char **out);
int stream_watch_status(char **out);

/* A file of the live playlist, malloc'd, or NULL. */
char *stream_watch_file(const char *name, size_t *len, const char **ctype);

#ifdef __cplusplus
}
#endif

#endif
