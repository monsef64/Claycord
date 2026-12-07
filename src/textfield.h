/*
 * textfield.h - a single-line text editor with the behaviour people expect.
 *
 * Claycord draws its own widgets, so the login fields (token, email, password,
 * 2FA) cannot lean on nk_edit. This is the editing model behind them: a caret
 * that moves, a selection, the usual keys (arrows, Home/End, Ctrl+arrows,
 * Shift to extend, Ctrl+A, Backspace/Delete over a selection, Ctrl+C/X/V) and a
 * horizontal scroll offset so long text never spills out of the box.
 *
 * The text itself lives in the caller's buffer; a TextField only tracks the
 * caret, the selection anchor and the scroll offset. Callers must keep
 * `buf[cap-1] == '\0'` and use tf_sync() if they ever change the text behind
 * the editor's back.
 */
#ifndef CLAYCORD_TEXTFIELD_H
#define CLAYCORD_TEXTFIELD_H

#include <stdbool.h>

typedef enum {
    TF_KEY_NONE = 0,
    TF_KEY_LEFT,
    TF_KEY_RIGHT,
    TF_KEY_WORD_LEFT,
    TF_KEY_WORD_RIGHT,
    TF_KEY_HOME,
    TF_KEY_END,
    TF_KEY_BACKSPACE,
    TF_KEY_WORD_BACKSPACE,
    TF_KEY_DELETE,
    TF_KEY_SELECT_ALL
} TfKey;

typedef struct {
    int   len;      /* current text length, kept in sync with the buffer */
    int   caret;    /* insertion point, 0..len */
    int   anchor;   /* where the selection started; == caret when empty */
    float scroll;   /* horizontal scroll in pixels, owned by the drawing code */
} TextField;

void tf_clear(TextField *tf, char *buf, int cap);

/* Adopt the buffer's current contents (e.g. after the app filled it in). */
void tf_sync(TextField *tf, const char *buf, int cap);

int  tf_sel_start(const TextField *tf);
int  tf_sel_end(const TextField *tf);
bool tf_has_selection(const TextField *tf);
void tf_select_all(TextField *tf);
void tf_set_caret(TextField *tf, int caret, bool extend);

/* Insert at the caret, replacing the selection. Returns true if the buffer
 * changed (also false when the buffer is full). */
bool tf_insert(TextField *tf, char *buf, int cap, const char *text);

/* Apply one editing key. `shift` extends the selection, `ctrl` only matters for
 * the caller's word-jump mapping. Returns true if the buffer changed. */
bool tf_key(TextField *tf, char *buf, int cap, TfKey key, bool shift);

/* Copy the selection into `out` (NUL terminated). False when nothing is
 * selected. */
bool tf_copy(const TextField *tf, const char *buf, char *out, int outsz);

/* Unit checks for `--self-test`. */
bool tf_selftest(void);

#endif /* CLAYCORD_TEXTFIELD_H */
