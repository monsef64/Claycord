/*
 * textfield.c - see textfield.h.
 */
#include "textfield.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int text_len(const char *buf, int cap) {
    int n = 0;
    if (!buf || cap <= 0) return 0;
    while (n < cap - 1 && buf[n]) n++;
    return n;
}

void tf_clear(TextField *tf, char *buf, int cap) {
    if (!tf) return;
    tf->len = 0;
    tf->caret = 0;
    tf->anchor = 0;
    tf->scroll = 0.0f;
    if (buf && cap > 0) buf[0] = '\0';
}

void tf_sync(TextField *tf, const char *buf, int cap) {
    if (!tf) return;
    int len = text_len(buf, cap);
    /* If the text shrank under us (e.g. "Connecting..." cleared it), keep the
     * caret inside the new bounds instead of pointing past the end. */
    if (len != tf->len) {
        tf->caret = clamp_int(tf->caret, 0, len);
        tf->anchor = clamp_int(tf->anchor, 0, len);
        tf->len = len;
    }
    if (tf->caret < 0 || tf->caret > len) tf->caret = len;
    if (tf->anchor < 0 || tf->anchor > len) tf->anchor = tf->caret;
}

int tf_sel_start(const TextField *tf) {
    if (!tf) return 0;
    return tf->anchor < tf->caret ? tf->anchor : tf->caret;
}

int tf_sel_end(const TextField *tf) {
    if (!tf) return 0;
    return tf->anchor < tf->caret ? tf->caret : tf->anchor;
}

bool tf_has_selection(const TextField *tf) {
    return tf && tf->anchor != tf->caret;
}

void tf_select_all(TextField *tf) {
    if (!tf) return;
    tf->anchor = 0;
    tf->caret = tf->len;
}

void tf_set_caret(TextField *tf, int caret, bool extend) {
    if (!tf) return;
    tf->caret = clamp_int(caret, 0, tf->len);
    if (!extend) tf->anchor = tf->caret;
}

/* Remove [from, to) from the buffer and fix the caret/selection. */
static void erase_range(TextField *tf, char *buf, int cap, int from, int to) {
    if (from < 0) from = 0;
    if (to > tf->len) to = tf->len;
    if (to <= from) return;

    int tail = tf->len - to;
    memmove(buf + from, buf + to, (size_t)tail);
    tf->len -= to - from;
    buf[tf->len] = '\0';
    (void)cap;

    tf->caret = from;
    tf->anchor = from;
}

bool tf_insert(TextField *tf, char *buf, int cap, const char *text) {
    if (!tf || !buf || !text || !text[0] || cap <= 1) return false;

    if (tf_has_selection(tf)) erase_range(tf, buf, cap, tf_sel_start(tf), tf_sel_end(tf));

    int add = (int)strlen(text);
    if (tf->len + add > cap - 1) add = cap - 1 - tf->len;
    if (add <= 0) return false;

    memmove(buf + tf->caret + add, buf + tf->caret,
            (size_t)(tf->len - tf->caret));
    memcpy(buf + tf->caret, text, (size_t)add);
    tf->len += add;
    buf[tf->len] = '\0';
    tf->caret += add;
    tf->anchor = tf->caret;
    return true;
}

static int word_left(const char *buf, int from) {
    int i = from;
    while (i > 0 && isspace((unsigned char)buf[i - 1])) i--;
    while (i > 0 && !isspace((unsigned char)buf[i - 1])) i--;
    return i;
}

static int word_right(const char *buf, int len, int from) {
    int i = from;
    while (i < len && !isspace((unsigned char)buf[i])) i++;
    while (i < len && isspace((unsigned char)buf[i])) i++;
    return i;
}

bool tf_key(TextField *tf, char *buf, int cap, TfKey key, bool shift) {
    if (!tf || !buf) return false;
    tf_sync(tf, buf, cap);

    bool changed = false;
    switch (key) {
        case TF_KEY_LEFT:
            if (!shift && tf_has_selection(tf)) tf->caret = tf_sel_start(tf);
            else tf->caret = clamp_int(tf->caret - 1, 0, tf->len);
            if (!shift) tf->anchor = tf->caret;
            break;
        case TF_KEY_RIGHT:
            if (!shift && tf_has_selection(tf)) tf->caret = tf_sel_end(tf);
            else tf->caret = clamp_int(tf->caret + 1, 0, tf->len);
            if (!shift) tf->anchor = tf->caret;
            break;
        case TF_KEY_WORD_LEFT:
            tf->caret = word_left(buf, tf->caret);
            if (!shift) tf->anchor = tf->caret;
            break;
        case TF_KEY_WORD_RIGHT:
            tf->caret = word_right(buf, tf->len, tf->caret);
            if (!shift) tf->anchor = tf->caret;
            break;
        case TF_KEY_HOME:
            tf->caret = 0;
            if (!shift) tf->anchor = tf->caret;
            break;
        case TF_KEY_END:
            tf->caret = tf->len;
            if (!shift) tf->anchor = tf->caret;
            break;
        case TF_KEY_SELECT_ALL:
            tf_select_all(tf);
            break;
        case TF_KEY_BACKSPACE:
            if (tf_has_selection(tf)) {
                erase_range(tf, buf, cap, tf_sel_start(tf), tf_sel_end(tf));
                changed = true;
            } else if (tf->caret > 0) {
                erase_range(tf, buf, cap, tf->caret - 1, tf->caret);
                changed = true;
            }
            break;
        case TF_KEY_WORD_BACKSPACE:
            if (tf_has_selection(tf)) {
                erase_range(tf, buf, cap, tf_sel_start(tf), tf_sel_end(tf));
                changed = true;
            } else if (tf->caret > 0) {
                erase_range(tf, buf, cap, word_left(buf, tf->caret), tf->caret);
                changed = true;
            }
            break;
        case TF_KEY_DELETE:
            if (tf_has_selection(tf)) {
                erase_range(tf, buf, cap, tf_sel_start(tf), tf_sel_end(tf));
                changed = true;
            } else if (tf->caret < tf->len) {
                erase_range(tf, buf, cap, tf->caret, tf->caret + 1);
                changed = true;
            }
            break;
        case TF_KEY_NONE:
        default:
            break;
    }
    return changed;
}

bool tf_copy(const TextField *tf, const char *buf, char *out, int outsz) {
    if (!tf || !buf || !out || outsz <= 0 || !tf_has_selection(tf)) return false;
    int from = tf_sel_start(tf), to = tf_sel_end(tf);
    int n = to - from;
    if (n > outsz - 1) n = outsz - 1;
    memcpy(out, buf + from, (size_t)n);
    out[n] = '\0';
    return true;
}

/* ---- self-test ----------------------------------------------------------- */

static bool tf_expect(const char *what, const char *got, const char *want) {
    if (strcmp(got, want) == 0) return true;
    fprintf(stderr, "textfield: %s -> \"%s\", want \"%s\"\n", what, got, want);
    return false;
}

bool tf_selftest(void) {
    char buf[32] = {0};
    TextField tf = {0};
    bool ok = true;

    tf_clear(&tf, buf, (int)sizeof buf);
    ok &= tf_insert(&tf, buf, (int)sizeof buf, "hello");
    ok &= tf_expect("typing", buf, "hello");
    if (tf.caret != 5) {
        fprintf(stderr, "textfield: caret at %d after typing, want 5\n", tf.caret);
        ok = false;
    }

    /* Home / End / arrows. */
    tf_key(&tf, buf, (int)sizeof buf, TF_KEY_HOME, false);
    if (tf.caret != 0) { fprintf(stderr, "textfield: Home did not reach 0\n"); ok = false; }
    tf_key(&tf, buf, (int)sizeof buf, TF_KEY_RIGHT, false);
    tf_key(&tf, buf, (int)sizeof buf, TF_KEY_RIGHT, false);
    ok &= tf_insert(&tf, buf, (int)sizeof buf, "XY");
    ok &= tf_expect("insert mid-string", buf, "heXYllo");

    /* Selection with shift, then Backspace deletes exactly that. */
    tf_key(&tf, buf, (int)sizeof buf, TF_KEY_HOME, false);
    tf_key(&tf, buf, (int)sizeof buf, TF_KEY_RIGHT, true);
    tf_key(&tf, buf, (int)sizeof buf, TF_KEY_RIGHT, true);
    if (!tf_has_selection(&tf)) {
        fprintf(stderr, "textfield: shift+arrows selected nothing\n");
        ok = false;
    }
    tf_key(&tf, buf, (int)sizeof buf, TF_KEY_BACKSPACE, false);
    ok &= tf_expect("backspace over selection", buf, "XYllo");

    /* Ctrl+A then Delete empties the field. */
    tf_key(&tf, buf, (int)sizeof buf, TF_KEY_SELECT_ALL, false);
    tf_key(&tf, buf, (int)sizeof buf, TF_KEY_DELETE, false);
    ok &= tf_expect("select-all + delete", buf, "");
    if (tf.caret != 0 || tf.anchor != 0) {
        fprintf(stderr, "textfield: caret/selection left behind an empty field\n");
        ok = false;
    }

    /* Typing over a selection replaces it. */
    tf_insert(&tf, buf, (int)sizeof buf, "abcdef");
    tf_key(&tf, buf, (int)sizeof buf, TF_KEY_HOME, false);
    tf_key(&tf, buf, (int)sizeof buf, TF_KEY_RIGHT, true);
    tf_key(&tf, buf, (int)sizeof buf, TF_KEY_RIGHT, true);
    tf_key(&tf, buf, (int)sizeof buf, TF_KEY_RIGHT, true);
    tf_insert(&tf, buf, (int)sizeof buf, "Z");
    ok &= tf_expect("replace selection", buf, "Zdef");

    /* Word jumps and copy. */
    tf_clear(&tf, buf, (int)sizeof buf);
    tf_insert(&tf, buf, (int)sizeof buf, "one two three");
    tf_key(&tf, buf, (int)sizeof buf, TF_KEY_WORD_LEFT, false);
    if (tf.caret != 8) {
        fprintf(stderr, "textfield: word-left landed at %d, want 8\n", tf.caret);
        ok = false;
    }
    tf_key(&tf, buf, (int)sizeof buf, TF_KEY_WORD_LEFT, false);
    if (tf.caret != 4) {
        fprintf(stderr, "textfield: word-left landed at %d, want 4\n", tf.caret);
        ok = false;
    }
    /* Ctrl+Right goes to the start of the next word, past the space. */
    tf_key(&tf, buf, (int)sizeof buf, TF_KEY_WORD_RIGHT, false);
    if (tf.caret != 8) {
        fprintf(stderr, "textfield: word-right landed at %d, want 8\n", tf.caret);
        ok = false;
    }
    tf_key(&tf, buf, (int)sizeof buf, TF_KEY_END, false);
    tf_key(&tf, buf, (int)sizeof buf, TF_KEY_WORD_LEFT, true);
    char sel[32];
    if (!tf_copy(&tf, buf, sel, (int)sizeof sel)) {
        fprintf(stderr, "textfield: copy found no selection\n");
        ok = false;
    } else {
        ok &= tf_expect("copy", sel, "three");
    }

    /* Ctrl+Backspace removes the word before the caret. */
    tf_clear(&tf, buf, (int)sizeof buf);
    tf_insert(&tf, buf, (int)sizeof buf, "keep drop");
    tf_key(&tf, buf, (int)sizeof buf, TF_KEY_WORD_BACKSPACE, false);
    ok &= tf_expect("word-backspace", buf, "keep ");

    /* The buffer never overflows when it is full. */
    char small[6] = {0};
    TextField stf = {0};
    tf_clear(&stf, small, (int)sizeof small);
    tf_insert(&stf, small, (int)sizeof small, "0123456789");
    ok &= tf_expect("truncation", small, "01234");

    if (ok) printf("textfield self-test: ok (caret, selection, delete, copy)\n");
    return ok;
}
