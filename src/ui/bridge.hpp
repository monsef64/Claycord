/*
 * Claycord - a native Discord client written in C++.
 *
 * bridge.hpp - the one place where the engine and the window meet.
 *
 * The engine (src/state.cpp, src/net/*) is a plain C++ model owned by the
 * network thread: it answers callbacks under its own lock and bumps a version
 * counter whenever anything changes. The window is Slint markup (ui/*.slint)
 * and knows nothing about any of that. This class sits between them:
 *
 *   model  -> window   a timer on the UI thread polls the version counter and
 *                      rebuilds the row vectors only when something changed;
 *   window -> model    the callbacks in ui/app.slint become engine calls.
 *
 * Nothing is ever called into Slint from the network thread: Slint properties
 * may only be touched from the thread that runs the event loop, and polling a
 * version counter is cheaper than marshalling every update.
 */
#ifndef CLAYCORD_UI_BRIDGE_HPP
#define CLAYCORD_UI_BRIDGE_HPP

#include <memory>
#include <string>
#include <vector>

#include "app_ui.hpp"   /* generated from ui/app.slint by slint-compiler */

namespace claycord {

class Bridge {
public:
    Bridge();
    ~Bridge();

    Bridge(const Bridge &) = delete;
    Bridge &operator=(const Bridge &) = delete;

    /* Show the window and run the Slint event loop until it is closed. */
    int run();

    /* Hand the engine's state to the window once, right now. Public so the
     * headless checks (--self-test) can drive the same mapping code the window
     * uses without opening a window. */
    void refresh();

    /* The theme to start with: "discord" (default), "light", "graphite",
     * "mono", "midnight". Unknown names are ignored. */
    void set_theme(const std::string &name);

    /* Scale for every metric in the markup (--scale, CLAYCORD_SCALE). */
    void set_scale(float scale);

private:
    void wire_callbacks();
    void on_tick();

    /* Rebuild one part of the model. */
    void build_guilds();
    void build_channels();
    void build_messages();
    void build_header();
    void build_login();

    void select_channel(int index);
    void select_guild(int index);
    void send(const std::string &text);
    void load_older();

    slint::ComponentHandle<AppWindow> ui_;
    slint::Timer tick_;
    unsigned long seen_version_ = 0;
    bool seen_logged_in_ = false;
    bool seen_connecting_ = false;
    std::string theme_ = "discord";
    float scale_ = 0.0f;
    /* Model index of each server row, so a click can select the guild behind
     * it without searching again. */
    std::vector<int> guild_indexes_;
    int first_server_ = -1;
    /* What the transcript showed last time, so a rebuild can tell a new message
     * (scroll to it) from an older page (stay where the reader is). */
    std::string last_channel_id_;
    std::string last_newest_id_;
    /* Set while an error the user has not dismissed is on screen. */
    std::string last_error_;
};

/* Pick a palette entry for a person: stable across runs, spread over the list
 * in ui/theme.slint (15 colours). */
int tone_for(const char *id_or_name);

/* "15:04" from Discord's ISO-8601 timestamp ("2026-12-07T15:04:05...."). */
std::string clock_time(const char *timestamp);

}   // namespace claycord

#endif /* CLAYCORD_UI_BRIDGE_HPP */
