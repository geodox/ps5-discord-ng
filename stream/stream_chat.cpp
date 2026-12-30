#include "stream_chat.h"

extern "C" {
#include "discord_ident.h"
#include "stream_log.h"
#include "stream_ws.h"
}

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <pthread.h>
#include <time.h>
#include <vector>

using json = nlohmann::json;

#define MAX_MESSAGES     50
#define MAX_GIFS         24
#define MAX_BODY         (2u * 1024u * 1024u)
#define RESYNC_MS        20000u
#define RATE_LIMIT_MS    10000u
#define THUMB_W          640.0
#define THUMB_H          360.0
#define FULL_W           1920.0
#define FULL_H           1080.0
#define MAX_GIF_BYTES    (8 * 1024 * 1024)

#define PERM_ADMIN        (1ull << 3)
#define PERM_VIEW         (1ull << 10)
#define PERM_SEND         (1ull << 11)
#define PERM_READ_HISTORY (1ull << 16)

enum { CH_TEXT = 0, CH_DM = 1, CH_VOICE = 2, CH_GROUP_DM = 3, CH_CATEGORY = 4, CH_NEWS = 5, CH_STAGE = 13 };

struct chat_channel {
    std::string id;
    std::string name;
    std::string category_id;
    std::string category;
    int category_pos;
    int pos;
    bool can_send;
};

struct chat_guild {
    std::string id;
    std::string name;
    std::vector<chat_channel> channels;
    std::vector<chat_channel> voice;
};

struct chat_dm {
    std::string id;
    std::string name;
    std::string last_message;
};

/* The one channel being read. Gateway events keep it current and a refetch
 * every RESYNC_MS covers servers that don't push every message. */
struct open_channel {
    std::string id;
    std::vector<chat_message> messages;
    uint64_t next_fetch_ms = 0;
    int status = 0;
};

static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_fetch_mtx = PTHREAD_MUTEX_INITIALIZER;
static std::string g_token;
static std::string g_user_id;
static std::vector<chat_guild> g_guilds;
static std::vector<chat_dm> g_dms;
static open_channel g_open;

/* Role and channel names by ID, for mentions. Has its own lock because
 * messages are parsed both with and without g_mtx held. */
static pthread_mutex_t g_names_mtx = PTHREAD_MUTEX_INITIALIZER;
static std::map<std::string, std::string> g_names;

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

std::string chat_str(const json &j, const char *key) {
    if (!j.is_object()) return "";
    auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : "";
}

static int num(const json &j, const char *key, int def) {
    auto it = j.find(key);
    return it != j.end() && it->is_number() ? it->get<int>() : def;
}

static const json &list(const json &j, const char *key) {
    static const json empty = json::array();
    if (!j.is_object()) return empty;
    auto it = j.find(key);
    return it != j.end() && it->is_array() ? *it : empty;
}

static uint64_t perm_bits(const json &j, const char *key) {
    return strtoull(chat_str(j, key).c_str(), NULL, 10);
}

/* Discord IDs grow over time, so a longer or larger ID is newer. */
static bool id_less(const std::string &a, const std::string &b) {
    return a.size() != b.size() ? a.size() < b.size() : a < b;
}

static bool is_id(const char *s) {
    size_t n = s ? strspn(s, "0123456789") : 0;
    return n > 0 && n <= 20 && s[n] == '\0';
}

int chat_reply(char **out, int status, const json &j) {
    *out = strdup(j.dump(-1, ' ', false, json::error_handler_t::replace).c_str());
    return *out ? status : 500;
}

int chat_reply_error(char **out, int status, const char *message) {
    return chat_reply(out, status, {{"ok", false}, {"error", message}});
}

static std::string display_name(const json &user) {
    std::string name = chat_str(user, "global_name");
    return name.empty() ? chat_str(user, "username") : name;
}

/* ---- Messages ---- */

/* Turns the inside of a <...> tag into text, or returns "" if it isn't one of
 * Discord's mention or custom emoji tags. */
static std::string tag_text(const std::string &tag, const std::map<std::string, std::string> &users) {
    size_t colon = tag.find(':'), last = tag.rfind(':');
    if ((colon == 0 || tag.rfind("a:", 0) == 0) && last > colon && is_id(tag.c_str() + last + 1))
        return tag.substr(colon, last - colon + 1);

    static const struct { const char *prefix, *mark; bool user; } KINDS[] = {
        {"@&", "@", false}, {"@!", "@", true}, {"@", "@", true}, {"#", "#", false},
    };
    for (const auto &k : KINDS) {
        size_t n = strlen(k.prefix);
        if (tag.compare(0, n, k.prefix) != 0 || !is_id(tag.c_str() + n)) continue;
        lock_guard l(&g_names_mtx);
        const auto &names = k.user ? users : g_names;
        auto it = names.find(tag.substr(n));
        return k.mark + (it != names.end() ? it->second : std::string("unknown"));
    }
    return "";
}

static std::string readable_text(const std::string &raw, const json &mentions) {
    std::map<std::string, std::string> users;
    for (const json &u : mentions) {
        std::string nick = u.is_object() && u.contains("member") ? chat_str(u["member"], "nick") : "";
        users[chat_str(u, "id")] = nick.empty() ? display_name(u) : nick;
    }
    std::string out;
    for (size_t i = 0; i < raw.size(); i++) {
        size_t end = raw[i] == '<' ? raw.find('>', i) : std::string::npos;
        std::string text = end != std::string::npos ? tag_text(raw.substr(i + 1, end - i - 1), users) : "";
        if (text.empty()) {
            out += raw[i];
        } else {
            out += text;
            i = end;
        }
    }
    return out;
}

/* A copy of an attachment that Discord scales down to fit max_w x max_h. */
static json scaled(const std::string &url, int w, int h, double max_w, double max_h, const char *format) {
    double scale = std::min({1.0, max_w / w, max_h / h});
    int sw = std::max(1, (int)(w * scale)), sh = std::max(1, (int)(h * scale));
    return {{"w", sw}, {"h", sh},
            {"url", url + (url.find('?') == std::string::npos ? "?" : "&") + format +
                    "width=" + std::to_string(sw) + "&height=" + std::to_string(sh)}};
}

static json parse_attachment(const json &a) {
    std::string mime = chat_str(a, "content_type"), url = chat_str(a, "proxy_url");
    bool gif = mime == "image/gif";
    std::string kind = gif ? "gif" : mime.rfind("image/", 0) == 0 ? "image" : mime.rfind("video/", 0) == 0 ? "video"
                     : mime.rfind("audio/", 0) == 0 ? "audio" : "file";
    json m = {{"kind", kind}, {"name", chat_str(a, "filename")}};
    if (kind == "video" || kind == "audio") m[kind] = chat_str(a, "url");
    int w = num(a, "width", 0), h = num(a, "height", 0);
    if (kind == "file" || url.empty() || w <= 0 || h <= 0) return m;

    m["thumb"] = scaled(url, w, h, THUMB_W, THUMB_H, kind == "video" ? "format=jpeg&" : gif ? "format=png&" : "");
    if (kind == "image") m["full"] = scaled(url, w, h, FULL_W, FULL_H, "");
    if (gif && num(a, "size", 0) <= MAX_GIF_BYTES) m["gif"] = url;
    return m;
}

static bool replace_suffix(std::string &s, const std::string &from, const std::string &to) {
    if (s.size() < from.size() || s.compare(s.size() - from.size(), from.size(), from) != 0) return false;
    s.replace(s.size() - from.size(), from.size(), to);
    return true;
}

/* GIF links arrive as MP4. Tenor and Giphy serve the same clip as a GIF, and
 * Tenor's "AAAAM" variant is a small one. */
static std::string gif_from_mp4(std::string url) {
    if (!replace_suffix(url, ".mp4", ".gif")) return "";
    size_t tag = url.find("AAAPo/");
    if (url.find("tenor.com/") != std::string::npos && tag != std::string::npos) return url.replace(tag, 5, "AAAAM");
    return url.find("giphy.com/") != std::string::npos ? url : "";
}

struct embed_image {
    std::string url;
    int w, h;
};

static embed_image find_image(const json &e, const char *key) {
    if (!e.is_object() || !e.contains(key) || !e[key].is_object()) return {"", 0, 0};
    const json &i = e[key];
    embed_image out = {chat_str(i, "proxy_url"), num(i, "width", 0), num(i, "height", 0)};
    if (out.w <= 0 || out.h <= 0) out.url = "";
    return out;
}

/* Linked GIFs, pictures and videos look like uploads. Any other link with a
 * title becomes a card. Returns null when there is nothing to show. */
static json parse_embed(const json &e) {
    std::string type = chat_str(e, "type"), link = chat_str(e, "url"), title = chat_str(e, "title");
    embed_image image = find_image(e, "thumbnail"), video = find_image(e, "video");
    if (image.url.empty()) image = find_image(e, "image");
    if (type == "gifv" && (!e.contains("video") || !e["video"].is_object())) type = "image";
    json m = {{"kind", "link"}, {"name", title}};

    if (type == "gifv" || type == "image") {
        std::string path = link.substr(0, link.find('?')), gif;
        if (type == "gifv") gif = gif_from_mp4(chat_str(e["video"], "url"));
        else if (replace_suffix(path, ".gif", "")) gif = image.url;
        m = {{"kind", type == "gifv" || !gif.empty() ? "gif" : "image"}, {"name", link}};
        if (!gif.empty()) m["gif"] = gif;
        else if (type == "gifv") m["video"] = video.url.empty() ? chat_str(e["video"], "url") : video.url;
    } else if (type == "video" && !video.url.empty()) {
        m = {{"kind", "video"}, {"name", link}, {"video", video.url}};
        if (image.url.empty()) {
            m["thumb"] = scaled(video.url, video.w, video.h, THUMB_W, THUMB_H, "format=jpeg&");
            return m;
        }
    } else if (title.empty()) {
        return nullptr;
    } else {
        m["site"] = e.contains("provider") ? chat_str(e["provider"], "name") : "";
        m["about"] = chat_str(e, "description");
    }

    if (image.url.empty()) return m["kind"] == "link" ? m : json();
    m["thumb"] = scaled(image.url, image.w, image.h, THUMB_W, THUMB_H, m.contains("gif") ? "format=png&" : "");
    if (m["kind"] == "image" || m["kind"] == "link") m["full"] = scaled(image.url, image.w, image.h, FULL_W, FULL_H, "");
    return m;
}

static json parse_reaction(const json &r) {
    json e = r.is_object() && r.contains("emoji") ? r["emoji"] : json::object();
    return {{"emoji", chat_str(e, "name")}, {"id", chat_str(e, "id")}, {"count", r.is_object() ? num(r, "count", 0) : 0},
            {"me", r.is_object() && r.value("me", json()) == true}};
}

chat_message chat_parse_message(const json &d) {
    chat_message m;
    m.id = chat_str(d, "id");
    m.text = readable_text(chat_str(d, "content"), list(d, "mentions"));
    m.time = chat_str(d, "timestamp");
    m.media = json::array();
    m.reactions = json::array();
    if (d.contains("author")) {
        const json &a = d["author"];
        std::string hash = chat_str(a, "avatar");
        m.author_id = chat_str(a, "id");
        m.author = display_name(a);
        if (!hash.empty() && !m.author_id.empty())
            m.avatar = "https://cdn.discordapp.com/avatars/" + m.author_id + "/" + hash + ".png?size=64";
    }
    std::string nick = d.contains("member") ? chat_str(d["member"], "nick") : "";
    if (!nick.empty()) m.author = nick;
    if (m.author.empty()) m.author = "Discord";

    for (const json &a : list(d, "attachments")) m.media.push_back(parse_attachment(a));
    for (const json &r : list(d, "reactions")) m.reactions.push_back(parse_reaction(r));
    for (const json &e : list(d, "embeds")) {
        json media = parse_embed(e);
        if (media.is_null()) continue;
        bool only_link = m.text.rfind("http", 0) == 0 && m.text.find_first_of(" \n") == std::string::npos;
        if (only_link && media["kind"] != "link") m.text = "";
        m.media.push_back(media);
    }
    if (!m.text.empty() || !m.media.empty()) return m;

    static const struct { const char *key, *label; } PLACEHOLDERS[] = {
        {"sticker_items", "[Sticker]"}, {"embeds", "[Embed]"},
    };
    for (const auto &p : PLACEHOLDERS) {
        if (!list(d, p.key).empty()) {
            m.text = p.label;
            break;
        }
    }
    return m;
}

/* Inserts or replaces a message in the open channel. Call with g_mtx held. */
static void store_message(const chat_message &m) {
    auto &v = g_open.messages;
    auto it = std::lower_bound(v.begin(), v.end(), m,
                               [](const chat_message &a, const chat_message &b) { return id_less(a.id, b.id); });
    if (it != v.end() && it->id == m.id) *it = m;
    else v.insert(it, m);
    if (v.size() > MAX_MESSAGES) v.erase(v.begin());
}

static void on_message(const json &d) {
    std::string channel = chat_str(d, "channel_id");
    lock_guard l(&g_mtx);
    for (chat_dm &dm : g_dms) {
        if (dm.id == channel) dm.last_message = chat_str(d, "id");
    }
    if (channel == g_open.id) store_message(chat_parse_message(d));
}

/* Edits can arrive without the author or content, so refetch instead of patching. */
static void on_message_update(const json &d) {
    lock_guard l(&g_mtx);
    if (chat_str(d, "channel_id") == g_open.id) g_open.next_fetch_ms = std::min(g_open.next_fetch_ms, now_ms() + 2000u);
}

static void on_message_delete(const json &d) {
    std::string id = chat_str(d, "id");
    lock_guard l(&g_mtx);
    if (chat_str(d, "channel_id") != g_open.id) return;
    auto &v = g_open.messages;
    v.erase(std::remove_if(v.begin(), v.end(), [&](const chat_message &m) { return m.id == id; }), v.end());
}

static void on_reaction(const json &d, int step) {
    json changed = parse_reaction(d);
    lock_guard l(&g_mtx);
    if (chat_str(d, "channel_id") != g_open.id) return;
    for (chat_message &m : g_open.messages) {
        if (m.id != chat_str(d, "message_id")) continue;
        auto it = std::find_if(m.reactions.begin(), m.reactions.end(), [&](const json &r) {
            return r["id"] == changed["id"] && (r["id"] != "" || r["emoji"] == changed["emoji"]);
        });
        if (it == m.reactions.end()) {
            if (step < 0) return;
            m.reactions.push_back(changed);
            it = m.reactions.end() - 1;
        }
        json &r = *it;
        r["count"] = r["count"].get<int>() + step;
        if (chat_str(d, "user_id") == g_user_id) r["me"] = step > 0;
        if (r["count"] <= 0) m.reactions.erase(it);
        return;
    }
}

static void on_reaction_add(const json &d) { on_reaction(d, 1); }
static void on_reaction_remove(const json &d) { on_reaction(d, -1); }

/* ---- Channel list ---- */

/* Discord's documented order: base roles, then the channel's @everyone
 * overwrite, then all role overwrites together, then the member's own. */
static uint64_t channel_perms(const json &ch, uint64_t base, const std::string &guild_id,
                              const std::vector<std::string> &roles, const std::string &user_id) {
    if (base & PERM_ADMIN) return ~0ull;
    uint64_t deny[3] = {0}, allow[3] = {0};
    for (const json &o : list(ch, "permission_overwrites")) {
        std::string id = chat_str(o, "id");
        int step = id == guild_id ? 0 : id == user_id ? 2 : 1;
        if (step == 1 && std::find(roles.begin(), roles.end(), id) == roles.end()) continue;
        deny[step] |= perm_bits(o, "deny");
        allow[step] |= perm_bits(o, "allow");
    }
    for (int i = 0; i < 3; i++) base = (base & ~deny[i]) | allow[i];
    return base;
}

static std::vector<std::string> own_roles(const json &members, const std::string &user_id) {
    std::vector<std::string> roles;
    for (const json &m : members) {
        std::string id = chat_str(m, "user_id");
        if (id.empty() && m.contains("user")) id = chat_str(m["user"], "id");
        if (id != user_id) continue;
        for (const json &r : list(m, "roles")) {
            if (r.is_string()) roles.push_back(r.get<std::string>());
        }
    }
    return roles;
}

static chat_guild parse_guild(const json &g, const json &members, const std::string &user_id) {
    const json &props = g.contains("properties") ? g["properties"] : g;
    chat_guild out;
    out.id = chat_str(g, "id");
    out.name = chat_str(props, "name");

    std::vector<std::string> roles = own_roles(members, user_id);
    uint64_t base = chat_str(props, "owner_id") == user_id ? PERM_ADMIN : 0;
    for (const json &r : list(g, "roles")) {
        std::string id = chat_str(r, "id");
        if (id == out.id || std::find(roles.begin(), roles.end(), id) != roles.end()) base |= perm_bits(r, "permissions");
    }

    std::map<std::string, std::string> names;
    for (const json &r : list(g, "roles")) names[chat_str(r, "id")] = chat_str(r, "name");

    std::map<std::string, const json *> categories;
    for (const json &ch : list(g, "channels")) {
        if (num(ch, "type", -1) == CH_CATEGORY) categories[chat_str(ch, "id")] = &ch;
    }
    for (const json &ch : list(g, "channels")) {
        int type = num(ch, "type", -1);
        uint64_t perms = channel_perms(ch, base, out.id, roles, user_id);
        if (!(perms & PERM_VIEW)) continue;
        names[chat_str(ch, "id")] = chat_str(ch, "name");
        bool voice = type == CH_VOICE || type == CH_STAGE;
        bool text = (type == CH_TEXT || type == CH_NEWS) && (perms & PERM_READ_HISTORY);
        if (!voice && !text) continue;
        auto cat = categories.find(chat_str(ch, "parent_id"));
        bool has_cat = cat != categories.end();
        (voice ? out.voice : out.channels).push_back({chat_str(ch, "id"), chat_str(ch, "name"),
                                has_cat ? chat_str(*cat->second, "id") : "", has_cat ? chat_str(*cat->second, "name") : "",
                                has_cat ? num(*cat->second, "position", 0) : -1,
                                num(ch, "position", 0), (perms & PERM_SEND) != 0});
    }
    auto discord_order = [](const chat_channel &a, const chat_channel &b) {
        if (a.category_pos != b.category_pos) return a.category_pos < b.category_pos;
        if (a.pos != b.pos) return a.pos < b.pos;
        return id_less(a.id, b.id);
    };
    std::sort(out.channels.begin(), out.channels.end(), discord_order);
    std::sort(out.voice.begin(), out.voice.end(), discord_order);
    lock_guard l(&g_names_mtx);
    for (const auto &n : names) g_names[n.first] = n.second;
    return out;
}

/* users maps IDs to names for payloads that only carry recipient_ids. */
static bool parse_dm(const json &ch, const std::map<std::string, std::string> &users, chat_dm &out) {
    int type = num(ch, "type", -1);
    if (type != CH_DM && type != CH_GROUP_DM) return false;
    out.id = chat_str(ch, "id");
    out.last_message = chat_str(ch, "last_message_id");
    out.name = chat_str(ch, "name");
    if (!out.name.empty()) return true;

    std::vector<std::string> names;
    for (const json &u : list(ch, "recipients")) names.push_back(display_name(u));
    for (const json &id : list(ch, "recipient_ids")) {
        auto it = id.is_string() ? users.find(id.get<std::string>()) : users.end();
        if (it != users.end()) names.push_back(it->second);
    }
    for (const std::string &n : names) out.name += (out.name.empty() ? "" : ", ") + n;
    if (out.name.empty()) out.name = "Direct message";
    return true;
}

static void on_ready(const json &d, const std::string &token) {
    std::string user_id = d.contains("user") ? chat_str(d["user"], "id") : "";
    std::map<std::string, std::string> users;
    for (const json &u : list(d, "users")) users[chat_str(u, "id")] = display_name(u);

    std::vector<chat_dm> dms;
    for (const json &ch : list(d, "private_channels")) {
        chat_dm dm;
        if (parse_dm(ch, users, dm)) dms.push_back(std::move(dm));
    }

    /* merged_members[i] holds the member entries for guilds[i]. */
    const json &raw = list(d, "guilds"), &merged = list(d, "merged_members");
    std::vector<chat_guild> guilds;
    for (size_t i = 0; i < raw.size(); i++) {
        const json &members = i < merged.size() ? merged[i] : list(raw[i], "members");
        guilds.push_back(parse_guild(raw[i], members, user_id));
    }

    lock_guard l(&g_mtx);
    g_token = token;
    g_user_id = user_id;
    g_guilds = std::move(guilds);
    g_dms = std::move(dms);
    g_open = open_channel();
}

static void on_guild_create(const json &d) {
    lock_guard l(&g_mtx);
    chat_guild g = parse_guild(d, list(d, "members"), g_user_id);
    auto it = std::find_if(g_guilds.begin(), g_guilds.end(), [&](const chat_guild &x) { return x.id == g.id; });
    if (it != g_guilds.end()) *it = std::move(g);
    else g_guilds.push_back(std::move(g));
}

static void on_channel_create(const json &d) {
    chat_dm dm;
    if (!parse_dm(d, {}, dm)) return;
    lock_guard l(&g_mtx);
    auto same = [&](const chat_dm &x) { return x.id == dm.id; };
    if (std::none_of(g_dms.begin(), g_dms.end(), same)) g_dms.push_back(std::move(dm));
}

void chat_on_event(const std::string &evt, const json &d, const std::string &token) {
    static const std::map<std::string, void (*)(const json &)> HANDLERS = {
        {"GUILD_CREATE", on_guild_create},     {"CHANNEL_CREATE", on_channel_create},
        {"MESSAGE_CREATE", on_message},        {"MESSAGE_UPDATE", on_message_update},
        {"MESSAGE_DELETE", on_message_delete}, {"MESSAGE_REACTION_ADD", on_reaction_add},
        {"MESSAGE_REACTION_REMOVE", on_reaction_remove},
    };
    if (evt == "READY") {
        on_ready(d, token);
        return;
    }
    auto it = HANDLERS.find(evt);
    if (it != HANDLERS.end()) it->second(d);
}

/* ---- Requests from the UI ---- */

static const chat_channel *find_channel(const std::string &id) {
    for (const chat_guild &g : g_guilds) {
        for (const chat_channel &c : g.channels) {
            if (c.id == id) return &c;
        }
    }
    return NULL;
}

/* Call with g_mtx held. */
static bool can_open(const std::string &id) {
    return find_channel(id) || std::any_of(g_dms.begin(), g_dms.end(), [&](const chat_dm &dm) { return dm.id == id; });
}

int chat_request(const char *method, const std::string &path, const std::string &token, const json *body, json &out) {
    std::string hdrs = std::string("Origin: https://discord.com\r\nReferer: https://discord.com/channels/@me\r\n") +
                       dng_ident_rest_headers() + "Authorization: " + token + "\r\n" +
                       (body ? "Content-Type: application/json\r\n" : "");
    std::string payload = body ? body->dump(-1, ' ', false, json::error_handler_t::replace) : "";
    char *resp = NULL;
    int status = stream_https_request("discord.com", method, path.c_str(), hdrs.c_str(),
                                      payload.c_str(), &resp, MAX_BODY);
    out = json::parse(resp ? resp : "", nullptr, false);
    free(resp);
    if (status == 204) status = 200;
    if (status != 200) slog("[chat] %s failed (HTTP %d)\n", method, status);
    return status;
}

const char *chat_error_text(int status) {
    static const std::map<int, const char *> TEXT = {
        {-1, "Can't reach Discord. Check the network and try again."},
        {401, "Your Discord sign-in expired. Sign in again."},
        {403, "You don't have permission to do that here."},
        {404, "This channel or message no longer exists."},
        {429, "Discord asked us to slow down. Try again in a few seconds."},
    };
    auto it = TEXT.find(status);
    return it != TEXT.end() ? it->second : "Discord refused the request.";
}

static json message_json(const chat_message &m) {
    return {{"id", m.id}, {"author", m.author}, {"author_id", m.author_id}, {"avatar", m.avatar}, {"text", m.text},
            {"time", m.time}, {"me", m.author_id == g_user_id}, {"media", m.media}, {"reactions", m.reactions}};
}

static std::string messages_path(const std::string &channel) {
    return "/api/v9/channels/" + channel + "/messages?limit=" + std::to_string(MAX_MESSAGES);
}

/* Older pages aren't kept here, the chat screen holds on to what it has. */
static int older_messages(const std::string &channel, const std::string &before, char **out) {
    std::string token;
    {
        lock_guard l(&g_mtx);
        token = g_token;
    }
    json got, j = {{"ok", true}, {"messages", json::array()}};
    int status = chat_request("GET", messages_path(channel) + "&before=" + before, token, NULL, got);
    if (status != 200 || !got.is_array()) return chat_reply_error(out, 502, chat_error_text(status));
    lock_guard l(&g_mtx);
    for (auto it = got.rbegin(); it != got.rend(); ++it) j["messages"].push_back(message_json(chat_parse_message(*it)));
    j["more"] = got.size() == MAX_MESSAGES;
    return chat_reply(out, 200, j);
}

static void refresh_messages(const std::string &id) {
    lock_guard fetch(&g_fetch_mtx);
    std::string token;
    {
        lock_guard l(&g_mtx);
        if (g_open.id != id) {
            g_open = open_channel();
            g_open.id = id;
        }
        if (now_ms() < g_open.next_fetch_ms) return;
        g_open.next_fetch_ms = now_ms() + RESYNC_MS;
        token = g_token;
    }
    json got;
    int status = chat_request("GET", messages_path(id), token, NULL, got);
    lock_guard l(&g_mtx);
    if (g_open.id != id) return;
    g_open.status = status;
    if (status != 200 || !got.is_array()) {
        g_open.next_fetch_ms = now_ms() + RATE_LIMIT_MS;
        return;
    }
    g_open.messages.clear();
    for (const json &m : got) store_message(chat_parse_message(m));
}

extern "C" int stream_chat_channels(char **out) {
    json j = {{"ok", true}, {"dms", json::array()}, {"guilds", json::array()}};
    lock_guard l(&g_mtx);
    std::vector<chat_dm> dms = g_dms;
    std::sort(dms.begin(), dms.end(),
              [](const chat_dm &a, const chat_dm &b) { return id_less(b.last_message, a.last_message); });
    for (const chat_dm &dm : dms) j["dms"].push_back({{"id", dm.id}, {"name", dm.name}});
    for (const chat_guild &g : g_guilds) {
        json channels = json::array();
        for (const chat_channel &c : g.channels)
            channels.push_back({{"id", c.id}, {"name", c.name}, {"category", c.category}, {"can_send", c.can_send}});
        if (!channels.empty()) j["guilds"].push_back({{"id", g.id}, {"name", g.name}, {"channels", channels}});
    }
    return chat_reply(out, 200, j);
}

extern "C" int stream_chat_voice_channels(const char *guild_id, char **out) {
    lock_guard l(&g_mtx);
    auto g = std::find_if(g_guilds.begin(), g_guilds.end(), [&](const chat_guild &x) { return x.id == guild_id; });
    if (g == g_guilds.end()) return chat_reply_error(out, 404, "Unknown server.");
    json categories = json::array();
    for (const chat_channel &c : g->voice) {
        if (categories.empty() || categories.back()["id"] != c.category_id)
            categories.push_back({{"id", c.category_id}, {"name", c.category}, {"channels", json::array()}});
        categories.back()["channels"].push_back({{"id", c.id}, {"name", c.name}});
    }
    return chat_reply(out, 200, {{"ok", true}, {"has_text", !g->channels.empty()}, {"categories", categories}});
}

extern "C" int stream_chat_messages(const char *channel_id, const char *before, char **out) {
    if (!is_id(channel_id)) return chat_reply_error(out, 400, "Bad channel.");
    {
        lock_guard l(&g_mtx);
        if (!can_open(channel_id)) return chat_reply_error(out, 404, chat_error_text(404));
    }
    if (is_id(before)) return older_messages(channel_id, before, out);
    refresh_messages(channel_id);

    lock_guard l(&g_mtx);
    if (g_open.id != channel_id) return chat_reply_error(out, 409, "Another channel was opened.");
    if (g_open.status != 200 && g_open.messages.empty()) return chat_reply_error(out, 502, chat_error_text(g_open.status));
    json j = {{"ok", true}, {"messages", json::array()}};
    for (const chat_message &m : g_open.messages) j["messages"].push_back(message_json(m));
    return chat_reply(out, 200, j);
}

int chat_check_send(const char *channel_id, std::string &token, char **out) {
    if (!is_id(channel_id)) return chat_reply_error(out, 400, "Bad channel.");
    lock_guard l(&g_mtx);
    if (!can_open(channel_id)) return chat_reply_error(out, 404, chat_error_text(404));
    const chat_channel *c = find_channel(channel_id);
    if (c && !c->can_send) return chat_reply_error(out, 403, "You can't send messages in this channel.");
    token = g_token;
    return 200;
}

/* Never retried here: a lost reply could mean the message was already posted. */
int chat_post_message(const std::string &channel, const std::string &reply_to, const std::string &token, json message) {
    json sent;
    if (is_id(reply_to.c_str())) message["message_reference"] = {{"channel_id", channel}, {"message_id", reply_to}};
    int status = chat_request("POST", "/api/v9/channels/" + channel + "/messages", token, &message, sent);
    if (status != 200) return status;
    lock_guard l(&g_mtx);
    if (g_open.id == channel && sent.is_object()) store_message(chat_parse_message(sent));
    return 200;
}

extern "C" int stream_chat_send(const char *channel_id, const char *reply_to, const char *text, char **out) {
    std::string token;
    int status = chat_check_send(channel_id, token, out);
    if (status != 200) return status;
    if (!text || strspn(text, " \t\r\n") == strlen(text)) return chat_reply_error(out, 400, "The message is empty.");
    status = chat_post_message(channel_id, reply_to ? reply_to : "", token, {{"content", text}, {"tts", false}});
    return status == 200 ? chat_reply(out, 200, {{"ok", true}}) : chat_reply_error(out, 502, chat_error_text(status));
}

static std::string url_encode(const std::string &s) {
    static const char HEX[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (isalnum(c) || c == '_') out += (char)c;
        else out += {'%', HEX[c >> 4], HEX[c & 15]};
    }
    return out;
}

extern "C" int stream_chat_react(const char *channel_id, const char *message_id, const char *emoji,
                                 const char *emoji_id, int on, char **out) {
    if (!is_id(channel_id) || !is_id(message_id) || !emoji || !emoji[0]) return chat_reply_error(out, 400, "Bad reaction.");
    std::string token;
    {
        lock_guard l(&g_mtx);
        if (!can_open(channel_id)) return chat_reply_error(out, 404, chat_error_text(404));
        token = g_token;
    }
    std::string name = is_id(emoji_id) ? std::string(emoji) + ":" + emoji_id : emoji;
    json ignored;
    int status = chat_request(on ? "PUT" : "DELETE", std::string("/api/v9/channels/") + channel_id + "/messages/" +
                                 message_id + "/reactions/" + url_encode(name) + "/@me", token, NULL, ignored);
    return status == 200 ? chat_reply(out, 200, {{"ok", true}}) : chat_reply_error(out, 502, chat_error_text(status));
}

extern "C" int stream_chat_gifs(const char *query, char **out) {
    std::string token, path = "/api/v9/gifs/";
    {
        lock_guard l(&g_mtx);
        token = g_token;
    }
    path += query && query[0] ? "search?q=" + url_encode(query) + "&" : "trending-gifs?";
    json got, j = {{"ok", true}, {"gifs", json::array()}};
    int status = chat_request("GET", path + "media_format=gif&provider=tenor&locale=en-US", token, NULL, got);
    if (status != 200 || !got.is_array()) return chat_reply_error(out, 502, chat_error_text(status));
    for (const json &g : got) {
        if (j["gifs"].size() == MAX_GIFS) break;
        std::string url = chat_str(g, "url"), src = chat_str(g, "src");
        if (!url.empty() && !src.empty()) j["gifs"].push_back({{"url", url}, {"gif", src}, {"title", chat_str(g, "title")}});
    }
    return chat_reply(out, 200, j);
}
