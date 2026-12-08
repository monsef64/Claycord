/*
 * prefs.c - see prefs.h.
 */
#include "prefs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

static bool g_display_names = true;
static bool g_renderer_gpu;   /* CPU unless somebody asked for the GPU */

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
    if (read_line("renderer", line, sizeof line))
        g_renderer_gpu = strcasecmp(line, "gpu") == 0;
}

bool prefs_display_names(void) { return g_display_names; }

void prefs_set_display_names(bool on) {
    if (g_display_names == on) return;
    g_display_names = on;
    write_line("names", on ? "display" : "username");
}

bool prefs_renderer_gpu(void) { return g_renderer_gpu; }

void prefs_set_renderer_gpu(bool gpu) {
    if (g_renderer_gpu == gpu) return;
    g_renderer_gpu = gpu;
    write_line("renderer", gpu ? "gpu" : "cpu");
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

/* ---- GIF favourites ------------------------------------------------------ */

static char g_gifs[PREFS_GIF_MAX][384];
static int g_gif_count;

bool prefs_gif_contains(const char *url) {
    if (!url || !url[0]) return false;
    for (int i = 0; i < g_gif_count; i++)
        if (strcmp(g_gifs[i], url) == 0) return true;
    return false;
}

static void gifs_save(void) {
    char path[512];
    pref_path("gifs", path, sizeof path);
    char dir[512];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        mkdir(dir, 0755);
    }
    FILE *f = fopen(path, "w");
    if (!f) return;
    for (int i = 0; i < g_gif_count; i++) fprintf(f, "%s\n", g_gifs[i]);
    fclose(f);
}

void prefs_gifs_load(void) {
    g_gif_count = 0;
    char path[512];
    pref_path("gifs", path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[420];
    while (g_gif_count < PREFS_GIF_MAX && fgets(line, (int)sizeof line, f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        if (!line[0]) continue;
        snprintf(g_gifs[g_gif_count], sizeof g_gifs[0], "%s", line);
        g_gif_count++;
    }
    fclose(f);
}

int prefs_gif_count(void) { return g_gif_count; }

const char *prefs_gif(int index) {
    if (index < 0 || index >= g_gif_count) return "";
    return g_gifs[index];
}

bool prefs_gif_add(const char *url) {
    if (!url || !url[0]) return false;
    if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)
        return false;
    if (prefs_gif_contains(url)) return true;
    int n = g_gif_count < PREFS_GIF_MAX ? g_gif_count : PREFS_GIF_MAX - 1;
    if (n > 0)
        memmove(g_gifs[1], g_gifs[0], (size_t)n * sizeof g_gifs[0]);
    snprintf(g_gifs[0], sizeof g_gifs[0], "%s", url);
    g_gif_count = n + 1;
    gifs_save();
    return true;
}
