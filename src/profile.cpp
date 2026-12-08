/*
 * profile.c - see profile.h.
 *
 * One text file, one record per line:
 *
 *     claycord-profiles 1
 *     <nonce b64> <ciphertext b64> <tag b64>
 *
 * Each record is the plaintext "name\ntoken" sealed with AES-256-GCM under a
 * key derived from this machine and this user. Records are independent, so
 * forgetting one does not touch the others, and a corrupted line is skipped
 * instead of taking the whole list with it.
 */
#define _GNU_SOURCE
#include "profile.hpp"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "util.hpp"

#define NONCE_LEN 12
#define TAG_LEN   16
#define KEY_LEN   32
#define REC_MAX   (USERNAME_MAX + TOKEN_MAX + 8)

static const char *const k_magic = "claycord-profiles 1";

/* The store lives next to the theme preference, in the user's config dir. */
static void config_dir(char *out, size_t n) {
    const char *dir = getenv("CLAYCORD_CONFIG_DIR");
    if (dir && dir[0]) {
        snprintf(out, n, "%s", dir);
        return;
    }
    const char *home = getenv("HOME");
    if (!home || !home[0]) home = ".";
    snprintf(out, n, "%s/.config/claycord", home);
}

void profile_config_dir(char *out, size_t n) { config_dir(out, n); }

const char *profile_path(void) {
    static char path[640];
    char dir[512];
    config_dir(dir, sizeof dir);
    snprintf(path, sizeof path, "%s/profiles", dir);
    return path;
}

/* ---- crypto -------------------------------------------------------------- */

/* Machine-bound key material. Not a secret an attacker with your account
 * cannot reproduce - see the header - but it does mean the file is useless on
 * another machine or for another user. */
static bool derive_key(unsigned char out[KEY_LEN]) {
    char host[256] = "";
    if (gethostname(host, sizeof host) != 0) host[0] = '\0';
    const char *extra = getenv("CLAYCORD_PROFILE_KEY");
    char material[640];
    snprintf(material, sizeof material, "claycord-profile-v1|%s|%u|%s", host,
             (unsigned)getuid(), extra ? extra : "");
    unsigned int len = 0;
    if (EVP_Digest(material, strlen(material), out, &len, EVP_sha256(), NULL) != 1)
        return false;
    return len == KEY_LEN;
}

static bool seal(const char *plain, size_t plain_len, unsigned char *nonce,
                 unsigned char *ct, unsigned char *tag, int *ct_len) {
    unsigned char key[KEY_LEN];
    if (!derive_key(key)) return false;
    if (RAND_bytes(nonce, NONCE_LEN) != 1) return false;

    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;
    bool ok = EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, NULL, NULL) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, NONCE_LEN, NULL) == 1 &&
              EVP_EncryptInit_ex(ctx, NULL, NULL, key, nonce) == 1;
    int n = 0, total = 0;
    if (ok) {
        ok = EVP_EncryptUpdate(ctx, ct, &n, (const unsigned char *)plain,
                               (int)plain_len) == 1;
        total = n;
    }
    if (ok) {
        ok = EVP_EncryptFinal_ex(ctx, ct + total, &n) == 1;
        total += n;
    }
    if (ok)
        ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, TAG_LEN, tag) == 1;
    EVP_CIPHER_CTX_free(ctx);
    OPENSSL_cleanse(key, sizeof key);
    if (!ok) return false;
    *ct_len = total;
    return true;
}

static bool unseal(const unsigned char *nonce, const unsigned char *ct,
                   int ct_len, const unsigned char *tag, char *out,
                   size_t out_sz) {
    unsigned char key[KEY_LEN];
    if (!derive_key(key)) return false;

    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;
    bool ok = EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, NULL, NULL) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, NONCE_LEN, NULL) == 1 &&
              EVP_DecryptInit_ex(ctx, NULL, NULL, key, nonce) == 1;
    int n = 0, total = 0;
    unsigned char plain[REC_MAX + 32];
    if (ok) {
        ok = EVP_DecryptUpdate(ctx, plain, &n, ct, ct_len) == 1;
        total = n;
    }
    if (ok)
        ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, TAG_LEN,
                                 (void *)(uintptr_t)tag) == 1;
    if (ok) {
        ok = EVP_DecryptFinal_ex(ctx, plain + total, &n) == 1;
        total += n;
    }
    EVP_CIPHER_CTX_free(ctx);
    OPENSSL_cleanse(key, sizeof key);
    if (!ok) return false;
    if ((size_t)total >= out_sz) return false;
    memcpy(out, plain, (size_t)total);
    out[total] = '\0';
    OPENSSL_cleanse(plain, sizeof plain);
    return true;
}

/* ---- record helpers ------------------------------------------------------ */

static bool parse_record(const char *line, Profile *out) {
    char n64[128], c64[4096], t64[128];
    if (sscanf(line, "%127s %4095s %127s", n64, c64, t64) != 3) return false;

    unsigned char nonce[64], ct[REC_MAX + 64], tag[64];
    size_t nl = base64_decode(n64, nonce, sizeof nonce);
    size_t cl = base64_decode(c64, ct, sizeof ct);
    size_t tl = base64_decode(t64, tag, sizeof tag);
    if (nl != NONCE_LEN || !cl || tl != TAG_LEN) return false;

    char plain[REC_MAX + 32];
    if (!unseal(nonce, ct, (int)cl, tag, plain, sizeof plain)) {
        /* Wrong machine, wrong CLAYCORD_PROFILE_KEY, or a damaged record. */
        return false;
    }
    const char *nl_pos = strchr(plain, '\n');
    if (!nl_pos) return false;
    size_t name_len = (size_t)(nl_pos - plain);
    if (name_len >= sizeof out->name) name_len = sizeof out->name - 1;
    memcpy(out->name, plain, name_len);
    out->name[name_len] = '\0';
    snprintf(out->token, sizeof out->token, "%s", nl_pos + 1);
    OPENSSL_cleanse(plain, sizeof plain);
    return out->token[0] != '\0';
}

static bool encode_record(const Profile *p, char *out, size_t out_sz) {
    char plain[REC_MAX];
    int n = snprintf(plain, sizeof plain, "%s\n%s", p->name, p->token);
    if (n <= 0 || (size_t)n >= sizeof plain) return false;

    unsigned char nonce[NONCE_LEN], ct[REC_MAX + 32], tag[TAG_LEN];
    int ct_len = 0;
    if (!seal(plain, (size_t)n, nonce, ct, tag, &ct_len)) return false;
    OPENSSL_cleanse(plain, sizeof plain);

    char n64[64], c64[4096], t64[64];
    base64_encode(nonce, NONCE_LEN, n64);
    base64_encode(ct, (size_t)ct_len, c64);
    base64_encode(tag, TAG_LEN, t64);
    n = snprintf(out, out_sz, "%s %s %s", n64, c64, t64);
    return n > 0 && (size_t)n < out_sz;
}

/* ---- public surface ------------------------------------------------------ */

int profile_load_all(Profile *out, int max) {
    if (!out || max <= 0) return 0;
    FILE *f = fopen(profile_path(), "r");
    if (!f) return 0;

    char line[8192];
    int count = 0;
    bool first = true;
    while (fgets(line, sizeof line, f) && count < max) {
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = '\0';
        if (len == 0) continue;
        if (first) {
            first = false;
            if (strncmp(line, k_magic, strlen(k_magic)) != 0) {
                fclose(f);
                return 0; /* not our file, or a future format: leave it alone */
            }
            continue;
        }
        Profile p;
        memset(&p, 0, sizeof p);
        if (parse_record(line, &p)) out[count++] = p;
    }
    fclose(f);
    return count;
}

/* Rewrite the whole store. The file is written to a temporary with 0600 and
 * renamed over the old one, so a crash halfway cannot leave half a list. */
static bool store_write(const Profile *items, int count) {
    char dir[512];
    config_dir(dir, sizeof dir);
    if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
        fprintf(stderr, "claycord: cannot create %s: %s\n", dir, strerror(errno));
        return false;
    }

    char tmp[700];
    snprintf(tmp, sizeof tmp, "%s.tmp", profile_path());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        fprintf(stderr, "claycord: cannot write %s: %s\n", tmp, strerror(errno));
        return false;
    }
    FILE *f = fdopen(fd, "w");
    if (!f) {
        close(fd);
        unlink(tmp);
        return false;
    }
    fprintf(f, "%s\n", k_magic);
    bool ok = true;
    for (int i = 0; i < count && ok; i++) {
        char rec[8192];
        if (!encode_record(&items[i], rec, sizeof rec) || fprintf(f, "%s\n", rec) < 0)
            ok = false;
    }
    if (fclose(f) != 0) ok = false;
    if (ok && rename(tmp, profile_path()) != 0) ok = false;
    if (!ok) unlink(tmp);
    return ok;
}

bool profile_save(const char *name, const char *token) {
    if (!name || !name[0] || !token || !token[0]) return false;

    Profile items[PROFILE_MAX];
    int count = profile_load_all(items, PROFILE_MAX);
    /* Replace the entry with this name, otherwise append. */
    int found = -1;
    for (int i = 0; i < count; i++)
        if (strcmp(items[i].name, name) == 0) found = i;
    if (found < 0) {
        if (count >= PROFILE_MAX) found = PROFILE_MAX - 1; /* recycle the last */
        else found = count++;
    }
    snprintf(items[found].name, sizeof items[found].name, "%s", name);
    snprintf(items[found].token, sizeof items[found].token, "%s", token);
    if (!store_write(items, count)) return false;
    OPENSSL_cleanse(items, sizeof items);
    return true;
}

bool profile_forget(const char *name) {
    if (!name || !name[0]) return false;
    Profile items[PROFILE_MAX];
    int count = profile_load_all(items, PROFILE_MAX);
    int kept = 0;
    bool removed = false;
    for (int i = 0; i < count; i++) {
        if (strcmp(items[i].name, name) == 0) {
            removed = true;
            continue;
        }
        items[kept++] = items[i];
    }
    if (!removed) return false;
    bool ok = kept == 0 ? (unlink(profile_path()) == 0 || errno == ENOENT)
                        : store_write(items, kept);
    OPENSSL_cleanse(items, sizeof items);
    return ok;
}

bool profile_selftest(void) {
    char dir[] = "/tmp/claycord-prof-XXXXXX";
    if (!mkdtemp(dir)) {
        fprintf(stderr, "profile: cannot make a temporary directory\n");
        return false;
    }
    setenv("CLAYCORD_CONFIG_DIR", dir, 1);

    bool ok = true;
    if (!profile_save("tester", "tok-abc-123")) {
        fprintf(stderr, "profile: save failed\n");
        ok = false;
    }
    Profile got[PROFILE_MAX];
    int n = profile_load_all(got, PROFILE_MAX);
    if (n != 1 || strcmp(got[0].name, "tester") != 0 ||
        strcmp(got[0].token, "tok-abc-123") != 0) {
        fprintf(stderr, "profile: round trip failed (n=%d)\n", n);
        ok = false;
    }
    /* The token must not appear in the file in the clear. */
    FILE *f = fopen(profile_path(), "rb");
    if (f) {
        char buf[8192];
        size_t len = fread(buf, 1, sizeof buf - 1, f);
        buf[len] = '\0';
        if (strstr(buf, "tok-abc-123") || strstr(buf, "tester")) {
            fprintf(stderr, "profile: the token or the name is readable on disk\n");
            ok = false;
        }
        fclose(f);
    } else {
        fprintf(stderr, "profile: the store was not written\n");
        ok = false;
    }
    /* Updating the same name must not add a second copy. */
    profile_save("tester", "tok-xyz-987");
    n = profile_load_all(got, PROFILE_MAX);
    if (n != 1 || strcmp(got[0].token, "tok-xyz-987") != 0) {
        fprintf(stderr, "profile: updating a saved login did not replace it\n");
        ok = false;
    }
    if (!profile_forget("tester")) {
        fprintf(stderr, "profile: forget failed\n");
        ok = false;
    }
    if (profile_load_all(got, PROFILE_MAX) != 0) {
        fprintf(stderr, "profile: a forgotten login came back\n");
        ok = false;
    }

    OPENSSL_cleanse(got, sizeof got);
    char cmd[640];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    if (system(cmd) != 0) { /* nothing useful to do if rm fails */ }
    unsetenv("CLAYCORD_CONFIG_DIR");

    if (ok) printf("profile self-test: ok (save, load, encrypt, forget)\n");
    return ok;
}
