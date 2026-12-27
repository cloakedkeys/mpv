#ifndef MPLAYER_GL_OSD_H
#define MPLAYER_GL_OSD_H

#include <stdbool.h>
#include <inttypes.h>

#include "utils.h"
#include "shader_cache.h"
#include "sub/osd.h"

struct mpgl_osd *mpgl_osd_init(struct ra *ra, struct mp_log *log,
                               struct osd_state *osd);
void mpgl_osd_destroy(struct mpgl_osd *ctx);

void mpgl_osd_generate(struct mpgl_osd *ctx, struct mp_osd_res res, double pts,
                       int stereo_mode, int draw_flags);
void mpgl_osd_resize(struct mpgl_osd *ctx, struct mp_osd_res res, int stereo_mode);
// Number of subparts from start which have to be drawn at once, as they use the
// same color space. 0 if there are none left. video_color_space is set to
// whether this is the one of the video.
int mpgl_osd_get_run(struct mpgl_osd *ctx, int index, int start,
                     bool *video_color_space);
bool mpgl_osd_is_premultiplied(struct mpgl_osd *ctx, int index);
// Whether these are image subtitles in the color space of the video. For SDR video,
// this can also be text.
bool mpgl_osd_is_image_sub(struct mpgl_osd *ctx, int index);
bool mpgl_osd_draw_prepare(struct mpgl_osd *ctx, int index,
                           struct gl_shader_cache *sc);
// Draws count subparts from start, see mpgl_osd_get_run().
void mpgl_osd_draw_finish(struct mpgl_osd *ctx, int index, int start, int count,
                          struct gl_shader_cache *sc, const struct ra_fbo *fbo);

#endif
