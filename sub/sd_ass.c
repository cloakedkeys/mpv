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

#include <stdlib.h>
#include <assert.h>
#include <string.h>
#include <math.h>
#include <limits.h>
#include <stdatomic.h>

#include <libplacebo/gamut_mapping.h>
#include <libplacebo/tone_mapping.h>

#include <libavutil/common.h>
#include <ass/ass.h>

#include "mpv_talloc.h"

#include "config.h"
#include "options/m_config.h"
#include "options/options.h"
#include "options/path.h"
#include "common/common.h"
#include "common/msg.h"
#include "demux/demux.h"
#include "demux/packet_pool.h"
#include "video/csputils.h"
#include "video/mp_image.h"
#include "dec_sub.h"
#include "ass_mp.h"
#include "packer.h"
#include "sd.h"

// Conversion of colors done by VSFilter compatibility
struct mangle_matrices {
    struct pl_transform3x3 rgb2yuv, yuv2rgb;
};

#if HAVE_ASS_COMPOSITOR
// Conversion between two color spaces, including the luminance of white
struct color_map {
    bool enabled;
    struct pl_color_space src, dst;
    pl_matrix3x3 primaries;
    float gain;
    bool tone_map;  // from HDR to SDR
    float peak, white; // in cd/m^2
    // Calculating this is slow, and it's needed again for each part of a frame
    struct { uint64_t key; float rgb[3]; } cache[64];
};

struct compositor_colors {
    struct mangle_matrices matrices;
    struct {
        bool mangle;
        struct color_map script, font;
    } roles[2]; // ASS_RegionRole
    struct sub_region_color regions[2];
};
#endif

struct sd_ass_priv {
    struct ass_library *ass_library;
    struct ass_renderer *ass_renderer;
    struct ass_track *ass_track;
    struct ass_track *shadow_track; // for --sub-ass=no rendering
    bool ass_configured;
    bool is_converted;
    struct lavc_conv *converter;
    struct sd_filter **filters;
    int num_filters;
    bool clear_once;
    struct mp_sub_packer *packer;
    struct sub_bitmap_copy_cache *copy_cache;
    bstr last_text;
    struct mp_image_params video_params;
    struct mp_image_params last_params;
    struct mp_osd_res osd;
#if HAVE_ASS_COMPOSITOR
    ASS_Compositor *compositor;
    enum sub_bitmap_format compositor_format;
    bool compositor_deep;
    uint64_t compositor_id;
    bool colors_configured;
    bool has_emoji;
    bool blend_signs;       // see OSD_DRAW_BLEND_SIGNS
    bool scale_signs;       // see OSD_DRAW_SCALE_SIGNS
    bool video_colors;      // see OSD_DRAW_VIDEO_COLORS
    struct compositor_colors colors;
    struct sub_bitmap *regions;
#endif
#if HAVE_ASS_GROUPS
    char **hidden_groups;   // applied to ass_track
#endif
    struct seen_packet *seen_packets;
    int num_seen_packets;
    bool check_animated;
};

struct seen_packet {
    int64_t sig;
    double pts;
    int animated; // -1 is unknown
};

#undef OPT_BASE_STRUCT
#define OPT_BASE_STRUCT struct mp_sub_filter_opts

const struct m_sub_options mp_sub_filter_opts = {
    .opts = (const struct m_option[]){
        {"sdh", OPT_BOOL(sub_filter_SDH)},
        {"sdh-harder", OPT_BOOL(sub_filter_SDH_harder)},
        {"sdh-enclosures", OPT_STRINGLIST(sub_filter_SDH_enclosures)},
        {"regex-enable", OPT_BOOL(rf_enable)},
        {"regex-plain", OPT_BOOL(rf_plain)},
        {"regex", OPT_STRINGLIST(rf_items)},
        {"jsre", OPT_STRINGLIST(jsre_items)},
        {"regex-warn", OPT_BOOL(rf_warn)},
        {0}
    },
    .size = sizeof(OPT_BASE_STRUCT),
    .defaults = &(OPT_BASE_STRUCT){
        .sub_filter_SDH_enclosures = (char *[]) {
            "()",
            "[]",
            "\uFF08\uFF09",
            NULL
        },
        .rf_enable = true,
    },
    .change_flags = UPDATE_SUB_FILT,
};

static bool get_mangle_matrices(struct sd *sd, struct mangle_matrices *m);
static void mangle_color(struct mangle_matrices *m, int bits, int rgb[3]);
static void mangle_colors(struct sd *sd, struct sub_bitmaps *parts);
static void fill_plaintext(struct sd *sd, double pts);
#if HAVE_ASS_COMPOSITOR
static bool use_compositor(const struct sd *sd, const ASS_Track *track, bool converted);
#endif

static const struct sd_filter_functions *const filters[] = {
    // Note: list order defines filter order.
    &sd_filter_sdh,
#if HAVE_POSIX
    &sd_filter_regex,
#endif
#if HAVE_JAVASCRIPT
    &sd_filter_jsre,
#endif
    NULL,
};

// Add default styles, if the track does not have any styles yet.
// Apply style overrides if the user provides any.
static void mp_ass_add_default_styles(struct sd *sd, ASS_Track *track, struct mp_subtitle_opts *opts,
                                      struct mp_subtitle_shared_opts *shared_opts)
{
    if (opts->ass_styles_file && shared_opts->ass_style_override[sd->order]) {
        char *file = mp_get_user_path(NULL, sd->global, opts->ass_styles_file);
        ass_read_styles(track, file, NULL);
        talloc_free(file);
    }

    if (track->n_styles == 0) {
        if (!track->PlayResY) {
            track->PlayResX = MP_ASS_FONT_PLAYRESX;
            track->PlayResY = MP_ASS_FONT_PLAYRESY;
        }
        track->Kerning = true;
        int sid = ass_alloc_style(track);
        track->default_style = sid;
        ASS_Style *style = track->styles + sid;
        style->Name = strdup("Default");
        mp_ass_set_style(style, track->PlayResY, opts->sub_style);
    }

    if (shared_opts->ass_style_override[sd->order])
        ass_process_force_style(track);
}

static const char *const font_mimetypes[] = {
    "application/x-truetype-font",
    "application/vnd.ms-opentype",
    "application/x-font-otf",
    "application/x-font-ttf",
    "application/x-font", // probably incorrect
    "application/font-sfnt",
    "font/collection",
    "font/otf",
    "font/sfnt",
    "font/ttf",
    NULL
};

static const char *const font_exts[] = {".ttf", ".ttc", ".otf", ".otc", NULL};

static bool attachment_is_font(struct mp_log *log, struct demux_attachment *f)
{
    if (!f->name || !f->type || !f->data || !f->data_size)
        return false;
    for (int n = 0; font_mimetypes[n]; n++) {
        if (strcmp(font_mimetypes[n], f->type) == 0)
            return true;
    }
    // fallback: match against file extension
    char *ext = strlen(f->name) > 4 ? f->name + strlen(f->name) - 4 : "";
    for (int n = 0; font_exts[n]; n++) {
        if (strcasecmp(ext, font_exts[n]) == 0) {
            mp_warn(log, "Loading font attachment '%s' with MIME type %s. "
                    "Assuming this is a broken Matroska file, which was "
                    "muxed without setting a correct font MIME type.\n",
                    f->name, f->type);
            return true;
        }
    }
    return false;
}

static void add_subtitle_fonts(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct mp_subtitle_opts *opts = sd->opts;
    if (!opts->ass_enabled || !opts->use_embedded_fonts || !sd->attachments)
        return;
    for (int i = 0; i < sd->attachments->num_entries; i++) {
        struct demux_attachment *f = &sd->attachments->entries[i];
        if (attachment_is_font(sd->log, f))
            ass_add_font(ctx->ass_library, f->name, f->data, f->data_size);
    }
}

static void filters_destroy(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;

    for (int n = 0; n < ctx->num_filters; n++) {
        struct sd_filter *ft = ctx->filters[n];
        if (ft->driver->uninit)
            ft->driver->uninit(ft);
        talloc_free(ft);
    }
    ctx->num_filters = 0;
}

static void filters_init(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;

    filters_destroy(sd);

    for (int n = 0; filters[n]; n++) {
        struct sd_filter *ft = talloc_ptrtype(ctx, ft);
        *ft = (struct sd_filter){
            .global = sd->global,
            .log = sd->log,
            .packet_pool = demux_packet_pool_get(sd->global),
            .opts = mp_get_config_group(ft, sd->global, &mp_sub_filter_opts),
            .driver = filters[n],
            .codec = "ass",
            .event_format = talloc_strdup(ft, ctx->ass_track->event_format),
        };
        if (ft->driver->init(ft)) {
            MP_TARRAY_APPEND(ctx, ctx->filters, ctx->num_filters, ft);
        } else {
            talloc_free(ft);
        }
    }
}

// Has to be called before destroying the renderer.
static void destroy_compositor(struct sd_ass_priv *ctx)
{
#if HAVE_ASS_COMPOSITOR
    ass_compositor_free(ctx->compositor);
    ctx->compositor = NULL;
#endif
}

static void enable_output(struct sd *sd, bool enable)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (enable == !!ctx->ass_renderer)
        return;
    if (ctx->ass_renderer) {
        destroy_compositor(ctx);
        ass_renderer_done(ctx->ass_renderer);
        ctx->ass_renderer = NULL;
    } else {
        ctx->ass_renderer = ass_renderer_init(ctx->ass_library);

        mp_ass_configure_fonts(ctx->ass_renderer, sd->opts->sub_style,
                               sd->global, sd->log);
    }
}

#if HAVE_ASS_GROUPS
static const struct m_option group_list = {.type = CONF_TYPE_STRING_LIST};

static void update_hidden_groups(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    char ***old = &ctx->hidden_groups, ***new = &sd->opts->ass_hide_groups;
    if (m_option_equal(&group_list, old, new))
        return;
    for (int n = 0; *old && (*old)[n]; n++)
        ass_track_set_group_hidden(ctx->ass_track, (*old)[n], 0);
    for (int n = 0; *new && (*new)[n]; n++) {
        if (ass_track_set_group_hidden(ctx->ass_track, (*new)[n], 1) < 0)
            MP_WARN(sd, "Can't hide the group '%s'.\n", (*new)[n]);
    }
    m_option_copy(&group_list, old, new);
}
#endif

#if HAVE_ASS_COMPOSITOR
// Whether libass uses the colors of a font for some of the text by default. Has
// to be the same as is_emoji() in libass, so that symbols like U+2605 or U+266A,
// which are common in complex scripts, don't count.
static bool contains_emoji(bstr text)
{
    static const struct { int first, last; } ranges[] = {
        {0x231A, 0x231B}, {0x23E9, 0x23EC}, {0x23F0, 0x23F0},
        {0x23F3, 0x23F3}, {0x25FD, 0x25FE}, {0x2614, 0x2615},
        {0x2648, 0x2653}, {0x267F, 0x267F}, {0x2693, 0x2693},
        {0x26A1, 0x26A1}, {0x26AA, 0x26AB}, {0x26BD, 0x26BE},
        {0x26C4, 0x26C5}, {0x26CE, 0x26CE}, {0x26D4, 0x26D4},
        {0x26EA, 0x26EA}, {0x26F2, 0x26F3}, {0x26F5, 0x26F5},
        {0x26FA, 0x26FA}, {0x26FD, 0x26FD}, {0x2705, 0x2705},
        {0x270A, 0x270B}, {0x2728, 0x2728}, {0x274C, 0x274C},
        {0x274E, 0x274E}, {0x2753, 0x2755}, {0x2757, 0x2757},
        {0x2795, 0x2797}, {0x27B0, 0x27B0}, {0x27BF, 0x27BF},
        {0x2B1B, 0x2B1C}, {0x2B50, 0x2B50}, {0x2B55, 0x2B55},
        {0x1F004, 0x1F004}, {0x1F0CF, 0x1F0CF}, {0x1F18E, 0x1F18E},
        {0x1F191, 0x1F19A}, {0x1F1E6, 0x1FAFF},
    };
    while (text.len) {
        int c = bstr_decode_partial_utf8(&text);
        if (c < 0x231A)
            continue;
        if (c == 0xFE0F)
            return true;
        for (int n = 0; n < MP_ARRAY_SIZE(ranges) && c >= ranges[n].first; n++) {
            if (c <= ranges[n].last)
                return true;
        }
    }
    return false;
}

static void check_emoji(struct sd_ass_priv *ctx, bstr text)
{
    if (ctx->has_emoji || !contains_emoji(text))
        return;
    ctx->has_emoji = true;
    ctx->ass_configured = false; // for ASS_FEATURE_COLOR_GLYPHS
}
#endif

static void assobjects_init(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct mp_subtitle_opts *opts = sd->opts;
    struct mp_subtitle_shared_opts *shared_opts = sd->shared_opts;

    ctx->ass_library = mp_ass_init(sd->global, sd->opts->sub_style, sd->log);
    ass_set_extract_fonts(ctx->ass_library, opts->use_embedded_fonts);

    add_subtitle_fonts(sd);

    if (shared_opts->ass_style_override[sd->order])
        ass_set_style_overrides(ctx->ass_library, opts->ass_style_override_list);

    ctx->ass_track = ass_new_track(ctx->ass_library);
    ctx->ass_track->track_type = TRACK_TYPE_ASS;

    ctx->shadow_track = ass_new_track(ctx->ass_library);
    ctx->shadow_track->PlayResX = MP_ASS_FONT_PLAYRESX;
    ctx->shadow_track->PlayResY = MP_ASS_FONT_PLAYRESY;
    mp_ass_add_default_styles(sd, ctx->shadow_track, opts, shared_opts);

    char *extradata = sd->codec->extradata;
    int extradata_size = sd->codec->extradata_size;
    if (ctx->converter) {
        extradata = lavc_conv_get_extradata(ctx->converter);
        extradata_size = extradata ? strlen(extradata) : 0;
    }
    if (extradata)
        ass_process_codec_private(ctx->ass_track, extradata, extradata_size);
#if HAVE_ASS_COMPOSITOR
    ctx->has_emoji = false;
    // Usually there are no lines yet.
    for (int n = 0; n < ctx->ass_track->n_events; n++)
        check_emoji(ctx, bstr0(ctx->ass_track->events[n].Text));
#endif

    mp_ass_add_default_styles(sd, ctx->ass_track, opts, shared_opts);

#if LIBASS_VERSION >= 0x01302000
    ass_set_check_readorder(ctx->ass_track, sd->opts->sub_clear_on_seek ? 0 : 1);
#endif

#if LIBASS_VERSION >= 0x01703010
    ass_configure_prune(ctx->ass_track, sd->opts->ass_prune_delay * 1000.0);
#endif

#if HAVE_ASS_GROUPS
    update_hidden_groups(sd);
#endif

    enable_output(sd, true);
    ass_set_cache_limits(ctx->ass_renderer, sd->opts->sub_glyph_limit, sd->opts->sub_bitmap_max_size);
}

static void assobjects_destroy(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;

    ass_free_track(ctx->ass_track);
    ass_free_track(ctx->shadow_track);
#if HAVE_ASS_GROUPS
    m_option_free(&group_list, &ctx->hidden_groups);
#endif
    enable_output(sd, false);
    ass_library_done(ctx->ass_library);
}

static int init(struct sd *sd)
{
    struct sd_ass_priv *ctx = talloc_zero(sd, struct sd_ass_priv);
    sd->priv = ctx;

    // Note: accept "null" as alias for "ass", so EDL delay_open subtitle
    //       streams work.
    if (strcmp(sd->codec->codec, "ass") != 0 &&
        strcmp(sd->codec->codec, "null") != 0)
    {
        ctx->is_converted = true;
        ctx->converter = lavc_conv_create(sd);
        if (!ctx->converter)
            return -1;
    }

    assobjects_init(sd);
    filters_init(sd);

    ctx->packer = mp_sub_packer_alloc(ctx);

    // Subtitles does not have any profile value, so put the converted type as a profile.
    const char *_Atomic *desc = ctx->converter ? &sd->codec->codec_profile : &sd->codec->codec_desc;
    switch (ctx->ass_track->track_type) {
    case TRACK_TYPE_ASS:
        *desc = "Advanced Sub Station Alpha";
        break;
    case TRACK_TYPE_SSA:
        *desc = "Sub Station Alpha";
        break;
    }

    return 0;
}

// Check if subtitle has events that would cause it to be animated inside {}
static bool is_animated(const char *str)
{
    const char *begin = str;
    while ((str = strchr(str, '{'))) {
        if (str++ > begin && str[-2] == '\\')
            continue;

        const char *end = strchr(str, '}');
        if (!end)
            return false;

        while ((str = memchr(str, '\\', end - str))) {
            while (str[0] == '\\')
                ++str;
            while (str[0] == ' ' || str[0] == '\t')
                ++str;
            if (str[0] == 'k' || str[0] == 'K' || str[0] == 't' ||
                (str[0] == 'f' && str[1] == 'a' && str[2] == 'd') ||
                (str[0] == 'm' && str[1] == 'o' && str[2] == 'v' && str[3] == 'e'))
            {
                return true;
            }
        }

        str = end + 1;
    }

    return false;
}

// Note: pkt is not necessarily a fully valid refcounted packet.
static void filter_and_add(struct sd *sd, struct demux_packet *pkt)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct demux_packet *orig_pkt = pkt;
    ASS_Track *track = ctx->ass_track;
    int old_n_events = track->n_events;

    for (int n = 0; n < ctx->num_filters; n++) {
        struct sd_filter *ft = ctx->filters[n];
        struct demux_packet *npkt = ft->driver->filter(ft, pkt);
        if (pkt != npkt && pkt != orig_pkt)
            talloc_free(pkt);
        pkt = npkt;
        if (!pkt)
            return;
    }

    ass_process_chunk(ctx->ass_track, pkt->buffer, pkt->len,
                      floor(pkt->pts * 1000 + 1e-6),
                      floor(pkt->duration * 1000 + 1e-6));
#if HAVE_ASS_COMPOSITOR
    // Lines can arrive during playback, but always before they are displayed.
    // This adds one at the end, or none if it's a duplicate.
    if (track->n_events)
        check_emoji(ctx, bstr0(track->events[track->n_events - 1].Text));
#endif
    if (pkt != orig_pkt)
        talloc_free(pkt);
    // the seen and animated state is kept on the original packet
    pkt = orig_pkt;

    // This bookkeeping only has any practical use for ASS subs
    // over a VO with no video.
    if (!ctx->is_converted) {
        if (!pkt->seen) {
            for (int n = track->n_events - 1; n >= 0; n--) {
                if (n + 1 == old_n_events || pkt->animated == 1)
                    break;
                ASS_Event *event = &track->events[n];
                // Might as well mark pkt->animated here with effects if we can.
                pkt->animated = (event->Effect && event->Effect[0]) ? 1 : -1;
                if (ctx->check_animated && pkt->animated != 1)
                    pkt->animated = is_animated(event->Text);
            }
            ctx->seen_packets[pkt->seen_pos].animated = pkt->animated;
        } else {
            if (ctx->check_animated && ctx->seen_packets[pkt->seen_pos].animated == -1) {
                for (int n = track->n_events - 1; n >= 0; n--) {
                    if (n + 1 == old_n_events || pkt->animated == 1)
                        break;
                    ASS_Event *event = &track->events[n];
                    ctx->seen_packets[pkt->seen_pos].animated = is_animated(event->Text);
                    pkt->animated = ctx->seen_packets[pkt->seen_pos].animated;
                }
            } else {
                pkt->animated = ctx->seen_packets[pkt->seen_pos].animated;
            }
        }
    }
}

// 64-bit FNV-1a
static inline uint64_t hash_data(const unsigned char *data, size_t len)
{
    uint64_t hash = 0xcbf29ce484222325; // offset basis
    for (size_t n = 0; n < len; n++)
        hash = (hash ^ data[n]) * 0x100000001b3; // FNV prime
    return hash;
}

// Test if the packet with the given file position and pts was already consumed.
// Return false if the packet is new (and add it to the internal list), and
// return true if it was already seen. Packets without a file position are
// identified by a hash of their contents instead.
static bool check_packet_seen(struct sd *sd, struct demux_packet *packet)
{
    struct sd_ass_priv *priv = sd->priv;
    int64_t sig = packet->pos >= 0 ? packet->pos
                                   : hash_data(packet->buffer, packet->len);
    int a = 0;
    int b = priv->num_seen_packets;
    while (a < b) {
        int mid = a + (b - a) / 2;
        struct seen_packet *seen_packet = &priv->seen_packets[mid];
        if (sig == seen_packet->sig && packet->pts == seen_packet->pts) {
            packet->seen_pos = mid;
            return true;
        }
        if (sig > seen_packet->sig ||
            (sig == seen_packet->sig && packet->pts > seen_packet->pts)) {
            a = mid + 1;
        } else {
            b = mid;
        }
    }
    packet->seen_pos = a;
    MP_TARRAY_INSERT_AT(priv, priv->seen_packets, priv->num_seen_packets, a,
                        (struct seen_packet){sig, packet->pts, -1});
    return false;
}

#define UNKNOWN_DURATION (INT_MAX / 1000)

static void decode(struct sd *sd, struct demux_packet *packet)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->ass_track;

    packet->sub_duration = packet->duration;

    if (ctx->converter) {
        if (!sd->opts->sub_clear_on_seek && check_packet_seen(sd, packet))
            return;

        double sub_pts = 0;
        double sub_duration = 0;
        char **r = lavc_conv_decode(ctx->converter, packet, &sub_pts,
                                    &sub_duration);
        if (sd->opts->sub_stretch_durations ||
            packet->duration < 0 || sub_duration == UINT32_MAX) {
            MP_VERBOSE(sd, "Subtitle with unknown duration.\n");
            sub_duration = UNKNOWN_DURATION;
        }

        for (int n = 0; r && r[n]; n++) {
            struct demux_packet pkt2 = {
                .pts = sub_pts,
                .duration = sub_duration,
                .buffer = r[n],
                .len = strlen(r[n]),
            };
            filter_and_add(sd, &pkt2);
        }
        for (int n = track->n_events - 1; n >= 0; n--) {
            if (track->events[track->n_events - 1].Start == track->events[n].Start)
                continue;
            if (track->events[n].Duration == UNKNOWN_DURATION * 1000) {
                if (track->events[n].Start < track->events[n + 1].Start) {
                    track->events[n].Duration = track->events[n + 1].Start -
                                                track->events[n].Start;
                } else if (track->events[n].Start == track->events[n + 1].Start) {
                    track->events[n].Duration = track->events[n + 1].Duration;
                }
            }
            if (n > 0 && track->events[n].Start != track->events[n - 1].Start)
                break;
        }
    } else {
        // Note that for this packet format, libass has an internal mechanism
        // for discarding duplicate (already seen) packets but we check this
        // anyways for our purposes for ASS subtitles.
        packet->seen = check_packet_seen(sd, packet);
        filter_and_add(sd, packet);
    }
}

// Calculate the height used for scaling subtitle text size so --sub-scale-with-window
// can undo this scale and use frame size instead. The algorithm used is the following:
// - If use_margins is disabled, the text is scaled with the visual size of the video.
// - If use_margins is enabled, the text is scaled with the size of the video
//   as if the video is resized to "fit" the size of the frame.
static float get_libass_scale_height(struct mp_osd_res *dim, bool use_margins)
{
    float vidw = dim->w - (dim->ml + dim->mr);
    float vidh = dim->h - (dim->mt + dim->mb);
    if (!use_margins || vidw < 1.0)
        return vidh;
    else
        return MPMIN(dim->h, dim->w / vidw * vidh);
}

static void configure_ass(struct sd *sd, struct mp_osd_res *dim,
                          bool converted, ASS_Track *track)
{
    struct mp_subtitle_opts *opts = sd->opts;
    struct mp_subtitle_shared_opts *shared_opts = sd->shared_opts;
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Renderer *priv = ctx->ass_renderer;

    ass_set_frame_size(priv, dim->w, dim->h);
    ass_set_margins(priv, dim->mt, dim->mb, dim->ml, dim->mr);

    bool set_use_margins = false;
    float set_sub_pos = 0.0f;
    float set_line_spacing = 0;
    float set_font_scale = 1;
    int set_hinting = 0;
    bool set_scale_with_window = false;
    bool set_scale_by_window = true;
    bool total_override = false;

    // With forced overrides, apply the --sub-* specific options
    if (converted || shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_FORCE) {
        set_scale_with_window = opts->sub_scale_with_window;
        set_use_margins = opts->sub_use_margins;
        set_scale_by_window = opts->sub_scale_by_window;
        total_override = true;
    } else {
        set_scale_with_window = opts->ass_scale_with_window;
        set_use_margins = opts->ass_use_margins;
    }
    if (converted || shared_opts->ass_style_override[sd->order]) {
        set_sub_pos = 100.0f - shared_opts->sub_pos[sd->order];
        set_line_spacing = opts->sub_line_spacing;
        set_hinting = opts->sub_hinting;
    }
    if (total_override || shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_SCALE) {
        set_font_scale = shared_opts->sub_scale[sd->order];
    }
    if (set_scale_with_window) {
        set_font_scale *= dim->h / MPMAX(get_libass_scale_height(dim, set_use_margins), 1);
    }
    if (!set_scale_by_window) {
        double factor = dim->h / 720.0;
        if (factor != 0.0)
            set_font_scale /= factor;
    }
    ass_set_use_margins(priv, set_use_margins);
    ass_set_line_position(priv, set_sub_pos);
    ass_set_shaper(priv, opts->sub_shaper);
    int set_force_flags = 0;
    if (total_override) {
        set_force_flags |= ASS_OVERRIDE_BIT_FONT_NAME
                            | ASS_OVERRIDE_BIT_FONT_SIZE_FIELDS
                            | ASS_OVERRIDE_BIT_COLORS
                            | ASS_OVERRIDE_BIT_BORDER;
        if (!opts->sub_scale_signs)
            set_force_flags |= ASS_OVERRIDE_BIT_SELECTIVE_FONT_SCALE;
#if LIBASS_VERSION >= 0x01703020
        set_force_flags |= ASS_OVERRIDE_BIT_BLUR;
#endif
    }
    if (shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_SCALE &&
        !opts->sub_scale_signs)
        set_force_flags |= ASS_OVERRIDE_BIT_SELECTIVE_FONT_SCALE;
    if (converted)
        set_force_flags |= ASS_OVERRIDE_BIT_ALIGNMENT;
#if LIBASS_VERSION >= 0x01306000
    if ((converted || shared_opts->ass_style_override[sd->order]) && opts->ass_justify)
        set_force_flags |= ASS_OVERRIDE_BIT_JUSTIFY;
#endif
    ass_set_selective_style_override_enabled(priv, set_force_flags);
    ASS_Style style = {0};
    mp_ass_set_style(&style, MP_ASS_FONT_PLAYRESY, opts->sub_style);
    ass_set_selective_style_override(priv, &style);
    free(style.FontName);
    if (converted && track->default_style < track->n_styles) {
        mp_ass_set_style(track->styles + track->default_style,
                         track->PlayResY, opts->sub_style);
    }
#if HAVE_ASS_COMPOSITOR
    ass_track_set_feature(track, ASS_FEATURE_COLOR_GLYPHS,
                          use_compositor(sd, track, converted) && opts->ass_color_glyphs);
#endif
    ass_set_font_scale(priv, set_font_scale);
    ass_set_hinting(priv, set_hinting);
    ass_set_line_spacing(priv, set_line_spacing);
#if LIBASS_VERSION >= 0x01600010
    if (converted) {
        ass_track_set_feature(track, ASS_FEATURE_WRAP_UNICODE, 1);
        if (!opts->sub_vsfilter_bidi_compat) {
            for (int n = 0; n < track->n_styles; n++) {
                track->styles[n].Encoding = -1;
            }
            ass_track_set_feature(track, ASS_FEATURE_BIDI_BRACKETS, 1);
            ass_track_set_feature(track, ASS_FEATURE_WHOLE_TEXT_LAYOUT, 1);
        }
    }
#endif
    if (converted) {
        bool override_playres = true;
        char **ass_style_override_list = opts->ass_style_override_list;
        for (int i = 0; ass_style_override_list && ass_style_override_list[i]; i++) {
            if (bstr_find0(bstr0(ass_style_override_list[i]), "PlayResX") >= 0)
                override_playres = false;
        }

        // srt to ass conversion from ffmpeg has fixed PlayResX of 384 with an
        // aspect of 4:3. Starting with libass f08f8ea5 (pre 0.17) PlayResX
        // affects shadow and border widths, among others, so to render borders
        // and shadows correctly, we adjust PlayResX according to the DAR.
        // But PlayResX also affects margins, so we adjust those too.
        // This should ensure basic srt-to-ass ffmpeg conversion has correct
        // borders, but there could be other issues with some srt extensions
        // and/or different source formats which would be exposed over time.
        // Make these adjustments only if the user didn't set PlayResX.
        if (override_playres) {
            int vidw = dim->w - (dim->ml + dim->mr);
            int vidh = dim->h - (dim->mt + dim->mb);
            track->PlayResX = track->PlayResY * (double)vidw / MPMAX(vidh, 1);
            // ffmpeg and mpv use a default PlayResX of 384 when it is not known,
            // this comes from VSFilter.
            double fix_margins = track->PlayResX / (double)MP_ASS_FONT_PLAYRESX;
            for (int n = 0; n < track->n_styles; n++) {
                track->styles[n].MarginL = lrint(track->styles[n].MarginL * fix_margins);
                track->styles[n].MarginR = lrint(track->styles[n].MarginR * fix_margins);
                track->styles[n].MarginV = lrint(track->styles[n].MarginV * set_font_scale);
            }
        }
    }
}

// Whether an event isn't displayed because of --sub-ass-hide-groups.
static bool is_event_hidden(ASS_Track *track, int index)
{
#if HAVE_ASS_EVENT_HIDDEN
    return ass_track_is_event_hidden(track, index);
#else
    return false;
#endif
}

static bool has_overrides(char *s)
{
    if (!s)
        return false;
    return strstr(s, "\\pos") || strstr(s, "\\move") || strstr(s, "\\clip") ||
           strstr(s, "\\iclip") || strstr(s, "\\org") || strstr(s, "\\p");
}

#define END(ev) ((ev)->Start + (ev)->Duration)

static long long find_timestamp(struct sd *sd, double pts)
{
    struct sd_ass_priv *priv = sd->priv;
    if (pts == MP_NOPTS_VALUE)
        return 0;

    long long ts = floor(pts * 1000 + 1e-6);

    if (!sd->opts->sub_fix_timing ||
        sd->shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_NONE)
        return ts;

    // Try to fix small gaps and overlaps.
    ASS_Track *track = priv->ass_track;
    int threshold = sd->opts->sub_fix_timing_threshold;
    int keep = sd->opts->sub_fix_timing_keep;

    // Find the "current" event.
    ASS_Event *ev[2] = {0};
    int n_ev = 0;
    for (int n = 0; n < track->n_events; n++) {
        ASS_Event *event = &track->events[n];
        if (ts >= event->Start - threshold && ts <= END(event) + threshold &&
            !is_event_hidden(track, n))
        {
            if (n_ev >= MP_ARRAY_SIZE(ev))
                return ts; // multiple overlaps - give up (probably complex subs)
            ev[n_ev++] = event;
        }
    }

    if (n_ev != 2)
        return ts;

    // Simple/minor heuristic against destroying typesetting.
    if (ev[0]->Style != ev[1]->Style || has_overrides(ev[0]->Text) ||
        has_overrides(ev[1]->Text))
        return ts;

    // Sort by start timestamps.
    if (ev[0]->Start > ev[1]->Start)
        MPSWAP(ASS_Event*, ev[0], ev[1]);

    // We want to fix partial overlaps only.
    if (END(ev[0]) >= END(ev[1]))
        return ts;

    if (ev[0]->Duration < keep || ev[1]->Duration < keep)
        return ts;

    // Gap between the events -> move ts to show the end of the first event.
    if (ts >= END(ev[0]) && ts < ev[1]->Start && END(ev[0]) < ev[1]->Start &&
        END(ev[0]) + threshold >= ev[1]->Start)
        return END(ev[0]) - 1;

    // Overlap -> move ts to the (exclusive) end of the first event.
    // Relies on the fact that the ASS_Renderer has no overlap registered, even
    // if there is one. This happens to work because we never render the
    // overlapped state, and libass never resolves a collision.
    if (ts >= ev[1]->Start && ts <= END(ev[0]) && END(ev[0]) > ev[1]->Start &&
        END(ev[0]) <= ev[1]->Start + threshold)
        return END(ev[0]);

    return ts;
}

#undef END

#if HAVE_ASS_COMPOSITOR
// Compress luminance while keeping the ratio of all components, and then reduce
// the saturation of colors outside of the gamut without changing their hue.
static void tone_map_color(const struct color_map *map, float rgb[3])
{
    const float min = PL_COLOR_HDR_BLACK;
    struct pl_tone_map_params tone = {
        .function = &pl_tone_map_bt2390,
        .constants = {PL_TONE_MAP_CONSTANTS},
        .input_scaling = PL_HDR_NITS,
        .output_scaling = PL_HDR_NITS,
        .input_min = min,
        .input_max = map->peak,
        .output_min = min,
        .output_max = map->white,
    };
    float max = MPMAX(MPMAX(rgb[0], rgb[1]), rgb[2]) * PL_COLOR_SDR_WHITE;
    if (max > min) {
        float res = pl_tone_map_sample(MPMIN(max, map->peak), &tone);
        for (int n = 0; n < 3; n++)
            rgb[n] *= res / max;
    }

    const struct pl_raw_primaries *src = pl_raw_primaries_get(map->src.primaries);
    const struct pl_raw_primaries *dst = pl_raw_primaries_get(map->dst.primaries);
    struct pl_gamut_map_params gamut = {
        .function = &pl_gamut_map_perceptual,
        .constants = {PL_GAMUT_MAP_CONSTANTS},
        .input_gamut = *src,
        .output_gamut = *dst,
        .min_luma = pl_hdr_rescale(PL_HDR_NITS, PL_HDR_PQ, min),
        .max_luma = pl_hdr_rescale(PL_HDR_NITS, PL_HDR_PQ, map->white),
    };
    pl_matrix3x3 rgb2lms = pl_ipt_rgb2lms(src), lms2rgb = pl_ipt_lms2rgb(dst);
    pl_matrix3x3_apply(&rgb2lms, rgb);
    for (int n = 0; n < 3; n++)
        rgb[n] = pl_hdr_rescale(PL_HDR_NORM, PL_HDR_PQ, MPMAX(rgb[n], 0));
    pl_matrix3x3_apply(&pl_ipt_lms2ipt, rgb);
    pl_gamut_map_sample(rgb, &gamut);
    pl_matrix3x3_apply(&pl_ipt_ipt2lms, rgb);
    for (int n = 0; n < 3; n++)
        rgb[n] = pl_hdr_rescale(PL_HDR_PQ, PL_HDR_NORM, MPMAX(rgb[n], 0));
    pl_matrix3x3_apply(&lms2rgb, rgb);
    for (int n = 0; n < 3; n++)
        rgb[n] = MPMAX(rgb[n] * PL_COLOR_SDR_WHITE / map->white, 0);
}

static void map_color(struct color_map *map, float rgb[3])
{
    if (!map->enabled)
        return;
    if (map->tone_map) {
        // Scripts can have colors with 16 bits per component
        uint64_t key = 1ull << 48;
        for (int n = 0; n < 3; n++)
            key |= (uint64_t)lrintf(MPCLAMP(rgb[n], 0, 1) * 65535) << (16 * n);
        int pos = (key * 11400714819323198485ull) >> 58;
        if (map->cache[pos].key != key) {
            float res[3] = {rgb[0], rgb[1], rgb[2]};
            pl_color_linearize(&map->src, res);
            for (int n = 0; n < 3; n++)
                res[n] *= map->gain;
            tone_map_color(map, res);
            pl_color_delinearize(&map->dst, res);
            map->cache[pos].key = key;
            memcpy(map->cache[pos].rgb, res, sizeof(res));
        }
        memcpy(rgb, map->cache[pos].rgb, sizeof(map->cache[pos].rgb));
        return;
    }
    pl_color_linearize(&map->src, rgb);
    pl_matrix3x3_apply(&map->primaries, rgb);
    for (int n = 0; n < 3; n++)
        rgb[n] = MPMAX(rgb[n] * map->gain, 0);
    pl_color_delinearize(&map->dst, rgb);
}

static void convert_color(float rgb[3], ASS_ColorSource source,
                          ASS_RegionRole role, void *data)
{
    struct compositor_colors *c = data;
    if (source == ASS_COLOR_FONT) {
        map_color(&c->roles[role].font, rgb);
        return;
    }
    if (c->roles[role].mangle) {
        // VSFilter only knows colors with 8 bits, so round those like it. Don't
        // lose precision of the others.
        int color[3], bits = 8;
        for (int n = 0; n < 3; n++) {
            color[n] = lrintf(rgb[n] * 65535);
            if (color[n] % 257)
                bits = 16;
        }
        for (int n = 0; n < 3 && bits == 8; n++)
            color[n] /= 257;
        mangle_color(&c->matrices, bits, color);
        for (int n = 0; n < 3; n++)
            rgb[n] = color[n] / (float)((1 << bits) - 1);
    }
    map_color(&c->roles[role].script, rgb);
}

static void set_color_map(struct color_map *map, struct pl_color_space src,
                          struct pl_color_space dst, float gain)
{
    // Only the curves matter, luminance is up to the VO
    src.hdr = dst.hdr = (struct pl_hdr_metadata){0};
    if (pl_color_space_equal(&src, &dst) && gain == 1)
        return;
    if (src.transfer == PL_COLOR_TRC_HLG) {
        // Some versions of libplacebo return much smaller values here than
        // pl_color_delinearize() expects. White is 75% according to BT.2408.
        float ref[3] = {0.75, 0.75, 0.75};
        pl_color_linearize(&src, ref);
        gain /= ref[0];
    }
    *map = (struct color_map){
        .enabled = true,
        .src = src,
        .dst = dst,
        .primaries = pl_get_color_mapping_matrix(pl_raw_primaries_get(src.primaries),
                                                 pl_raw_primaries_get(dst.primaries),
                                                 PL_INTENT_RELATIVE_COLORIMETRIC),
        .gain = gain,
    };
}

// SDR white is mapped to the largest value.
static void set_tone_map(struct color_map *map, struct pl_color_space src,
                         struct pl_color_space dst, float white, float peak)
{
    set_color_map(map, src, dst, 1);
    map->tone_map = true;
    map->white = white;
    map->peak = MPMAX(peak, white);
}

// Luminance of the brightest color. If the script doesn't declare it, assume the
// most common peak luminance of mastering displays.
static float get_script_peak(const ASS_Track *track)
{
#if HAVE_ASS_PEAK_LUMINANCE
    // The library can be older than the headers
    if (ass_library_version() >= 0x01705002 && track->PeakLuminance)
        return track->PeakLuminance;
#endif
    return 1000;
}

// What the headers of the script declare, 0 for anything unspecified.
static struct pl_color_space get_script_color(const ASS_Track *track)
{
    static const enum pl_color_primaries primaries[] = {
        [ASS_PRIMARIES_BT709]       = PL_COLOR_PRIM_BT_709,
        [ASS_PRIMARIES_BT2020]      = PL_COLOR_PRIM_BT_2020,
        [ASS_PRIMARIES_DISPLAY_P3]  = PL_COLOR_PRIM_DISPLAY_P3,
        [ASS_PRIMARIES_BT601_525]   = PL_COLOR_PRIM_BT_601_525,
        [ASS_PRIMARIES_BT601_625]   = PL_COLOR_PRIM_BT_601_625,
    };
    static const enum pl_color_transfer transfers[] = {
        [ASS_TRANSFER_SDR]      = PL_COLOR_TRC_BT_1886,
        [ASS_TRANSFER_BT1886]   = PL_COLOR_TRC_BT_1886,
        [ASS_TRANSFER_SRGB]     = PL_COLOR_TRC_SRGB,
        [ASS_TRANSFER_PQ]       = PL_COLOR_TRC_PQ,
        [ASS_TRANSFER_HLG]      = PL_COLOR_TRC_HLG,
        [ASS_TRANSFER_LINEAR]   = PL_COLOR_TRC_LINEAR,
    };
    struct pl_color_space color = {0};
    // Has to be brighter than black for tone and gamut mapping
    if (track->ReferenceWhite)
        color.hdr.max_luma = MPMAX(track->ReferenceWhite, 1);
    if (track->ColorPrimaries < MP_ARRAY_SIZE(primaries))
        color.primaries = primaries[track->ColorPrimaries];
    if (track->TransferFunction < MP_ARRAY_SIZE(transfers))
        color.transfer = transfers[track->TransferFunction];
    return color;
}

// Whether typesetting was made for HDR, i.e. isn't displayed like regular text.
static bool is_hdr_script(const ASS_Track *track)
{
    return pl_color_transfer_is_hdr(get_script_color(track).transfer);
}

static bool use_compositor(const struct sd *sd, const ASS_Track *track, bool converted)
{
    if (sd->opts->ass_compositor >= 0)
        return sd->opts->ass_compositor;
    // Only for scripts with emoji or headers which don't have an effect without
    // it, as many or large signs can be slower. For plain text it doesn't matter.
    const struct sd_ass_priv *ctx = sd->priv;
    return converted || is_hdr_script(track) || track->ReferenceWhite > 0 ||
           track->ColorMatch == ASS_COLOR_MATCH_GENERIC ||
           (ctx->has_emoji && sd->opts->ass_color_glyphs);
}

// Whether typesetting is made for a video like this, so its color space is used.
static bool has_video_typesetting(const struct sd_ass_priv *ctx, const ASS_Track *track)
{
    const struct pl_color_space *video = &ctx->video_params.color;
    if (pl_color_transfer_is_hdr(video->transfer))
        return is_hdr_script(track);
    return video->primaries && video->transfer && !is_hdr_script(track) &&
           track->ColorMatch != ASS_COLOR_MATCH_GENERIC;
}

// Whether the colors of the script are used like those of the video, which is SDR.
static bool matches_sdr_video(const struct sd_ass_priv *ctx, const ASS_Track *track)
{
    return !pl_color_transfer_is_hdr(ctx->video_params.color.transfer) &&
           has_video_typesetting(ctx, track);
}

static void configure_role(struct sd *sd, const ASS_Track *track, ASS_RegionRole role)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct compositor_colors *c = &ctx->colors;
    struct sub_region_color *region = &c->regions[role];
    struct color_map *script_map = &c->roles[role].script;
    struct color_map *font_map = &c->roles[role].font;

    struct pl_color_space video = {
        .primaries = ctx->video_params.color.primaries,
        .transfer = ctx->video_params.color.transfer,
    };
    bool video_known = video.primaries && video.transfer;
    bool video_hdr = pl_color_transfer_is_hdr(video.transfer);
    bool regions = ctx->compositor_format == SUBBITMAP_REGIONS;
    // Whether the VO can convert HDR typesetting like the video
    bool hdr_typesetting = regions || (ctx->video_colors && video_hdr);
    struct pl_color_space script = get_script_color(track);
    // The gain is only needed between SDR and HDR
    float white = script.hdr.max_luma ? script.hdr.max_luma / PL_COLOR_SDR_WHITE : 1;
    float peak = get_script_peak(track);

    if (is_hdr_script(track)) {
        // Dialogue is always sRGB. On SDR video, only convert primaries, so that
        // it's as bright as in SDR scripts.
        if (role == ASS_ROLE_DIALOGUE) {
            if (video_hdr) {
                region->mode = SUB_COLOR_SPACE;
                region->space = pl_color_space_srgb;
                region->space.hdr.max_luma = script.hdr.max_luma;
            } else if (regions && video_known) {
                struct pl_color_space text = {
                    .primaries = PL_COLOR_PRIM_BT_709,
                    .transfer = video.transfer,
                };
                set_color_map(script_map, text, video, 1);
                set_color_map(font_map, pl_color_space_srgb, video, 1);
            }
            return;
        }
        // Convert typesetting to the color space of the video, so that it's
        // processed like the video.
        if (!script.primaries)
            script.primaries = PL_COLOR_PRIM_BT_2020;
        // There is no old VSFilter to be compatible with without the header
        if (video_hdr && track->YCbCrMatrix != YCBCR_DEFAULT)
            c->roles[role].mangle = get_mangle_matrices(sd, &c->matrices);
        if (hdr_typesetting && video_known) {
            if (video_hdr) {
                set_color_map(script_map, script, video, 1);
            } else {
                set_tone_map(script_map, script, video, white * PL_COLOR_SDR_WHITE, peak);
            }
            set_color_map(font_map, pl_color_space_srgb, video, video_hdr ? white : 1);
            if (video_hdr)
                region->mode = SUB_COLOR_VIDEO;
        } else {
            set_tone_map(script_map, script, pl_color_space_srgb, white * PL_COLOR_SDR_WHITE, peak);
        }
        return;
    }

    bool declared = script.primaries || script.transfer || script.hdr.max_luma;
    if (!script.primaries)
        script.primaries = PL_COLOR_PRIM_BT_709;
    if (!script.transfer)
        script.transfer = PL_COLOR_TRC_SRGB;

    if (track->ColorMatch == ASS_COLOR_MATCH_GENERIC && !video_hdr) {
        // Convert explicitly, as libplacebo doesn't clip colors out of gamut.
        // Other VOs expect sRGB.
        struct pl_color_space dst = regions && video_known ? video : pl_color_space_srgb;
        set_color_map(script_map, script, dst, 1);
        set_color_map(font_map, pl_color_space_srgb, dst, 1);
        return;
    }

    // Never convert colors of other SDR scripts on SDR video because of
    // headers, as they are supposed to match the video. If a script wasn't made
    // for a certain video, it wasn't made for old VSFilter without the header.
    if (track->ColorMatch != ASS_COLOR_MATCH_GENERIC || track->YCbCrMatrix != YCBCR_DEFAULT)
        c->roles[role].mangle = get_mangle_matrices(sd, &c->matrices);
    if (video_hdr) {
        if (regions && declared) {
            region->mode = SUB_COLOR_SPACE;
            region->space = script;
            set_color_map(font_map, pl_color_space_srgb, script, 1);
        }
    } else if ((regions || ctx->video_colors) && video_known) {
        set_color_map(font_map, pl_color_space_srgb, video, 1);
        if (regions && role == ASS_ROLE_TYPESETTING && ctx->blend_signs)
            region->mode = SUB_COLOR_VIDEO;
    }
}

// VOs assume that subtitles use the color space of SDR video if
// sub_bitmaps.video_color_space is set. This is right for colors from the ASS
// file only, so convert those from fonts to it.
static void configure_colors(struct sd *sd, const ASS_Track *track, bool video_color_space)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct compositor_colors *c = &ctx->colors;
    *c = (struct compositor_colors){0};
    bool convert = false;
    for (int role = 0; video_color_space && role < MP_ARRAY_SIZE(c->roles); role++) {
        configure_role(sd, track, role);
        convert |= c->roles[role].mangle || c->roles[role].script.enabled ||
                   c->roles[role].font.enabled;
    }
    ass_compositor_set_color_func(ctx->compositor, convert ? convert_color : NULL, c);
    ctx->colors_configured = true;
}

static void unref_frame(void *frame)
{
    ass_frame_unref(frame);
}

// Let libass render typesetting in the resolution of the video, if enabled and
// if this isn't the one used anyway.
static bool set_signs_res(struct sd *sd, bool enable, struct sub_region_res *res)
{
#if HAVE_ASS_ROLE_SIZE
    struct sd_ass_priv *ctx = sd->priv;
    const struct mp_image_params *params = &ctx->video_params;
    const struct mp_osd_res *dim = &ctx->osd;
    int w = params->w, h = params->h;
    if (mp_image_crop_valid(params)) {
        w = mp_rect_w(params->crop);
        h = mp_rect_h(params->crop);
    }
    if (params->rotate % 180 == 90)
        MPSWAP(int, w, h);
    int dst_w = dim->w - dim->ml - dim->mr, dst_h = dim->h - dim->mt - dim->mb;
    if (enable && sd->opts->ass_signs_res && ctx->scale_signs && w > 0 && h > 0 &&
        dst_w > 0 && dst_h > 0 && (w != dst_w || h != dst_h) &&
        !ass_compositor_set_role_size(ctx->compositor, ASS_ROLE_TYPESETTING, w, h))
    {
        *res = (struct sub_region_res){
            .x = dim->ml,
            .y = dim->mt,
            .scale_x = dst_w / (float)w,
            .scale_y = dst_h / (float)h,
        };
        return true;
    }
    ass_compositor_set_role_size(ctx->compositor, ASS_ROLE_TYPESETTING, 0, 0);
#endif
    return false;
}

static struct sub_bitmaps *get_compositor_bitmaps(struct sd *sd, ASS_Track *track,
                                                  long long ts, int format,
                                                  bool video_color_space)
{
    static _Atomic uint64_t last_id;
    struct sd_ass_priv *ctx = sd->priv;

    if (format != SUBBITMAP_REGIONS)
        format = SUBBITMAP_BGRA;

    // 8 bits aren't enough for blending with PQ, or before converting colors
    bool deep = format == SUBBITMAP_REGIONS && video_color_space &&
                has_video_typesetting(ctx, track) &&
                (ctx->blend_signs || pl_color_transfer_is_hdr(ctx->video_params.color.transfer));
    if (ctx->compositor && ctx->compositor_deep != deep)
        destroy_compositor(ctx);
    if (!ctx->compositor) {
        ctx->compositor = ass_compositor_new(ctx->ass_renderer,
                                             deep ? ASS_PIXFMT_RGBA16 : ASS_PIXFMT_BGRA8);
        if (!ctx->compositor)
            return NULL;
#if HAVE_ASS_ROLE_FORMAT
        // Dialogue doesn't need more than in SDR scripts. As it has the resolution
        // of the screen, this halves what has to be uploaded for it.
        if (deep) {
            ass_compositor_set_role_format(ctx->compositor, ASS_ROLE_DIALOGUE,
                                           ASS_PIXFMT_BGRA8);
        }
#endif
        ctx->compositor_deep = deep;
        ctx->compositor_format = SUBBITMAP_EMPTY;
        ctx->compositor_id = atomic_fetch_add(&last_id, 1) + 1;
    }
    bool new_format = ctx->compositor_format != format;
    if (new_format) {
        ctx->compositor_format = format;
        ctx->colors_configured = false;
    }
    bool new_colors = !ctx->colors_configured;
    if (new_colors)
        configure_colors(sd, track, video_color_space);

    struct sub_region_res region_res = {0};
    bool scaled = set_signs_res(sd, video_color_space && format == SUBBITMAP_REGIONS,
                                &region_res);

    int changed;
    const ASS_Frame *frame = ass_compositor_render(ctx->compositor, track, ts, &changed);
    if (!frame) {
        MP_ERR(sd, "Failed to render subtitles.\n");
        return NULL;
    }
    changed |= new_format || new_colors;

    struct sub_bitmaps imgs = {
        .format = format,
        .change_id = !!changed,
        .id_space = ctx->compositor_id,
        // Otherwise, VOs expect that text in SUBBITMAP_BGRA is sRGB.
        .video_color_space = video_color_space &&
                             (format == SUBBITMAP_REGIONS ||
                              (ctx->video_colors && matches_sdr_video(ctx, track))),
        .region_colors = { ctx->colors.regions[0], ctx->colors.regions[1] },
        .region_res = region_res,
    };
    for (const ASS_Region *r = frame->regions; r; r = r->next) {
        MP_TARRAY_APPEND(ctx, ctx->regions, imgs.num_parts, (struct sub_bitmap) {
            .bitmap = (void *)r->bitmap,
            .stride = r->stride,
            .w = r->w, .h = r->h,
            .x = r->dst_x, .y = r->dst_y,
            .dw = r->w, .dh = r->h,
            .id = r->id,
            .region_color = r->role,
#if HAVE_ASS_ROLE_FORMAT
            .region_deep = r->format == ASS_PIXFMT_RGBA16,
#else
            .region_deep = deep,
#endif
            .region_scaled = scaled && r->role == ASS_ROLE_TYPESETTING,
            .bgra.video_color_space = format == SUBBITMAP_BGRA &&
                ctx->colors.regions[r->role].mode == SUB_COLOR_VIDEO,
        });
    }
    imgs.parts = ctx->regions;

    struct sub_bitmaps *res = NULL;
    if (format == SUBBITMAP_REGIONS) {
        // No copy, the frame is kept as long as there are references to this.
        imgs.packed = mp_image_new_custom_ref(NULL, (void *)frame, unref_frame);
        if (imgs.packed) {
            frame = NULL;
            res = sub_bitmaps_copy(&ctx->copy_cache, &imgs);
            talloc_free(imgs.packed);
        }
    } else {
        struct sub_bitmaps packed;
        mp_sub_packer_pack_bgra(ctx->packer, &imgs, changed, &packed);
        res = sub_bitmaps_copy(&ctx->copy_cache, &packed);
    }
    ass_frame_unref(frame);
    return res;
}
#endif

static struct sub_bitmaps *get_bitmaps(struct sd *sd, struct mp_osd_res dim,
                                       int format, double pts)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct mp_subtitle_opts *opts = sd->opts;
    struct mp_subtitle_shared_opts *shared_opts = sd->shared_opts;
    bool no_ass = !opts->ass_enabled ||
        shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_STRIP;
    bool converted = (ctx->is_converted && !lavc_conv_is_styled(ctx->converter)) || no_ass;
    ASS_Track *track = no_ass ? ctx->shadow_track : ctx->ass_track;
    ASS_Renderer *renderer = ctx->ass_renderer;
    struct sub_bitmaps *res = &(struct sub_bitmaps){0};

    // Always update the osd_res
    struct mp_osd_res old_osd = ctx->osd;
    ctx->osd = dim;

    if (pts == MP_NOPTS_VALUE || !renderer)
        goto done;

    // Currently no supported text sub formats support a distinction between forced
    // and unforced lines, so we just assume everything's unforced and discard everything.
    // If we ever see a format that makes this distinction, we can add support here.
    if (opts->sub_forced_events_only)
        goto done;

    double scale = dim.display_par;
    if (!converted && (!shared_opts->ass_style_override[sd->order] ||
                       opts->ass_use_video_data >= 1))
    {
        // Let's factor in video PAR for vsfilter compatibility:
        double par = opts->ass_video_aspect > 0 ?
                opts->ass_video_aspect :
                ctx->video_params.p_w / (double)ctx->video_params.p_h;
        if (isnormal(par))
            scale *= par;
    }
    if (!ctx->ass_configured || !osd_res_equals(old_osd, ctx->osd)) {
        configure_ass(sd, &dim, converted, track);
        ctx->ass_configured = true;
    }
    ass_set_pixel_aspect(renderer, scale);
    if (!converted && (!shared_opts->ass_style_override[sd->order] ||
                       opts->ass_use_video_data >= 2))
    {
        ass_set_storage_size(renderer, ctx->video_params.w, ctx->video_params.h);
    } else {
        ass_set_storage_size(renderer, 0, 0);
    }
    long long ts = find_timestamp(sd, pts);

    if (no_ass)
        fill_plaintext(sd, pts);

#if HAVE_ASS_COMPOSITOR
    if (use_compositor(sd, track, converted))
        return get_compositor_bitmaps(sd, track, ts, format, !converted);
#endif

    int changed;
    ASS_Image *imgs = ass_render_frame(renderer, track, ts, &changed);
#if HAVE_ASS_COMPOSITOR
    if (ctx->compositor) { // isn't used anymore
        destroy_compositor(ctx);
        changed = 2;
    }
#endif
    // On HDR video, this would mean that text is HDR as well
    bool video_color_space = !converted &&
        !pl_color_transfer_is_hdr(ctx->video_params.color.transfer);
    mp_sub_packer_pack_ass(ctx->packer, &imgs, 1, changed, video_color_space,
                           format, res);

done:
    // mangle_colors() modifies the color field, so copy the thing _before_.
    res = sub_bitmaps_copy(&ctx->copy_cache, res);

    if (!converted && res)
        mangle_colors(sd, res);

    return res;
}

#define MAX_BUF_SIZE 1024 * 1024
#define MIN_EXPAND_SIZE 4096

static void append(bstr *b, char c)
{
    bstr_xappend(NULL, b, (bstr){&c, 1});
}

static void ass_to_plaintext(bstr *b, const char *in)
{
    const char *open_tag_pos = NULL;
    bool in_drawing = false;
    while (*in) {
        if (open_tag_pos) {
            if (in[0] == '}') {
                in += 1;
                open_tag_pos = NULL;
            } else if (in[0] == '\\' && in[1] == 'p' && in[2] != 'o') {
                in += 2;
                // Skip text between \pN and \p0 tags. A \p without a number
                // is the same as \p0, and leading 0s are also allowed.
                in_drawing = false;
                while (in[0] >= '0' && in[0] <= '9') {
                    if (in[0] != '0')
                        in_drawing = true;
                    in += 1;
                }
            } else {
                in += 1;
            }
        } else {
            if (in[0] == '\\' && (in[1] == 'N' || in[1] == 'n')) {
                in += 2;
                append(b, '\n');
            } else if (in[0] == '\\' && in[1] == 'h') {
                in += 2;
                append(b, ' ');
            } else if (in[0] == '{') {
                open_tag_pos = in;
                in += 1;
            } else {
                if (!in_drawing)
                    append(b, in[0]);
                in += 1;
            }
        }
    }
    // A '{' without a closing '}' is always visible.
    if (open_tag_pos) {
        bstr_xappend(NULL, b, bstr0(open_tag_pos));
    }
}

// Empty string counts as whitespace.
static bool is_whitespace_only(bstr b)
{
    for (int n = 0; n < b.len; n++) {
        if (b.start[n] != ' ' && b.start[n] != '\t')
            return false;
    }
    return true;
}

static bstr get_text_buf(struct sd *sd, double pts, enum sd_text_type type)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->ass_track;

    if (pts == MP_NOPTS_VALUE)
        return (bstr){0};
    long long ipts = find_timestamp(sd, pts);

    bstr *b = &ctx->last_text;

    if (!b->start)
        b->start = talloc_size(ctx, 4096);

    b->len = 0;

    for (int i = 0; i < track->n_events; ++i) {
        ASS_Event *event = track->events + i;
        if (ipts >= event->Start && ipts < event->Start + event->Duration) {
            if (event->Text && !is_event_hidden(track, i)) {
                int start = b->len;
                if (type == SD_TEXT_TYPE_PLAIN) {
                    ass_to_plaintext(b, event->Text);
                } else if (type == SD_TEXT_TYPE_ASS_FULL) {
                    long long s = event->Start;
                    long long e = s + event->Duration;

                    ASS_Style *style = (event->Style < 0 || event->Style >= track->n_styles) ? NULL : &track->styles[event->Style];

                    int sh = (s / 60 / 60 / 1000);
                    int sm = (s / 60 / 1000) % 60;
                    int ss = (s / 1000) % 60;
                    int sc = (s / 10) % 100;
                    int eh = (e / 60 / 60 / 1000);
                    int em = (e / 60 / 1000) % 60;
                    int es = (e / 1000) % 60;
                    int ec = (e / 10) % 100;

                    bstr_xappend_asprintf(NULL, b, "Dialogue: %d,%d:%02d:%02d.%02d,%d:%02d:%02d.%02d,%s,%s,%04d,%04d,%04d,%s,%s",
                        event->Layer,
                        sh, sm, ss, sc,
                        eh, em, es, ec,
                        (style && style->Name) ? style->Name : "", event->Name,
                        event->MarginL, event->MarginR, event->MarginV,
                        event->Effect, event->Text);
                } else {
                    bstr_xappend(NULL, b, bstr0(event->Text));
                }
                if (is_whitespace_only(bstr_cut(*b, start))) {
                    b->len = start;
                } else {
                    append(b, '\n');
                }
            }
        }
    }

    bstr_eatend(b, (bstr)bstr0_lit("\n"));

    return *b;
}

static char *get_text(struct sd *sd, double pts, enum sd_text_type type)
{
    return bstrto0(NULL, get_text_buf(sd, pts, type));
}

static struct sd_times get_times(struct sd *sd, double pts)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->ass_track;
    struct sd_times res = { .start = MP_NOPTS_VALUE, .end = MP_NOPTS_VALUE };

    if (pts == MP_NOPTS_VALUE)
        return res;

    long long ipts = find_timestamp(sd, pts);

    for (int i = 0; i < track->n_events; ++i) {
        ASS_Event *event = track->events + i;
        if (ipts >= event->Start && ipts < event->Start + event->Duration &&
            !is_event_hidden(track, i))
        {
            double start = event->Start / 1000.0;
            double end = event->Duration == UNKNOWN_DURATION ?
                MP_NOPTS_VALUE : (event->Start + event->Duration) / 1000.0;

            if (res.start == MP_NOPTS_VALUE || res.start > start)
                res.start = start;

            if (res.end == MP_NOPTS_VALUE || res.end < end)
                res.end = end;
        }
    }

    return res;
}

static void fill_plaintext(struct sd *sd, double pts)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->shadow_track;

    ass_flush_events(track);

    bstr text = get_text_buf(sd, pts, SD_TEXT_TYPE_PLAIN);
    if (!text.len)
        return;

    bstr dst = {0};

    while (text.len) {
        if (*text.start == '{') {
            bstr_xappend(NULL, &dst, bstr0("\\{"));
            text = bstr_cut(text, 1);
        } else if (*text.start == '\\') {
            bstr_xappend(NULL, &dst, bstr0("\\"));
            // Break ASS escapes with U+2060 WORD JOINER
            mp_append_utf8_bstr(NULL, &dst, 0x2060);
            text = bstr_cut(text, 1);
        }

        int i = bstrcspn(text, "{\\");
        bstr_xappend(NULL, &dst, (bstr){text.start, i});
        text = bstr_cut(text, i);
    }

    if (!dst.start)
        return;

    int n = ass_alloc_event(track);
    ASS_Event *event = track->events + n;
    event->Start = 0;
    event->Duration = INT_MAX;
    event->Style = track->default_style;
    event->Text = strdup(dst.start);

    talloc_free(dst.start);
}

static void reset(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (sd->opts->sub_clear_on_seek || ctx->clear_once) {
        ass_flush_events(ctx->ass_track);
        ctx->num_seen_packets = 0;
        sd->preload_ok = false;
        ctx->clear_once = false;
    }
    if (ctx->converter)
        lavc_conv_reset(ctx->converter);
}

static void uninit(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;

    filters_destroy(sd);
    if (ctx->converter)
        lavc_conv_uninit(ctx->converter);
    assobjects_destroy(sd);
    talloc_free(ctx->copy_cache);
}

static struct sub_lines *get_lines(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->ass_track;
    struct sub_lines *res = talloc_zero(NULL, struct sub_lines);

    for (int i = 0; i < track->n_events; i++) {
        ASS_Event *event = &track->events[i];
        if (!event->Text || is_event_hidden(track, i))
            continue;

        char *plain = NULL;
        bstr result = sd_ass_to_plaintext(&plain, event->Text);

        // ASS subtitle lines can have many empty lines after stripping tags,
        // but empty lines are useful in LRC.
        if (is_whitespace_only(result)) {
            talloc_free(plain);
            if (!strcmp(sd->codec->codec, "ass"))
                continue;
            plain = talloc_strdup(res, "");
        } else {
            talloc_steal(res, plain);
        }

        struct sub_line line = {
            .text  = plain,
            .start = event->Start / 1000.0,
            .end   = event->Duration == UNKNOWN_DURATION * 1000
                         ? MP_NOPTS_VALUE
                         : (event->Start + event->Duration) / 1000.0,
        };
        MP_TARRAY_APPEND(res, res->entries, res->num_entries, line);
    }

    return res;
}

static int control(struct sd *sd, enum sd_ctrl cmd, void *arg)
{
    struct sd_ass_priv *ctx = sd->priv;
    switch (cmd) {
    case SD_CTRL_SUB_STEP: {
        double *a = arg;
        long long ts = floor(a[0] * 1000.0 + 1e-6);
        long long res = ass_step_sub(ctx->ass_track, ts, a[1]);
        if (!res)
            return false;
        // Try to account for overlapping durations
        a[0] += res / 1000.0 + SUB_SEEK_OFFSET;
        return true;
    }
    case SD_CTRL_SET_ANIMATED_CHECK:
        ctx->check_animated = *(bool *)arg;
        return CONTROL_OK;
#if HAVE_ASS_COMPOSITOR
    case SD_CTRL_HAS_VIDEO_TYPESETTING:
        if (!ctx->is_converted && use_compositor(sd, ctx->ass_track, false) &&
            has_video_typesetting(ctx, ctx->ass_track))
            *(bool *)arg = true;
        return CONTROL_OK;
    case SD_CTRL_SET_DRAW_FLAGS:
        // This also changes region_deep, so colors are configured again
        ctx->blend_signs = *(int *)arg & OSD_DRAW_BLEND_SIGNS;
        ctx->scale_signs = *(int *)arg & OSD_DRAW_SCALE_SIGNS;
        if (ctx->video_colors != !!(*(int *)arg & OSD_DRAW_VIDEO_COLORS)) {
            ctx->video_colors = !ctx->video_colors;
            ctx->colors_configured = false;
        }
        return CONTROL_OK;
#endif
#if HAVE_ASS_GROUPS
    case SD_CTRL_GET_ASS_GROUPS: {
        char **names = NULL;
        int num = 0;
        const char *name;
        while ((name = ass_track_get_group(ctx->ass_track, num)))
            MP_TARRAY_APPEND(NULL, names, num, talloc_strdup(NULL, name));
        MP_TARRAY_APPEND(NULL, names, num, NULL);
        *(char ***)arg = names;
        return CONTROL_OK;
    }
#endif
    case SD_CTRL_RESET_SOFT:
        ctx->clear_once = true;
        reset(sd);
        return CONTROL_OK;
    case SD_CTRL_SET_VIDEO_PARAMS: {
        struct mp_image_params *params = arg;
#if HAVE_ASS_COMPOSITOR
        // This is called for each frame, but configuring colors is expensive.
        const struct mp_image_params *old = &ctx->video_params;
        if (!pl_color_repr_equal(&old->repr, &params->repr) ||
            old->color.primaries != params->color.primaries ||
            old->color.transfer != params->color.transfer)
            ctx->colors_configured = false;
#endif
        ctx->video_params = *params;
        return CONTROL_OK;
    }
    case SD_CTRL_UPDATE_OPTS: {
        uint64_t flags = *(uint64_t *)arg;
        if (flags & UPDATE_SUB_FILT) {
            filters_destroy(sd);
            filters_init(sd);
            ctx->clear_once = true; // allow reloading on seeks
            reset(sd);
#if HAVE_ASS_COMPOSITOR
            ctx->has_emoji = false; // all lines are added again
#endif
        }
        if (flags & UPDATE_SUB_HARD) {
            // ass_track will be recreated, so clear duplicate cache
            ctx->clear_once = true;
            reset(sd);
            assobjects_destroy(sd);
            assobjects_init(sd);
        }
#if HAVE_ASS_GROUPS
        update_hidden_groups(sd);
#endif
        ctx->ass_configured = false; // ass always needs to be reconfigured
#if HAVE_ASS_COMPOSITOR
        ctx->colors_configured = false;
#endif
        return CONTROL_OK;
    }
    default:
        return CONTROL_UNKNOWN;
    }
}

const struct sd_functions sd_ass = {
    .name = "ass",
    .accept_packets_in_advance = true,
    .init = init,
    .decode = decode,
    .get_bitmaps = get_bitmaps,
    .get_text = get_text,
    .get_times = get_times,
    .get_lines = get_lines,
    .control = control,
    .reset = reset,
    .select = enable_output,
    .uninit = uninit,
};

// Disgusting hack for (xy-)vsfilter color compatibility.
static bool get_mangle_matrices(struct sd *sd, struct mangle_matrices *m)
{
    struct mp_subtitle_opts *opts = sd->opts;
    struct sd_ass_priv *ctx = sd->priv;
    enum pl_color_system csp = 0;
    enum pl_color_levels levels = 0;
    if (opts->ass_vsfilter_color_compat == 0) // "no"
        return false;
    bool force_601 = opts->ass_vsfilter_color_compat == 3;
    ASS_Track *track = ctx->ass_track;
    static const int ass_csp[] = {
        [YCBCR_BT601_TV]        = PL_COLOR_SYSTEM_BT_601,
        [YCBCR_BT601_PC]        = PL_COLOR_SYSTEM_BT_601,
        [YCBCR_BT709_TV]        = PL_COLOR_SYSTEM_BT_709,
        [YCBCR_BT709_PC]        = PL_COLOR_SYSTEM_BT_709,
        [YCBCR_SMPTE240M_TV]    = PL_COLOR_SYSTEM_SMPTE_240M,
        [YCBCR_SMPTE240M_PC]    = PL_COLOR_SYSTEM_SMPTE_240M,
    };
    static const int ass_levels[] = {
        [YCBCR_BT601_TV]        = PL_COLOR_LEVELS_LIMITED,
        [YCBCR_BT601_PC]        = PL_COLOR_LEVELS_FULL,
        [YCBCR_BT709_TV]        = PL_COLOR_LEVELS_LIMITED,
        [YCBCR_BT709_PC]        = PL_COLOR_LEVELS_FULL,
        [YCBCR_SMPTE240M_TV]    = PL_COLOR_LEVELS_LIMITED,
        [YCBCR_SMPTE240M_PC]    = PL_COLOR_LEVELS_FULL,
    };
    int trackcsp = track->YCbCrMatrix;
    if (force_601)
        trackcsp = YCBCR_BT601_TV;
    // NONE is a bit random, but the intention is: don't modify colors.
    if (trackcsp == YCBCR_NONE)
        return false;
    if (trackcsp < MP_ARRAY_SIZE(ass_csp))
        csp = ass_csp[trackcsp];
    if (trackcsp <  MP_ARRAY_SIZE(ass_levels))
        levels = ass_levels[trackcsp];
    if (trackcsp == YCBCR_DEFAULT) {
        csp = PL_COLOR_SYSTEM_BT_601;
        levels = PL_COLOR_LEVELS_LIMITED;
    }
    // Unknown colorspace (either YCBCR_UNKNOWN, or a valid value unknown to us)
    if (!csp || !levels)
        return false;

    struct mp_image_params params = ctx->video_params;

    if (force_601) {
        params.repr = (struct pl_color_repr){
            .sys = PL_COLOR_SYSTEM_BT_709,
            .levels = PL_COLOR_LEVELS_LIMITED,
        };
    }

    if ((csp == params.repr.sys && levels == params.repr.levels) ||
            params.repr.sys == PL_COLOR_SYSTEM_RGB) // Even VSFilter doesn't mangle on RGB video
        return false;

    bool basic_conv = params.repr.sys == PL_COLOR_SYSTEM_BT_709 &&
                      params.repr.levels == PL_COLOR_LEVELS_LIMITED &&
                      csp == PL_COLOR_SYSTEM_BT_601 &&
                      levels == PL_COLOR_LEVELS_LIMITED;

    // With "basic", only do as much as needed for basic compatibility.
    if (opts->ass_vsfilter_color_compat == 1 && !basic_conv)
        return false;

    if (params.repr.sys != ctx->last_params.repr.sys ||
        params.repr.levels != ctx->last_params.repr.levels)
    {
        int msgl = basic_conv ? MSGL_V : MSGL_WARN;
        ctx->last_params = params;
        MP_MSG(sd, msgl, "mangling colors like vsfilter: "
               "RGB -> %s %s -> %s %s -> RGB\n",
               m_opt_choice_str(pl_csp_names, csp),
               m_opt_choice_str(pl_csp_levels_names, levels),
               m_opt_choice_str(pl_csp_names, params.repr.sys),
               m_opt_choice_str(pl_csp_names, params.repr.levels));
    }

    // Conversion that VSFilter would use
    struct mp_csp_params vs_params = MP_CSP_PARAMS_DEFAULTS;
    vs_params.repr.sys = csp;
    vs_params.repr.levels = levels;
    mp_get_csp_matrix(&vs_params, &m->rgb2yuv);
    pl_transform3x3_invert(&m->rgb2yuv);

    // Proper conversion to RGB
    struct mp_csp_params rgb_params = MP_CSP_PARAMS_DEFAULTS;
    rgb_params.repr = params.repr;
    rgb_params.color = params.color;
    mp_get_csp_matrix(&rgb_params, &m->yuv2rgb);
    return true;
}

static void mangle_color(struct mangle_matrices *m, int bits, int rgb[3])
{
    int yuv[3];
    mp_map_fixp_color(&m->rgb2yuv, bits, rgb, bits, yuv);
    mp_map_fixp_color(&m->yuv2rgb, bits, yuv, bits, rgb);
}

static void mangle_colors(struct sd *sd, struct sub_bitmaps *parts)
{
    struct mangle_matrices m;
    if (!get_mangle_matrices(sd, &m))
        return;

    for (int n = 0; n < parts->num_parts; n++) {
        struct sub_bitmap *sb = &parts->parts[n];
        uint32_t color = sb->libass.color;
        int r = (color >> 24u) & 0xff;
        int g = (color >> 16u) & 0xff;
        int b = (color >>  8u) & 0xff;
        int a = 0xff - (color & 0xff);
        int rgb[3] = {r, g, b};
        mangle_color(&m, 8, rgb);
        sb->libass.color = MP_ASS_RGBA(rgb[0], rgb[1], rgb[2], a);
    }
}

int sd_ass_fmt_offset(const char *evt_fmt)
{
    // "Text" is always last (as it's arbitrary content in buf), e.g. format:
    // "Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text"
    int n = 0;
    while (evt_fmt && (evt_fmt = strchr(evt_fmt, ',')))
         evt_fmt++, n++;
    return n-1;  // buffer is without the format's Start/End, with ReadOrder
}

bstr sd_ass_pkt_text(struct sd_filter *ft, struct demux_packet *pkt, int offset)
{
    // e.g. pkt->buffer ("4" is ReadOrder): "4,0,Default,,0,0,0,,fifth line"
    bstr txt = {(char *)pkt->buffer, pkt->len}, t0 = txt;
    while (offset-- > 0) {
        int n = bstrchr(txt, ',');
        if (n < 0) {  // shouldn't happen
            MP_WARN(ft, "Malformed event '%.*s'\n", BSTR_P(t0));
            return (bstr){NULL, 0};
        }
        txt = bstr_cut(txt, n+1);
    }
    return txt;
}

bstr sd_ass_to_plaintext(char **out, const char *in)
{
    bstr b = {*out};
    ass_to_plaintext(&b, in);
    *out = b.start;
    return b;
}
