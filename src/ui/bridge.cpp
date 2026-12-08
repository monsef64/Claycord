/*
 * Claycord - a native Discord client written in C++.
 *
 * bridge.cpp - see bridge.hpp.
 */
#include "ui/bridge.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "config.hpp"
#include "net/discord.hpp"
#include "prefs.hpp"
#include "state.hpp"
#include "text.hpp"

namespace claycord {
namespace {

/* Rows handed to the list per rebuild. The engine keeps at most 400 per
 * channel; a screenful is what the window can draw, and rebuilding more than
 * that every 100 ms would copy text nobody sees. */
constexpr size_t kMaxRows = 200;

/* Slint's SharedString converts to a string_view, not to a std::string. */
std::string from_slint(std::string_view s) { return std::string(s); }

std::string str_of(const char *s) { return (s && s[0]) ? std::string(s) : std::string(); }

/* The first letter (one whole UTF-8 sequence) of a name, uppercased when it is
 * plain ASCII. */
std::string one_letter(const char *name) {
    if (!name || !name[0]) return "?";
    const char *p = name;
    while (*p == '@' || *p == '#' || *p == ' ') p++;
    if (!*p) return "?";
    unsigned char c = static_cast<unsigned char>(*p);
    int len = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : 4;
    std::string out(p, static_cast<size_t>(len));
    if (len == 1 && out[0] >= 'a' && out[0] <= 'z')
        out[0] = static_cast<char>(out[0] - 'a' + 'A');
    return out;
}

std::string person(const char *display, const char *username) {
    return str_of(prefs_person_name(display, username));
}

/* Message bodies arrive with Discord's custom-emoji markup in them. */
std::string readable(const char *content) {
    if (!content) return std::string();
    char buf[CONTENT_MAX + 1];
    text_emoji_rewrite(content, buf, static_cast<int>(sizeof buf));
    return std::string(buf);
}

/* ---- callbacks ---------------------------------------------------------- *
 * The engine's iterators are plain C function pointers with a void* context,
 * so the collectors are named functions with a small context struct rather
 * than lambdas. */

struct GuildCtx {
    std::vector<UiGuild> *rows;
    std::vector<int> *guild_indexes;   /* model index of each row */
    const char *selected_id;
    int current;                       /* row that is open, -1 for none */
    int first_server;                  /* model index of the first server */
    int index;
};

void collect_guild(const Guild *g, size_t index, void *ud) {
    auto *ctx = static_cast<GuildCtx *>(ud);
    if (g->is_dm) return;              /* the DM tile lives in the markup */
    if (ctx->first_server < 0) ctx->first_server = static_cast<int>(index);

    UiGuild row;
    row.id = slint::SharedString(g->id);
    row.name = slint::SharedString(g->name);
    row.initial = slint::SharedString(one_letter(g->name));
    row.tone = tone_for(g->id[0] ? g->id : g->name);
    /* Pictures come back with the image cache; until then the tile shows the
     * server's letter on its tone colour, which is also what Discord does for a
     * server without an icon. */
    row.has_icon = false;

    if (ctx->selected_id && ctx->selected_id[0] && strcmp(ctx->selected_id, g->id) == 0)
        ctx->current = static_cast<int>(ctx->rows->size());

    ctx->rows->push_back(std::move(row));
    ctx->guild_indexes->push_back(static_cast<int>(index));
}

struct ChannelCtx {
    std::vector<UiChannel> *rows;
    bool dm;
    int selected;
    int index;
};

void collect_channel(const Channel *c, size_t index, void *ud) {
    auto *ctx = static_cast<ChannelCtx *>(ud);
    UiChannel row;
    row.id = slint::SharedString(c->id);
    const std::string name = ctx->dm ? person(c->name, c->username) : str_of(c->name);
    row.name = slint::SharedString(name);
    const bool voice = (c->type == 2 || c->type == 13);
    row.sigil = slint::SharedString(voice ? "" : (ctx->dm ? "@" : "#"));
    row.active = static_cast<int>(index) == ctx->selected;
    ctx->rows->push_back(std::move(row));
}

struct MessageCtx {
    std::vector<UiMessage> *rows;
    bool display_names;
};

void collect_message(const Message *m, void *ud) {
    auto *ctx = static_cast<MessageCtx *>(ud);
    if (ctx->rows->size() >= kMaxRows) return;

    UiMessage row;
    row.id = slint::SharedString(m->id);
    const std::string author = person(m->author_name, m->author_username);
    row.author = slint::SharedString(author);
    /* Show the handle after the display name only when the two differ: next to
     * "sarah" the handle is noise, next to "Sarah" it is how you find her. */
    const bool show_handle = ctx->display_names && m->author_username[0] &&
                             strcmp(m->author_username, m->author_name) != 0;
    row.handle = slint::SharedString(show_handle ? std::string("@") + m->author_username
                                                 : std::string());
    row.initial = slint::SharedString(one_letter(m->author_name));
    row.tone = tone_for(m->author_id[0] ? m->author_id : m->author_name);
    row.time = slint::SharedString(clock_time(m->timestamp));
    row.text = slint::SharedString(readable(m->content));
    row.note = false;
    row.self = m->is_self;
    row.pending = m->pending;
    ctx->rows->push_back(std::move(row));
}

}   // namespace

int tone_for(const char *key) {
    unsigned int h = 2166136261u;   /* FNV-1a: stable across runs */
    for (const char *p = key; p && *p; p++) {
        h ^= static_cast<unsigned char>(*p);
        h *= 16777619u;
    }
    return static_cast<int>(h % 15u);
}

std::string clock_time(const char *timestamp) {
    if (!timestamp) return std::string();
    const char *t = strchr(timestamp, 'T');
    if (!t || strlen(t) < 6) return std::string();
    return std::string(t + 1, 5);
}

/* The window handle has no default constructor: it is built (and the markup's
 * instances made) here, before any member that might want it is touched. */
Bridge::Bridge() : ui_(AppWindow::create()) {
    wire_callbacks();
    refresh();
    seen_version_ = state_version();
    seen_logged_in_ = g_app.logged_in;
    seen_connecting_ = g_app.connecting;

    /* Ten times a second is plenty for a chat client: the engine bumps a
     * version counter, and nothing is rebuilt when it did not move. */
    tick_.start(slint::TimerMode::Repeated, std::chrono::milliseconds(100),
                [this] { on_tick(); });
}

Bridge::~Bridge() { tick_.stop(); }

void Bridge::set_theme(const std::string &name) {
    theme_ = name;
    Mode mode = Mode::Discord;
    if (name == "light") mode = Mode::Light;
    else if (name == "graphite") mode = Mode::Graphite;
    else if (name == "mono") mode = Mode::Mono;
    else if (name == "midnight") mode = Mode::Midnight;
    ui_->global<Theme>().set_mode(mode);
}

void Bridge::set_scale(float scale) {
    if (scale <= 0.0f) return;
    scale_ = scale;
    ui_->global<Theme>().set_scale(scale);
}

void Bridge::wire_callbacks() {
    ui_->on_sign_in([this] {
        const std::string token = from_slint(ui_->get_token_text());
        const std::string email = from_slint(ui_->get_email_text());
        const std::string password = from_slint(ui_->get_password_text());

        if (ui_->get_token_mode()) {
            if (token.empty()) {
                ui_->set_error_text(slint::SharedString("Paste a token first."));
                return;
            }
            fprintf(stderr, "claycord: signing in with a token (%zu characters)\n",
                    token.size());
            discord_login_token(token.c_str());
        } else {
            if (email.empty() || password.empty()) {
                ui_->set_error_text(
                    slint::SharedString("E-mail and password are both needed."));
                return;
            }
            fprintf(stderr, "claycord: signing in as %s\n", email.c_str());
            discord_login_credentials(email.c_str(), password.c_str(), nullptr);
        }
        ui_->set_error_text(slint::SharedString(""));
        ui_->set_busy(true);
        ui_->set_link(LinkState::Connecting);
        ui_->set_status_line(slint::SharedString("Contacting Discord…"));
    });

    ui_->on_use_token_mode([this](bool token_mode) {
        ui_->set_token_mode(token_mode);
        ui_->set_error_text(slint::SharedString(""));
    });

    ui_->on_pick_guild([this](int index) { select_guild(index); });
    ui_->on_pick_channel([this](int index) { select_channel(index); });
    ui_->on_send([this](const slint::SharedString &text) {
        send(from_slint(text));
    });
    ui_->on_load_older([this] { load_older(); });

    ui_->on_open_settings([this] {
        /* The settings sheet is the next screen to be rebuilt in Slint. Until
         * it exists, this button walks the palettes so the theme stays
         * reachable (and so the switch has something to do). */
        static const char *order[] = {"discord", "light", "graphite", "mono",
                                      "midnight"};
        size_t at = 0;
        for (size_t i = 0; i < 5; i++)
            if (theme_ == order[i]) at = i;
        set_theme(order[(at + 1) % 5]);
        fprintf(stderr, "claycord: palette -> %s\n", theme_.c_str());
    });
}

void Bridge::on_tick() {
    const unsigned long version = state_version();
    const bool logged_in = g_app.logged_in;
    const bool connecting = g_app.connecting;
    if (version == seen_version_ && logged_in == seen_logged_in_ &&
        connecting == seen_connecting_)
        return;

    const bool just_logged_in = logged_in && !seen_logged_in_;
    seen_version_ = version;
    seen_logged_in_ = logged_in;
    seen_connecting_ = connecting;

    if (just_logged_in) {
        /* First screen after a login: the DMs if the account has any, and the
         * history of whatever channel that opened. */
        if (!state_select_dm()) {
            std::vector<int> servers;
            state_for_each_guild(
                [](const Guild *g, size_t index, void *ud) {
                    if (!g->is_dm) static_cast<std::vector<int> *>(ud)->push_back(
                        static_cast<int>(index));
                },
                &servers);
            if (!servers.empty()) state_select_guild(servers.front());
        }
        char channel[32] = "";
        state_selected_channel_id(channel, sizeof channel);
        if (channel[0]) discord_fetch_messages(channel);
        ui_->set_busy(false);
        ui_->set_status_line(slint::SharedString(""));
    }

    refresh();
    seen_version_ = state_version();
}

void Bridge::refresh() {
    build_login();
    if (!g_app.logged_in) return;
    build_guilds();
    build_channels();
    build_header();
    build_messages();
}

void Bridge::build_login() {
    ui_->set_logged_in(g_app.logged_in);
    ui_->set_busy(g_app.connecting);
    ui_->set_user_name(slint::SharedString(person(g_app.user_name, g_app.user_name)));
    ui_->set_link(g_app.logged_in ? LinkState::Online
                 : g_app.connecting ? LinkState::Connecting
                                    : LinkState::Offline);

    std::string error;
    if (g_app.needs_mfa) error = "Two-factor code needed.";
    else if (g_app.error[0]) error = g_app.error;
    if (error != last_error_) {
        last_error_ = error;
        ui_->set_error_text(slint::SharedString(error));
    }
}

void Bridge::build_guilds() {
    std::vector<UiGuild> rows;
    std::vector<int> indexes;
    char selected_id[32] = "";
    state_selected_guild_id(selected_id, sizeof selected_id);

    GuildCtx ctx{&rows, &indexes, selected_id, -1, -1, 0};
    state_for_each_guild(collect_guild, &ctx);

    guild_indexes_ = indexes;
    first_server_ = ctx.first_server;
    ui_->set_guilds(std::make_shared<slint::VectorModel<UiGuild>>(std::move(rows)));
    ui_->set_dm_view(state_selected_is_dm());
    ui_->set_current_guild(state_selected_is_dm() ? -1 : ctx.current);
}

void Bridge::build_channels() {
    std::vector<UiChannel> rows;
    ChannelCtx ctx{&rows, state_selected_is_dm(), state_selected_channel(), 0};
    state_for_each_channel(collect_channel, &ctx);
    ui_->set_channels(std::make_shared<slint::VectorModel<UiChannel>>(std::move(rows)));
    ui_->set_current_channel(state_selected_channel());
}

void Bridge::build_header() {
    char name[USERNAME_MAX] = "";
    char topic[1024] = "";
    state_selected_channel_info(name, sizeof name, topic, sizeof topic);
    const bool dm = state_selected_is_dm();
    std::string title;
    if (dm) {
        char handle[USERNAME_MAX] = "";
        state_selected_channel_username(handle, sizeof handle);
        title = person(name, handle);
    } else {
        title = str_of(name);
    }
    if (title.empty()) title = dm ? "Direct Messages" : "No channel";

    ui_->set_dm_view(dm);
    ui_->set_channel_title(slint::SharedString(title));
    ui_->set_channel_topic(slint::SharedString(topic));
}

void Bridge::build_messages() {
    std::vector<UiMessage> rows;
    MessageCtx ctx{&rows, prefs_display_names()};
    state_for_each_message(collect_message, &ctx);

    if (rows.empty()) {
        UiMessage note;
        note.id = slint::SharedString("__note");
        note.author = slint::SharedString("");
        note.handle = slint::SharedString("");
        note.initial = slint::SharedString("");
        note.tone = 0;
        note.time = slint::SharedString("");
        note.note = true;
        note.self = false;
        note.pending = false;

        const bool dm = state_selected_is_dm();
        if (dm) {
            char name[USERNAME_MAX] = "";
            char handle[USERNAME_MAX] = "";
            state_selected_channel_name(name, sizeof name);
            state_selected_channel_username(handle, sizeof handle);
            std::string shown = person(name, handle);
            note.text = slint::SharedString(
                "This is the beginning of your direct messages with " +
                (shown.empty() ? std::string("them") : shown) + ".");
        } else {
            note.text = slint::SharedString("No messages in this channel yet.");
        }
        rows.push_back(note);
    }

    /* Scroll to the bottom for a new message or another channel - but not when
     * an older page just arrived: that would throw the reader to the end of the
     * channel they were reading backwards. */
    char channel[32] = "";
    state_selected_channel_id(channel, sizeof channel);
    const std::string newest =
        (!rows.empty() && !rows.back().note) ? from_slint(rows.back().id) : std::string();
    const bool follow = (std::string(channel) != last_channel_id_) || (newest != last_newest_id_);
    last_channel_id_ = channel;
    last_newest_id_ = newest;

    ui_->set_messages(std::make_shared<slint::VectorModel<UiMessage>>(std::move(rows)));
    ui_->set_can_load_older(true);
    if (follow) ui_->set_chat_scroll(1e7f);
}

void Bridge::select_guild(int index) {
    if (index < 0) {
        state_select_dm();
    } else if (static_cast<size_t>(index) < guild_indexes_.size()) {
        state_select_guild(guild_indexes_[static_cast<size_t>(index)]);
    }

    char guild[32] = "";
    state_selected_guild_id(guild, sizeof guild);
    if (guild[0] && strncmp(guild, "__", 2) != 0) discord_fetch_channels(guild);

    char channel[32] = "";
    state_selected_channel_id(channel, sizeof channel);
    if (channel[0]) discord_fetch_messages(channel);

    refresh();
    seen_version_ = state_version();
}

void Bridge::select_channel(int index) {
    state_select_channel(index);

    char channel[32] = "";
    state_selected_channel_id(channel, sizeof channel);
    if (channel[0]) {
        /* What was open before is now history nobody is reading: keep a
         * screenful, give the rest back. Opening it again re-fetches. */
        state_trim_other_channels(channel, 60);
        if (state_selected_message_count() == 0) discord_fetch_messages(channel);
    }

    refresh();
    seen_version_ = state_version();
}

void Bridge::send(const std::string &text) {
    char channel[32] = "";
    state_selected_channel_id(channel, sizeof channel);
    if (!channel[0] || text.empty()) return;

    char pending_id[32] = "";
    if (state_add_pending_message(channel, text.c_str(), nullptr, pending_id,
                                  sizeof pending_id)) {
        /* The row is on screen before the round trip; the network thread
         * replaces it with the server's own when the POST comes back. */
        discord_send_pending(channel, text.c_str(), nullptr, pending_id);
    } else {
        discord_send_message(channel, text.c_str());
    }

    ui_->set_composer_text(slint::SharedString(""));
    refresh();
    seen_version_ = state_version();
}

void Bridge::load_older() {
    /* The markup lowered can-load-older when it called us; keep it down until
     * the next rebuild, which happens when the page lands. */
    char channel[32] = "";
    state_selected_channel_id(channel, sizeof channel);
    if (!channel[0] || state_history_end(channel)) return;
    char before[32] = "";
    if (state_selected_oldest_message_id(before, sizeof before))
        discord_fetch_older(channel, before);
}

int Bridge::run() {
    /* show() + run_event_loop() rather than the deprecated ComponentHandle::run():
     * the window is created (and filled) before it is shown, so there is no
     * frame drawn with an empty sidebar. */
    ui_->show();
    slint::run_event_loop();
    ui_->hide();
    return 0;
}

}   // namespace claycord
