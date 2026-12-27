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

#include <math.h>
#include <string.h>

#include "split_regions.h"

static uint64_t new_id(uint64_t *last_id)
{
    return ++*last_id | (UINT64_C(1) << 63);
}

static struct mp_rect part_rect(const struct sub_bitmap *b)
{
    return (struct mp_rect){b->x, b->y, b->x + b->w, b->y + b->h};
}

// Four components of either 16 or 8 bits, see region_deep
static void *get_pixel(const struct sub_bitmap *b, int x, int y)
{
    return (uint8_t *)b->bitmap + (ptrdiff_t)(y - b->y) * b->stride +
           (ptrdiff_t)(x - b->x) * (b->region_deep ? 8 : 4);
}

static float get_alpha(const struct sub_bitmap *b, int x, int y)
{
    const void *pixel = get_pixel(b, x, y);
    return b->region_deep ? ((const uint16_t *)pixel)[3] / 65535.0f
                          : ((const uint8_t *)pixel)[3] / 255.0f;
}

static void add_outside(struct split_regions *s, const struct sub_bitmap *b,
                        struct mp_rect rc, uint64_t *last_id)
{
    if (rc.x1 <= rc.x0 || rc.y1 <= rc.y0)
        return;
    struct sub_bitmap part = *b;
    part.bitmap = get_pixel(b, rc.x0, rc.y0);
    part.x = rc.x0;
    part.y = rc.y0;
    part.w = part.dw = mp_rect_w(rc);
    part.h = part.dh = mp_rect_h(rc);
    part.id = new_id(last_id);
    MP_TARRAY_APPEND(s, s->after, s->num_after, part);
}

static void alloc_pixels(void *ta_parent, struct sub_bitmap *b, uint64_t *last_id)
{
    b->region_deep = true;
    b->stride = 8 * b->w;
    b->bitmap = talloc_zero_size(ta_parent, (size_t)b->stride * b->h);
    b->id = new_id(last_id);
}

// Always with 16 bits, as colors are going to be scaled
static struct sub_bitmap copy_part(void *ta_parent, const struct sub_bitmap *b,
                                   uint64_t *last_id)
{
    struct sub_bitmap copy = *b;
    alloc_pixels(ta_parent, &copy, last_id);
    for (int y = b->y; y < b->y + b->h; y++) {
        uint16_t *dst = get_pixel(&copy, b->x, y);
        const uint8_t *src = get_pixel(b, b->x, y);
        if (b->region_deep) {
            memcpy(dst, src, copy.stride);
            continue;
        }
        for (int x = 0; x < b->w; x++, dst += 4, src += 4) {
            dst[0] = 257 * src[2];
            dst[1] = 257 * src[1];
            dst[2] = 257 * src[0];
            dst[3] = 257 * src[3];
        }
    }
    return copy;
}

static void scale_pixel(uint16_t *dst, const uint16_t *src, float k)
{
    for (int n = 0; n < 4; n++)
        dst[n] = src[n] * k + 0.5f;
}

// With S and D being premultiplied and drawn above the video V, the result is
//      S + (1 - Sa) * (D + (1 - Da) * V)
//   =  Da * S + (1 - Sa) * D + (1 - Da) * (S + (1 - Sa) * V)
// The last term is what is drawn before converting colors. The first one is S
// with its alpha multiplied by Da. For the second one to be right below that, D
// has to be multiplied by (1 - Sa) / (1 - Da * Sa).
static void cover_parts(struct split_regions *s, const struct sub_bitmap *sign,
                        struct mp_rect rc, bool *owned, uint64_t *last_id)
{
    int num = s->num_after;
    int *idx = talloc_array(NULL, int, num);
    int num_idx = 0;
    struct mp_rect bounds = {0};
    for (int n = 0; n < num; n++) {
        struct mp_rect cur = part_rect(&s->after[n]);
        if (s->after[n].region_scaled || !mp_rect_intersection(&cur, &rc))
            continue;
        if (num_idx) {
            mp_rect_union(&bounds, &cur);
        } else {
            bounds = cur;
        }
        idx[num_idx++] = n;
    }

    struct sub_bitmap patch = {0};
    float *weights = talloc_array(idx, float, num_idx);
    for (int y = bounds.y0; y < bounds.y1; y++) {
        for (int x = bounds.x0; x < bounds.x1; x++) {
            const uint16_t *src = get_pixel(sign, x, y);
            if (!src[3])
                continue;

            // From top to bottom: how much is visible of each part
            float below = 1;
            for (int i = num_idx - 1; i >= 0; i--) {
                const struct sub_bitmap *b = &s->after[idx[i]];
                weights[i] = 0;
                if (x < b->x || y < b->y || x >= b->x + b->w || y >= b->y + b->h)
                    continue;
                float alpha = get_alpha(b, x, y);
                weights[i] = alpha * below;
                below *= 1 - alpha;
            }
            if (below == 1)
                continue;

            if (!patch.bitmap) {
                patch = *sign;
                patch.x = bounds.x0;
                patch.y = bounds.y0;
                patch.w = patch.dw = mp_rect_w(bounds);
                patch.h = patch.dh = mp_rect_h(bounds);
                alloc_pixels(s, &patch, last_id);
            }
            scale_pixel(get_pixel(&patch, x, y), src, 1 - below);

            float alpha = src[3] / 65535.0f;
            float rest = 1 - (1 - below) * alpha;
            float factor = rest > 1e-6f ? (1 - alpha) / rest : 0;
            below = 1;
            for (int i = num_idx - 1; i >= 0; i--) {
                if (!weights[i])
                    continue;
                struct sub_bitmap *b = &s->after[idx[i]];
                if (!owned[idx[i]]) {
                    *b = copy_part(s, b, last_id);
                    owned[idx[i]] = true;
                }
                uint16_t *pixel = get_pixel(b, x, y);
                float old = pixel[3] / 65535.0f;
                float new = below > 1e-6f ? MPMIN(weights[i] * factor / below, old) : 0;
                scale_pixel(pixel, pixel, new / old);
                below *= 1 - new;
            }
        }
    }
    talloc_free(idx);

    if (patch.bitmap) {
        owned[s->num_after] = true;
        MP_TARRAY_APPEND(s, s->after, s->num_after, patch);
    }
}

// Scale the part of b within rc, which is in pixels of the screen. Has to be the
// same as what the VO does with a texture: bilinear, with the centers of pixels
// being at 0.5, repeating those at the edges, and nothing outside.
static struct sub_bitmap scale_part(void *ta_parent, const struct sub_bitmaps *in,
                                    const struct sub_bitmap *b, struct mp_rect rc)
{
    pl_rect2df dst = sub_region_rect(in, b);
    struct sub_bitmap res = *b;
    res.region_scaled = false;
    res.x = rc.x0;
    res.y = rc.y0;
    res.w = res.dw = mp_rect_w(rc);
    res.h = res.dh = mp_rect_h(rc);
    res.stride = 8 * res.w;
    res.bitmap = talloc_zero_size(ta_parent, (size_t)res.stride * res.h);
    for (int y = rc.y0; y < rc.y1; y++) {
        if (y + 0.5f < dst.y0 || y + 0.5f >= dst.y1)
            continue;
        float v = (y + 0.5f - dst.y0) / in->region_res.scale_y - 0.5f;
        int y0 = floorf(v);
        float fy = v - y0;
        int ya = b->y + MPCLAMP(y0, 0, b->h - 1), yb = b->y + MPCLAMP(y0 + 1, 0, b->h - 1);
        for (int x = rc.x0; x < rc.x1; x++) {
            if (x + 0.5f < dst.x0 || x + 0.5f >= dst.x1)
                continue;
            float u = (x + 0.5f - dst.x0) / in->region_res.scale_x - 0.5f;
            int x0 = floorf(u);
            float fx = u - x0;
            int xa = b->x + MPCLAMP(x0, 0, b->w - 1), xb = b->x + MPCLAMP(x0 + 1, 0, b->w - 1);
            const uint16_t *p[4] = {
                get_pixel(b, xa, ya), get_pixel(b, xb, ya),
                get_pixel(b, xa, yb), get_pixel(b, xb, yb),
            };
            uint16_t *out = get_pixel(&res, x, y);
            for (int n = 0; n < 4; n++) {
                float top = p[0][n] + (p[1][n] - p[0][n]) * fx;
                float bottom = p[2][n] + (p[3][n] - p[2][n]) * fx;
                out[n] = top + (bottom - top) * fy + 0.5f;
            }
        }
    }
    return res;
}

// Get the area of everything drawn afterwards within rc. Can be empty.
static struct mp_rect covered_area(const struct split_regions *s, struct mp_rect rc)
{
    struct mp_rect bounds = {0};
    for (int n = 0; n < s->num_after; n++) {
        // Can only be a sign outside of the video
        if (s->after[n].region_scaled)
            continue;
        struct mp_rect cur = part_rect(&s->after[n]);
        if (!mp_rect_intersection(&cur, &rc))
            continue;
        if (mp_rect_w(bounds)) {
            mp_rect_union(&bounds, &cur);
        } else {
            bounds = cur;
        }
    }
    return bounds;
}

struct mp_rect sub_region_bounds(const struct sub_bitmaps *s, const struct sub_bitmap *b)
{
    pl_rect2df rc = sub_region_rect(s, b);
    return (struct mp_rect){floorf(rc.x0), floorf(rc.y0), ceilf(rc.x1), ceilf(rc.y1)};
}

// The video in the pixels of parts with region_scaled. Its edges are between two of
// them, except if they are at the edges of the screen, where nothing is visible
// outside.
static struct mp_rect scaled_video(const struct sub_region_res *r, struct mp_rect video)
{
    const float eps = 1e-2;
    return (struct mp_rect){
        floorf((video.x0 - r->x) / r->scale_x + eps),
        floorf((video.y0 - r->y) / r->scale_y + eps),
        ceilf((video.x1 - r->x) / r->scale_x - eps),
        ceilf((video.y1 - r->y) / r->scale_y - eps),
    };
}

struct split_regions *split_regions(void *ta_parent, const struct sub_bitmaps *in,
                                    struct mp_rect video, uint64_t *last_id)
{
    struct split_regions *s = talloc_zero(ta_parent, struct split_regions);
    // Whether the pixels of a part drawn afterwards can be changed
    bool *owned = talloc_zero_array(NULL, bool, 5 * in->num_parts);
    for (int n = 0; n < in->num_parts; n++) {
        const struct sub_bitmap *b = &in->parts[n];
        if (in->region_colors[b->region_color].mode != SUB_COLOR_VIDEO) {
            MP_TARRAY_APPEND(s, s->after, s->num_after, *b);
            continue;
        }

        mp_assert(b->region_deep);
        struct mp_rect all = part_rect(b);
        // Within the video: in pixels of the screen, and of the part
        struct mp_rect screen = b->region_scaled ? sub_region_bounds(in, b) : all;
        struct mp_rect rc = b->region_scaled ? scaled_video(&in->region_res, video) : video;
        // Because of rounding, a part next to the video can seem to touch it on the
        // screen, but has to be drawn afterwards.
        if (!mp_rect_intersection(&screen, &video) || !mp_rect_intersection(&rc, &all)) {
            MP_TARRAY_APPEND(s, s->after, s->num_after, *b);
            continue;
        }
        MP_TARRAY_APPEND(s, s->before, s->num_before, *b);
        if (b->region_scaled) {
            struct mp_rect area = covered_area(s, screen);
            if (mp_rect_w(area)) {
                struct sub_bitmap scaled = scale_part(NULL, in, b, area);
                cover_parts(s, &scaled, area, owned, last_id);
                talloc_free(scaled.bitmap);
            }
        } else {
            cover_parts(s, b, rc, owned, last_id);
        }
        add_outside(s, b, (struct mp_rect){all.x0, all.y0, all.x1, rc.y0}, last_id);
        add_outside(s, b, (struct mp_rect){all.x0, rc.y1, all.x1, all.y1}, last_id);
        add_outside(s, b, (struct mp_rect){all.x0, rc.y0, rc.x0, rc.y1}, last_id);
        add_outside(s, b, (struct mp_rect){rc.x1, rc.y0, all.x1, rc.y1}, last_id);
    }
    talloc_free(owned);
    return s;
}
