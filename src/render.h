/*
 * render.h - Clay render commands -> software rasteriser.
 *
 * Clay decides layout; this file turns its command list into gfx calls. It is
 * the only place that knows both vocabularies, so a new Clay command type or a
 * new primitive only ever touches these two files.
 */
#ifndef CLAYCORD_RENDER_H
#define CLAYCORD_RENDER_H

#include "clay.h"
#include "gfx.h"

/* Text measurement callback handed to Clay (Clay_Dimensions signature). */
Clay_Dimensions render_measure_text(Clay_StringSlice text,
                                    Clay_TextElementConfig *config,
                                    void *userData);

/* Draw a laid-out frame into `surf`. */
void render_clay(Clay_RenderCommandArray commands, Surface *surf);

/* Accumulated statistics, used by the self test. */
typedef struct RenderStats {
    int rectangles;
    int borders;
    int texts;
    int scissors;
    int images;
} RenderStats;

RenderStats render_stats(void);
void render_stats_reset(void);

#endif /* CLAYCORD_RENDER_H */
