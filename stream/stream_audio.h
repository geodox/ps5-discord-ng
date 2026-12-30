#ifndef STREAM_AUDIO_H
#define STREAM_AUDIO_H

/* The console only lets the app in front be heard, which is ShellUI and never
 * the payload. ShellUI's one player refuses files without a picture, so audio
 * attachments are turned into a WebM video with a black one. */
#define STREAM_AUDIO_WEBM "/data/discord-ng/audio.webm"

#ifdef __cplusplus
extern "C" {
#endif

/* request is {"url": ...} for an attachment. Writes STREAM_AUDIO_WEBM. Same
 * calling convention as stream_chat.h. */
int stream_audio_convert(const char *request, char **out);

#ifdef __cplusplus
}
#endif

#endif
