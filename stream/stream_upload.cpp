#include "stream_upload.h"
#include "stream_chat.h"

extern "C" {
#include "stream_log.h"
#include "stream_ws.h"
}

#include <algorithm>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using json = nlohmann::json;

#ifndef UPLOAD_DROP_DIR
#define UPLOAD_DROP_DIR "/data/discord-ng/uploads"
#endif
#define MAX_DEPTH 4
#define MAX_FILES 200

static const struct { const char *place, *dir; } ROOTS[] = {
    {"Uploads folder", UPLOAD_DROP_DIR},
    {"Captures", "/user/av_contents/photo"},
    {"Captures", "/user/av_contents/video"},
    {"USB drive", "/mnt/usb0"},
    {"USB drive", "/mnt/usb1"},
};

static const char *const MEDIA[] = {
    ".jpg", ".jpeg", ".png", ".gif", ".webp", ".mp4", ".webm", ".mov", ".mp3", ".ogg", ".opus", ".m4a", ".wav", ".flac",
};

struct media_file {
    std::string path, name, place;
    uint64_t size;
    time_t time;
};

struct upload_job {
    std::string channel, reply_to, path, name, token;
    json message;
    uint64_t size;
};

static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static bool g_active;
static std::string g_name, g_error;
static uint64_t g_total;
static volatile uint64_t g_sent;
static volatile int g_cancel;

static std::string base_name(const std::string &path) {
    return path.substr(path.rfind('/') + 1);
}

static bool is_media(const std::string &name) {
    size_t dot = name.rfind('.');
    if (dot == std::string::npos || name[0] == '.') return false;
    return std::any_of(std::begin(MEDIA), std::end(MEDIA),
                       [&](const char *ext) { return strcasecmp(name.c_str() + dot, ext) == 0; });
}

/* Links are skipped, so nothing outside the listed folders can be reached. */
static void find_media(const std::string &dir, const char *place, int depth, std::vector<media_file> &out) {
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    while (struct dirent *e = readdir(d)) {
        struct stat st;
        std::string name = e->d_name, path = dir + "/" + name;
        if (out.size() >= MAX_FILES) break;
        if (name[0] == '.' || lstat(path.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode) && depth < MAX_DEPTH) find_media(path, place, depth + 1, out);
        else if (S_ISREG(st.st_mode) && is_media(name)) out.push_back({path, name, place, (uint64_t)st.st_size, st.st_mtime});
    }
    closedir(d);
}

static std::vector<media_file> list_media(void) {
    std::vector<media_file> all;
    mkdir(UPLOAD_DROP_DIR, 0777);
    for (const auto &r : ROOTS) {
        std::vector<media_file> found;
        find_media(r.dir, r.place, 0, found);
        std::sort(found.begin(), found.end(), [](const media_file &a, const media_file &b) { return a.time > b.time; });
        all.insert(all.end(), found.begin(), found.end());
    }
    return all;
}

extern "C" int stream_upload_files(char **out) {
    json j = {{"ok", true}, {"folder", UPLOAD_DROP_DIR}, {"files", json::array()}};
    for (const media_file &f : list_media())
        j["files"].push_back({{"path", f.path}, {"name", f.name}, {"place", f.place}, {"size", f.size}});
    return chat_reply(out, 200, j);
}

/* Discord hands out a storage URL, the file goes there, and a message then
 * refers to it. Returns an error for the user, or "" when it was sent. */
static std::string run_upload(const upload_job &job) {
    json slot, body = {{"files", json::array({{{"id", "0"}, {"filename", job.name}, {"file_size", job.size}}})}};
    int status = chat_request("POST", "/api/v9/channels/" + job.channel + "/attachments", job.token, &body, slot);
    if (status == 400 || status == 413) return "Discord won't take this file. It's probably over your upload limit.";
    const json none = json::array(), &slots = slot.is_object() && slot.contains("attachments") ? slot["attachments"] : none;
    if (status != 200 || !slots.is_array() || slots.empty()) return chat_error_text(status);

    static const std::string HTTPS = "https://";
    std::string url = chat_str(slots[0], "upload_url"), stored = chat_str(slots[0], "upload_filename");
    size_t slash = url.find('/', HTTPS.size());
    if (url.rfind(HTTPS, 0) != 0 || slash == std::string::npos) return chat_error_text(0);

    int fd = open(job.path.c_str(), O_RDONLY);
    if (fd < 0) return "Can't read this file.";
    status = stream_https_put_file(url.substr(HTTPS.size(), slash - HTTPS.size()).c_str(), url.substr(slash).c_str(),
                                   fd, job.size, &g_sent, &g_cancel);
    close(fd);
    if (g_cancel) return "Upload cancelled.";
    if (status != 200) return "The upload was interrupted. Try again.";

    json message = job.message;
    message["attachments"] = json::array({{{"id", "0"}, {"filename", job.name}, {"uploaded_filename", stored}}});
    status = chat_post_message(job.channel, job.reply_to, job.token, message);
    return status == 200 ? "" : chat_error_text(status);
}

static void *upload_thread(void *arg) {
    upload_job *job = (upload_job *)arg;
    std::string error = run_upload(*job);
    slog("[chat] upload of %llu bytes %s\n", (unsigned long long)job->size, error.empty() ? "sent" : "failed");
    delete job;
    pthread_mutex_lock(&g_mtx);
    g_active = false;
    g_error = error;
    pthread_mutex_unlock(&g_mtx);
    return NULL;
}

static int start_upload(upload_job &job, const char *channel_id, const char *reply_to, char **out) {
    job.channel = channel_id;
    job.reply_to = reply_to ? reply_to : "";
    job.name = base_name(job.path);

    pthread_mutex_lock(&g_mtx);
    bool busy = g_active;
    if (!busy) {
        g_active = true;
        g_name = job.name;
        g_error = "";
        g_total = job.size;
        g_sent = 0;
        g_cancel = 0;
    }
    pthread_mutex_unlock(&g_mtx);
    if (busy) return chat_reply_error(out, 409, "Another file is still uploading.");

    pthread_t th;
    upload_job *owned = new upload_job(job);
    if (pthread_create(&th, NULL, upload_thread, owned) != 0) {
        delete owned;
        pthread_mutex_lock(&g_mtx);
        g_active = false;
        pthread_mutex_unlock(&g_mtx);
        return chat_reply_error(out, 500, "Can't start the upload.");
    }
    pthread_detach(th);
    return stream_upload_status(out);
}

extern "C" int stream_upload_start(const char *channel_id, const char *reply_to, const char *request, char **out) {
    upload_job job;
    int status = chat_check_send(channel_id, job.token, out);
    if (status != 200) return status;
    json req = json::parse(request ? request : "", nullptr, false);
    job.path = chat_str(req, "path");
    std::vector<media_file> files = list_media();
    auto file = std::find_if(files.begin(), files.end(), [&](const media_file &f) { return f.path == job.path; });
    if (file == files.end()) return chat_reply_error(out, 404, "This file is gone.");
    job.message = {{"content", chat_str(req, "content")}};
    job.size = file->size;
    return start_upload(job, channel_id, reply_to, out);
}

extern "C" int stream_upload_status(char **out) {
    pthread_mutex_lock(&g_mtx);
    json j = {{"ok", true}, {"active", g_active}, {"name", g_name}, {"sent", (uint64_t)g_sent}, {"total", g_total}, {"problem", g_error}};
    pthread_mutex_unlock(&g_mtx);
    return chat_reply(out, 200, j);
}

extern "C" int stream_upload_cancel(char **out) {
    g_cancel = 1;
    return stream_upload_status(out);
}
