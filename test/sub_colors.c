/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

// Which color space VOs are told to use for ASS subtitles

#include <string.h>

#include "config.h"

#include "common/common.h"
#include "demux/demux.h"
#include "demux/stheader.h"
#include "player/core.h"
#include "stream/stream.h"
#include "sub/dec_sub.h"
#include "sub/osd.h"
#include "video/mp_image.h"

#define HEADER(extra) \
    "[Script Info]\nScriptType: v4.00+\nPlayResX: 640\nPlayResY: 360\n" extra \
    "\n[V4+ Styles]\n" \
    "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, " \
    "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, " \
    "Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, " \
    "MarginV, Encoding\n" \
    "Style: D,Arial,40,&H00FFFFFF,&H00FFFFFF,&H00000000,&H00000000," \
    "0,0,0,0,100,100,0,0,1,0,0,7,0,0,0,1\n" \
    "\n[Events]\n" \
    "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"

// Shapes, so that no fonts are needed
#define EVENT(role, x) \
    "Dialogue: 0,0:00:00.00,0:00:10.00,D,,0,0,0,," role \
    "{\\pos(" x ",100)\\p1}m 0 0 l 100 0 100 100 0 100\n"

static struct dec_sub *open_script(struct MPContext *mpctx, struct demuxer **demuxer,
                                   char *script)
{
    char *url = talloc_asprintf(mpctx, "memory://%s", script);
    struct demuxer_params params = {
        .is_top_level = true,
        .stream_flags = STREAM_ORIGIN_DIRECT,
    };
    *demuxer = demux_open_url(url, &params, NULL, mpctx->global);
    mp_require(*demuxer && demux_get_num_stream(*demuxer) == 1);
    struct sh_stream *sh = demux_get_stream(*demuxer, 0);
    // Use all lines right away instead of reading packets
    sh->codec->extradata = talloc_strdup(sh, script);
    sh->codec->extradata_size = strlen(script);
    struct track *track = talloc_zero(mpctx, struct track);
    *track = (struct track){.type = STREAM_SUB, .stream = sh};
    struct dec_sub *sub = sub_create(mpctx->global, track, NULL, 0);
    mp_require(sub);
    return sub;
}

static void set_video(struct dec_sub *sub, enum pl_color_transfer transfer)
{
    bool hdr = pl_color_transfer_is_hdr(transfer);
    struct mp_image_params params = {
        .w = 640, .h = 360, .p_w = 1, .p_h = 1,
        .color = {
            .primaries = hdr ? PL_COLOR_PRIM_BT_2020 : PL_COLOR_PRIM_BT_709,
            .transfer = transfer,
        },
    };
    sub_control(sub, SD_CTRL_SET_VIDEO_PARAMS, &params);
}

static struct sub_bitmaps *render(struct dec_sub *sub, int format)
{
    struct mp_osd_res res = {.w = 640, .h = 360, .display_par = 1};
    struct sub_bitmaps *imgs = sub_get_bitmaps(sub, res, format, 1);
    mp_require(imgs && imgs->num_parts > 0);
    mp_require(imgs->format == format);
    return imgs;
}

static void check_plain(struct dec_sub *sub, int format, bool expected)
{
    struct sub_bitmaps *imgs = render(sub, format);
    mp_require(imgs->video_color_space == expected);
    for (int n = 0; format == SUBBITMAP_BGRA && n < imgs->num_parts; n++)
        mp_require(!imgs->parts[n].bgra.video_color_space);
    talloc_free(imgs);
}

int main(void)
{
    struct MPContext *mpctx = mp_create();
    mp_require(mpctx);
    mpctx->is_cli = true; // there is no client to wait for in mp_destroy()

    // Scripts without headers match SDR video, but are never HDR. This has to be
    // the same for both formats, as --force-rgba-osd-rendering switches between
    // them. The video can also change while the subtitle doesn't.
    struct demuxer *demuxer;
    struct dec_sub *sub = open_script(mpctx, &demuxer, HEADER("") EVENT("", "10"));
    for (int n = 0; n < 2; n++) {
        for (int format = SUBBITMAP_LIBASS; format <= SUBBITMAP_BGRA; format++) {
            set_video(sub, PL_COLOR_TRC_BT_1886);
            check_plain(sub, format, true);
            set_video(sub, PL_COLOR_TRC_PQ);
            check_plain(sub, format, false);
            set_video(sub, PL_COLOR_TRC_HLG);
            check_plain(sub, format, false);
        }
    }
    sub_destroy(sub);
    demux_free(demuxer);

#if HAVE_ASS_COMPOSITOR
    // In HDR scripts, only signs are HDR, and only if the VO supports it
    sub = open_script(mpctx, &demuxer,
                      HEADER("Transfer Function: PQ\nColor Primaries: BT.2020\n")
                      EVENT("{ts}", "10") EVENT("{dialogue}", "400"));
    set_video(sub, PL_COLOR_TRC_PQ);
    for (int n = 0; n < 4; n++) {
        bool supported = n & 1;
        int flags = supported ? OSD_DRAW_VIDEO_COLORS : 0;
        sub_control(sub, SD_CTRL_SET_DRAW_FLAGS, &flags);
        struct sub_bitmaps *imgs = render(sub, SUBBITMAP_BGRA);
        mp_require(imgs->num_parts == 2);
        mp_require(!imgs->video_color_space);
        for (int i = 0; i < 2; i++) {
            bool sign = imgs->parts[i].x < 200;
            mp_require(imgs->parts[i].bgra.video_color_space == (sign && supported));
        }
        talloc_free(imgs);
    }
    sub_destroy(sub);
    demux_free(demuxer);
#endif

    mp_destroy(mpctx);
    return 0;
}
