/*
 * Claycord - a native Discord client written in C++.
 *
 * text.cpp - see text.hpp.
 */
#include "text.hpp"

#include <stdio.h>
#include <string.h>

int text_emoji_rewrite(const char *in, char *out, int outcap) {
    if (!out || outcap <= 0) return 0;
    out[0] = '\0';
    if (!in) return 0;

    int o = 0;
    for (const char *p = in; *p;) {
        if (p[0] == '<' && (p[1] == ':' || (p[1] == 'a' && p[2] == ':'))) {
            const char *q = p + (p[1] == 'a' ? 3 : 2); /* past "<:" / "<a:" */
            const char *name = q;
            while (*q && *q != ':' && *q != '>' && *q != '<' && *q > ' ') q++;
            const char *name_end = q;
            if (*q == ':' && name_end > name) {
                q++;
                const char *id = q;
                while (*q >= '0' && *q <= '9') q++;
                if (*q == '>' && q > id) {
                    size_t nlen = (size_t)(name_end - name);
                    if (o + (int)nlen + 3 >= outcap) break;
                    out[o++] = ':';
                    memcpy(out + o, name, nlen);
                    o += (int)nlen;
                    out[o++] = ':';
                    p = q + 1;
                    continue;
                }
            }
        }
        if (o + 1 >= outcap) break;
        out[o++] = *p++;
    }
    out[o] = '\0';
    return o;
}
