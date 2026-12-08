/*
 * prefs.c - see prefs.h.
 */
#include "prefs.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

static bool g_display_names = true;

/* Same override the cache and the saved logins use, so --self-test and the
 * end-to-end run write their preferences into a temporary directory instead of
 * the real one. */
static void pref_dir(char *out, size_t n) {
    const char *dir = getenv("CLAYCORD_CONFIG_DIR");
    if (dir && dir[0]) {
        snprintf(out, n, "%s", dir);
        return;
    }
    const char *home = getenv("HOME");
    if (!home || !home[0]) home = ".";
    snprintf(out, n, "%s/.config/claycord", home);
}

static void pref_path(const char *name, char *out, size_t n) {
    char dir[448];
    pref_dir(dir, sizeof dir);
    snprintf(out, n, "%s/%s", dir, name);
}

static bool read_line(const char *name, char *buf, size_t n) {
    char path[512];
    pref_path(name, path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    bool got = fgets(buf, (int)n, f) != NULL;
    fclose(f);
    if (!got) return false;
    char *nl = strpbrk(buf, "\r\n");
    if (nl) *nl = '\0';
    return true;
}

static void write_line(const char *name, const char *value) {
    char path[512];
    pref_path(name, path, sizeof path);

    char dir[512];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        mkdir(dir, 0755);
    }

    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "%s\n", value);
    fclose(f);
}

void prefs_load(void) {
    char line[32];
    if (read_line("names", line, sizeof line))
        g_display_names = strcasecmp(line, "username") != 0;
}

bool prefs_display_names(void) { return g_display_names; }

void prefs_set_display_names(bool on) {
    if (g_display_names == on) return;
    g_display_names = on;
    write_line("names", on ? "display" : "username");
}

const char *prefs_person_name(const char *display, const char *username) {
    bool have_display = display && display[0];
    bool have_user = username && username[0];
    if (g_display_names) {
        if (have_display) return display;
        return have_user ? username : "";
    }
    if (have_user) return username;
    return have_display ? display : "";
}
