/*
 * bidi.c - see bidi.h. A small, dependency-free subset of UAX#9 plus the
 * Arabic joining rules, which is what a plain build needs to draw Arabic and
 * Persian the way they are meant to be read.
 */
#include "bidi.h"

#include <string.h>

/* ---- classification ------------------------------------------------------ */

bool bidi_is_rtl(uint32_t cp) {
    return (cp >= 0x0590 && cp <= 0x05FF) ||   /* Hebrew */
           (cp >= 0x0600 && cp <= 0x06FF) ||   /* Arabic */
           (cp >= 0x0700 && cp <= 0x074F) ||   /* Syriac */
           (cp >= 0x0750 && cp <= 0x077F) ||   /* Arabic Supplement */
           (cp >= 0x0780 && cp <= 0x07BF) ||   /* Thaana */
           (cp >= 0x07C0 && cp <= 0x08FF) ||   /* NKo .. Arabic Extended-A */
           (cp >= 0xFB1D && cp <= 0xFDFF) ||   /* Presentation forms A */
           (cp >= 0xFE70 && cp <= 0xFEFF) ||   /* Presentation forms B */
           (cp >= 0x10800 && cp <= 0x10FFF) || /* ancient RTL scripts */
           (cp >= 0x1E800 && cp <= 0x1EFFF);
}

static bool is_arabic_digit(uint32_t cp) {
    return (cp >= 0x0660 && cp <= 0x0669) || (cp >= 0x06F0 && cp <= 0x06F9);
}

static bool is_ascii_digit(uint32_t cp) { return cp >= '0' && cp <= '9'; }

/* Letters that force a direction for the paragraph. Digits and punctuation
 * never do: "2026" is not evidence of anything, and a line that starts with a
 * quote is still Arabic. */
static bool is_strong_ltr(uint32_t cp) {
    if (bidi_is_rtl(cp)) return false;
    if (cp >= 'A' && cp <= 'Z') return true;
    if (cp >= 'a' && cp <= 'z') return true;
    if (cp >= 0x00AA && cp <= 0x02B8) return true;   /* Latin-1..IPA */
    if (cp >= 0x0370 && cp <= 0x058F) return true;   /* Greek, Cyrillic, Armenian */
    if (cp >= 0x0900 && cp <= 0x1FFF) return true;   /* Indic .. Greek extended */
    if (cp >= 0x2C00 && cp <= 0x2DFF) return true;
    if (cp >= 0x3040 && cp <= 0xA4CF) return true;   /* kana, CJK, Yi */
    if (cp >= 0xAC00 && cp <= 0xD7A3) return true;   /* Hangul */
    if (cp >= 0xF900 && cp <= 0xFAFF) return true;
    if (cp >= 0x20000) return true;                  /* CJK extensions */
    return false;
}

/* Transparent characters: harakat and the like attach to the letter before
 * them and never break a join. */
static bool is_transparent(uint32_t cp) {
    return (cp >= 0x0610 && cp <= 0x061A) || (cp >= 0x064B && cp <= 0x065F) ||
           cp == 0x0670 || (cp >= 0x06D6 && cp <= 0x06DC) ||
           (cp >= 0x06DF && cp <= 0x06E4) || (cp >= 0x06E7 && cp <= 0x06E8) ||
           (cp >= 0x06EA && cp <= 0x06ED) || cp == 0x200C;
}

/* ---- Arabic joining ------------------------------------------------------
 * `dual` letters connect on both sides and therefore have initial and medial
 * forms; the rest connect to the preceding letter only (alef, dal, reh, waw,
 * ...), which is why a word like "دار" has no join after the alef. */
typedef struct {
    uint32_t cp;
    uint32_t iso, fin, ini, med;   /* 0 = this letter has no such form */
    bool dual;
} ArabicForm;

static const ArabicForm g_forms[] = {
    {0x0621, 0xFE80, 0, 0, 0, false},
    {0x0622, 0xFE81, 0xFE82, 0, 0, false},
    {0x0623, 0xFE83, 0xFE84, 0, 0, false},
    {0x0624, 0xFE85, 0xFE86, 0, 0, false},
    {0x0625, 0xFE87, 0xFE88, 0, 0, false},
    {0x0626, 0xFE89, 0xFE8A, 0xFE8B, 0xFE8C, true},
    {0x0627, 0xFE8D, 0xFE8E, 0, 0, false},
    {0x0628, 0xFE8F, 0xFE90, 0xFE91, 0xFE92, true},
    {0x0629, 0xFE93, 0xFE94, 0, 0, false},
    {0x062A, 0xFE95, 0xFE96, 0xFE97, 0xFE98, true},
    {0x062B, 0xFE99, 0xFE9A, 0xFE9B, 0xFE9C, true},
    {0x062C, 0xFE9D, 0xFE9E, 0xFE9F, 0xFEA0, true},
    {0x062D, 0xFEA1, 0xFEA2, 0xFEA3, 0xFEA4, true},
    {0x062E, 0xFEA5, 0xFEA6, 0xFEA7, 0xFEA8, true},
    {0x062F, 0xFEA9, 0xFEAA, 0, 0, false},
    {0x0630, 0xFEAB, 0xFEAC, 0, 0, false},
    {0x0631, 0xFEAD, 0xFEAE, 0, 0, false},
    {0x0632, 0xFEAF, 0xFEB0, 0, 0, false},
    {0x0633, 0xFEB1, 0xFEB2, 0xFEB3, 0xFEB4, true},
    {0x0634, 0xFEB5, 0xFEB6, 0xFEB7, 0xFEB8, true},
    {0x0635, 0xFEB9, 0xFEBA, 0xFEBB, 0xFEBC, true},
    {0x0636, 0xFEBD, 0xFEBE, 0xFEBF, 0xFEC0, true},
    {0x0637, 0xFEC1, 0xFEC2, 0xFEC3, 0xFEC4, true},
    {0x0638, 0xFEC5, 0xFEC6, 0xFEC7, 0xFEC8, true},
    {0x0639, 0xFEC9, 0xFECA, 0xFECB, 0xFECC, true},
    {0x063A, 0xFECD, 0xFECE, 0xFECF, 0xFED0, true},
    {0x0641, 0xFED1, 0xFED2, 0xFED3, 0xFED4, true},
    {0x0642, 0xFED5, 0xFED6, 0xFED7, 0xFED8, true},
    {0x0643, 0xFED9, 0xFEDA, 0xFEDB, 0xFEDC, true},
    {0x0644, 0xFEDD, 0xFEDE, 0xFEDF, 0xFEE0, true},
    {0x0645, 0xFEE1, 0xFEE2, 0xFEE3, 0xFEE4, true},
    {0x0646, 0xFEE5, 0xFEE6, 0xFEE7, 0xFEE8, true},
    {0x0647, 0xFEE9, 0xFEEA, 0xFEEB, 0xFEEC, true},
    {0x0648, 0xFEED, 0xFEEE, 0, 0, false},
    {0x0649, 0xFEEF, 0xFEF0, 0, 0, false},
    {0x064A, 0xFEF1, 0xFEF2, 0xFEF3, 0xFEF4, true},
    /* Persian, Urdu and Pashto letters - the ones a reader of Farsi notices
     * first if they are missing. */
    {0x067E, 0xFB56, 0xFB57, 0xFB58, 0xFB59, true},
    {0x0686, 0xFB7A, 0xFB7B, 0xFB7C, 0xFB7D, true},
    {0x0698, 0xFB8A, 0xFB8B, 0, 0, false},
    {0x06A9, 0xFB8E, 0xFB8F, 0xFB90, 0xFB91, true},
    {0x06AF, 0xFB92, 0xFB93, 0xFB94, 0xFB95, true},
    {0x06C0, 0xFBA4, 0xFBA5, 0, 0, false},
    {0x06C1, 0xFBA6, 0xFBA7, 0xFBA8, 0xFBA9, true},
    {0x06CC, 0xFBFC, 0xFBFD, 0xFBFE, 0xFBFF, true},
    {0x06D2, 0xFBAE, 0xFBAF, 0, 0, false},
};
#define FORM_COUNT ((int)(sizeof g_forms / sizeof g_forms[0]))

static const ArabicForm *form_for(uint32_t cp) {
    for (int i = 0; i < FORM_COUNT; i++)
        if (g_forms[i].cp == cp) return &g_forms[i];
    return NULL;
}

/* Index of the next/previous letter that is not a harakah, or -1. */
static int next_letter(const uint32_t *cp, int n, int i) {
    for (int k = i + 1; k < n; k++)
        if (!is_transparent(cp[k])) return k;
    return -1;
}

static int prev_letter(const uint32_t *cp, int i) {
    for (int k = i - 1; k >= 0; k--)
        if (!is_transparent(cp[k])) return k;
    return -1;
}

/* Does `a` join to the letter after it? Only a dual-joining letter does. */
static bool joins_forward(uint32_t a) {
    const ArabicForm *f = form_for(a);
    return f && f->dual;
}

/* Does `b` join to the letter before it? Everything except a non-joining
 * hamza does. */
static bool joins_back(uint32_t b) {
    const ArabicForm *f = form_for(b);
    if (!f) return false;
    return f->fin != 0;
}

static bool is_lam_alef(uint32_t lam, uint32_t alef) {
    return lam == 0x0644 && (alef == 0x0622 || alef == 0x0623 ||
                             alef == 0x0625 || alef == 0x0627);
}

void bidi_shape_arabic(uint32_t *cp, int n) {
    if (!cp || n <= 0) return;

    for (int i = 0; i < n; i++) {
        if (cp[i] == 0x0640) continue;   /* tatweel is a connector as it is */

        const ArabicForm *f = form_for(cp[i]);
        if (!f) continue;

        int prev = prev_letter(cp, i);
        int next = next_letter(cp, n, i);

        /* Lam + alef is one glyph. Which of the four ligatures depends on the
         * alef, and the final form is used when the lam itself joins back. */
        if (next >= 0 && is_lam_alef(cp[i], cp[next])) {
            bool back = prev >= 0 && joins_forward(cp[prev]);
            bool hamza_below = cp[next] == 0x0625;
            bool hamza_above = cp[next] == 0x0623;
            bool madda = cp[next] == 0x0622;
            uint32_t lig;
            if (madda) lig = back ? 0xFEF6 : 0xFEF5;
            else if (hamza_above) lig = back ? 0xFEF8 : 0xFEF7;
            else if (hamza_below) lig = back ? 0xFEFA : 0xFEF9;
            else lig = back ? 0xFEFC : 0xFEFB;
            cp[i] = lig;
            cp[next] = 0x200B;   /* consumed: a zero-width placeholder */
            i = next;
            continue;
        }

        bool has_prev = prev >= 0 && joins_forward(cp[prev]) && joins_back(cp[i]);
        bool has_next = next >= 0 && joins_back(cp[next]) && f->dual;

        uint32_t chosen;
        if (has_prev && has_next && f->med) chosen = f->med;
        else if (has_next && f->ini) chosen = f->ini;
        else if (has_prev && f->fin) chosen = f->fin;
        else chosen = f->iso;
        if (chosen) cp[i] = chosen;
    }
}

/* ---- paragraph direction ------------------------------------------------- */

bool bidi_paragraph_rtl(const char *utf8, int len) {
    if (!utf8) return false;
    const unsigned char *p = (const unsigned char *)utf8;
    size_t bytes = (len < 0) ? strlen(utf8) : (size_t)len;
    const unsigned char *end = p + bytes;

    while (p < end) {
        uint32_t c = *p++;
        if (c < 0x80) {
            if (is_strong_ltr(c)) return false;
            continue;
        }
        uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0 && p < end) cp = ((c & 0x1F) << 6) | (*p++ & 0x3F);
        else if ((c & 0xF0) == 0xE0 && p + 1 < end) {
            uint32_t c2 = *p++, c3 = *p++;
            cp = ((c & 0x0F) << 12) | ((c2 & 0x3F) << 6) | (c3 & 0x3F);
        } else if ((c & 0xF8) == 0xF0 && p + 2 < end) {
            uint32_t c2 = *p++, c3 = *p++, c4 = *p++;
            cp = ((c & 0x07) << 18) | ((c2 & 0x3F) << 12) |
                 ((c3 & 0x3F) << 6) | (c4 & 0x3F);
        } else {
            continue;
        }
        if (bidi_is_rtl(cp)) return true;
        if (is_strong_ltr(cp)) return false;
    }
    return false;
}

/* ---- visual order -------------------------------------------------------- */

/* Paired punctuation a right-to-left run has to mirror. */
static uint32_t mirror(uint32_t cp) {
    switch (cp) {
        case '(': return ')';
        case ')': return '(';
        case '[': return ']';
        case ']': return '[';
        case '{': return '}';
        case '}': return '{';
        case '<': return '>';
        case '>': return '<';
        case 0x00AB: return 0x00BB;   /* guillemets */
        case 0x00BB: return 0x00AB;
        case 0x2039: return 0x203A;
        case 0x203A: return 0x2039;
        default: return cp;
    }
}

#define BIDI_MAX 2048
static uint32_t s_cp[BIDI_MAX];
static unsigned char s_lev[BIDI_MAX];

int bidi_visual_order(const uint32_t *in, int n, bool base_rtl,
                      uint32_t *out, bool *rtl, int cap) {
    if (!in || !out || n <= 0) return 0;
    if (n > BIDI_MAX) n = BIDI_MAX;
    if (n > cap) return 0;

    const int base = base_rtl ? 1 : 0;

    /* Levels: 1 for right-to-left text, 0 (or 2, inside a right-to-left
     * paragraph) for left-to-right, 2 for numbers - which is what keeps "0.2"
     * reading left to right in the middle of an Arabic sentence. */
    for (int i = 0; i < n; i++) {
        uint32_t cp = in[i];
        if (bidi_is_rtl(cp)) s_lev[i] = 1;
        else if (is_ascii_digit(cp)) s_lev[i] = (unsigned char)(base ? 2 : 0);
        else if (is_arabic_digit(cp)) s_lev[i] = 2;
        else if (is_strong_ltr(cp)) s_lev[i] = (unsigned char)(base ? 2 : 0);
        else s_lev[i] = 0xFF;   /* neutral: resolved below */
    }

    /* Neutrals take the level of their neighbours when both agree, and the
     * paragraph level when they do not - UAX#9's N1/N2, simplified. */
    for (int i = 0; i < n; i++) {
        if (s_lev[i] != 0xFF) continue;
        int j = i;
        while (j + 1 < n && s_lev[j + 1] == 0xFF) j++;
        unsigned char before = (i > 0) ? s_lev[i - 1] : (unsigned char)base;
        unsigned char after = (j + 1 < n) ? s_lev[j + 1] : (unsigned char)base;
        unsigned char lvl = (before == after) ? before : (unsigned char)base;
        for (int k = i; k <= j; k++) s_lev[k] = lvl;
        i = j;
    }

    for (int i = 0; i < n; i++) s_cp[i] = in[i];

    /* Standard reordering: from the highest level down to the lowest odd
     * level, reverse every maximal sequence at or above that level. */
    int max_lev = 0;
    for (int i = 0; i < n; i++)
        if (s_lev[i] > max_lev) max_lev = s_lev[i];
    for (int lev = max_lev; lev >= 1; lev--) {
        int i = 0;
        while (i < n) {
            if (s_lev[i] < lev) { i++; continue; }
            int j = i;
            while (j + 1 < n && s_lev[j + 1] >= lev) j++;
            for (int a = i, b = j; a < b; a++, b--) {
                uint32_t tc = s_cp[a]; s_cp[a] = s_cp[b]; s_cp[b] = tc;
                unsigned char tl = s_lev[a]; s_lev[a] = s_lev[b]; s_lev[b] = tl;
            }
            i = j + 1;
        }
    }

    for (int i = 0; i < n; i++) {
        uint32_t cp = s_cp[i];
        if (s_lev[i] & 1) {
            cp = mirror(cp);
            if (rtl) rtl[i] = true;
        } else if (rtl) {
            rtl[i] = false;
        }
        out[i] = cp;
    }
    return n;
}
