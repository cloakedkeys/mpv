#include <math.h>
#include <string.h>

#include "sub/split_regions.h"
#include "test_utils.h"

enum { W = 48, H = 40, MAX_PARTS = 9 };

static unsigned int seed = 1;

static int rnd(int max)
{
    seed = seed * 1103515245 + 12345;
    return (seed >> 16 & 0x7FFF) % max;
}

// Some transformation of colors which isn't linear, like tone mapping
static double tone_map(double v)
{
    return v / (1 + v) + 0.1 * v * v;
}

static void draw(double dst[3], const uint16_t *src, bool mapped)
{
    if (!src)
        return;
    double alpha = src[3] / 65535.0;
    for (int n = 0; n < 3 && alpha; n++) {
        double color = src[n] / 65535.0 / alpha;
        dst[n] = dst[n] * (1 - alpha) + alpha * (mapped ? tone_map(color) : color);
    }
}

// The result is only valid until the next call.
static const uint16_t *lookup(const struct sub_bitmap *b, int x, int y)
{
    if (x < b->x || y < b->y || x >= b->x + b->w || y >= b->y + b->h)
        return NULL;
    const uint8_t *row = (uint8_t *)b->bitmap + (y - b->y) * b->stride;
    if (b->region_deep)
        return (const uint16_t *)row + 4 * (x - b->x);
    static uint16_t pixel[4];
    static const int order[4] = {2, 1, 0, 3}; // BGRA
    for (int n = 0; n < 4; n++)
        pixel[n] = row[4 * (x - b->x) + order[n]] * 257;
    return pixel;
}

// Dialogue can have 8 bits, with its own rounding.
static void convert_to_8bit(void *ta_parent, struct sub_bitmap *b)
{
    int stride = 4 * (b->w + rnd(3));
    uint8_t *pixels = talloc_zero_size(ta_parent, stride * b->h);
    for (int y = 0; y < b->h; y++) {
        for (int x = 0; x < b->w; x++) {
            const uint16_t *src = lookup(b, b->x + x, b->y + y);
            uint8_t *dst = pixels + y * stride + 4 * x;
            dst[0] = (src[2] + 128) / 257;
            dst[1] = (src[1] + 128) / 257;
            dst[2] = (src[0] + 128) / 257;
            dst[3] = (src[3] + 128) / 257;
        }
    }
    b->bitmap = pixels;
    b->stride = stride;
    b->region_deep = false;
}

// Without tone mapping, the result has to be the same as when drawing in order.
static double test_random(int *num_kept, int *num_converted)
{
    static const int alphas[] = {0, 65535, 65535, 32768, 50000, 700, 65000};
    void *ctx = talloc_new(NULL);
    struct sub_bitmaps in = {
        .num_parts = 1 + rnd(MAX_PARTS),
        .region_colors[1].mode = SUB_COLOR_VIDEO,
    };
    in.parts = talloc_zero_array(ctx, struct sub_bitmap, in.num_parts);
    for (int n = 0; n < in.num_parts; n++) {
        struct sub_bitmap *b = &in.parts[n];
        b->x = rnd(W - 4);
        b->y = rnd(H - 4);
        b->w = b->dw = 1 + rnd(W - b->x);
        b->h = b->dh = 1 + rnd(H - b->y);
        b->id = n + 1;
        b->region_color = rnd(2);
        b->region_deep = true;
        b->stride = 8 * (b->w + rnd(3));
        uint16_t *pixels = talloc_zero_size(ctx, b->stride * b->h);
        b->bitmap = pixels;
        for (int i = 0; i < b->stride * b->h / 8; i++) {
            int alpha = alphas[rnd(MP_ARRAY_SIZE(alphas))];
            for (int k = 0; k < 3; k++)
                pixels[4 * i + k] = alpha * (rnd(1001) / 1000.0);
            pixels[4 * i + 3] = alpha;
        }
        if (!b->region_color && rnd(3))
            convert_to_8bit(ctx, b);
    }

    struct mp_rect video = {5, 6, W - 7, H - 4};
    uint64_t last_id = 0;
    struct split_regions *s = split_regions(ctx, &in, video, &last_id);
    for (int i = 0; i < s->num_after; i++) {
        struct sub_bitmap *a = &s->after[i];
        for (int n = 0; n < in.num_parts; n++) {
            if (in.parts[n].id != a->id)
                continue;
            assert_true(in.parts[n].bitmap == a->bitmap && in.parts[n].w == a->w &&
                        in.parts[n].region_deep == a->region_deep);
            *num_kept += !a->region_deep;
        }
        // Signs, and everything that was changed
        bool changed = a->id >> 63;
        assert_true(a->region_deep || (!changed && !a->region_color));
        *num_converted += changed && !a->region_color;
        for (int y = a->y; y < a->y + a->h; y++) {
            for (int x = a->x; x < a->x + a->w; x++) {
                const uint16_t *px = lookup(a, x, y);
                assert_true(px[0] <= px[3] && px[1] <= px[3] && px[2] <= px[3]);
            }
        }
    }

    double error = 0;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            double expected[3] = {0.7, 0.2, 0.4}, res[3] = {0.7, 0.2, 0.4};
            for (int n = 0; n < in.num_parts; n++)
                draw(expected, lookup(&in.parts[n], x, y), false);
            for (int n = 0; n < s->num_before && mp_rect_contains(&video, x, y); n++)
                draw(res, lookup(&s->before[n], x, y), false);
            for (int n = 0; n < s->num_after; n++)
                draw(res, lookup(&s->after[n], x, y), false);
            for (int k = 0; k < 3; k++)
                error = MPMAX(error, fabs(res[k] - expected[k]));
        }
    }
    talloc_free(ctx);
    return error;
}

// What a graphics card does if a texture is drawn scaled, with a bilinear filter.
// This is deliberately not written like in split_regions.c.
static bool sample(double out[4], const struct sub_bitmaps *s, const struct sub_bitmap *b,
                   int x, int y)
{
    const struct sub_region_res *r = &s->region_res;
    double u = (x + 0.5 - r->x) / r->scale_x - b->x, v = (y + 0.5 - r->y) / r->scale_y - b->y;
    if (u < 0 || v < 0 || u >= b->w || v >= b->h)
        return false;
    for (int k = 0; k < 4; k++)
        out[k] = 0;
    for (int j = (int)v - 1; j <= (int)v + 1; j++) {
        for (int i = (int)u - 1; i <= (int)u + 1; i++) {
            double weight = MPMAX(1 - fabs(u - (i + 0.5)), 0) * MPMAX(1 - fabs(v - (j + 0.5)), 0);
            const uint16_t *px = lookup(b, b->x + MPCLAMP(i, 0, b->w - 1),
                                        b->y + MPCLAMP(j, 0, b->h - 1));
            for (int k = 0; k < 4; k++)
                out[k] += weight * px[k] / 65535.0;
        }
    }
    return true;
}

static void draw_part(double dst[3], const struct sub_bitmaps *s, const struct sub_bitmap *b,
                      int x, int y)
{
    double px[4];
    if (b->region_scaled) {
        if (sample(px, s, b, x, y)) {
            for (int k = 0; k < 3; k++)
                dst[k] = dst[k] * (1 - px[3]) + px[k];
        }
    } else {
        draw(dst, lookup(b, x, y), false);
    }
}

// Signs in the resolution of the video, dialogue in that of the screen. The result
// has to be the same as when drawing in order, using a bilinear filter for signs.
static double test_scaled(int *covered)
{
    static const int alphas[] = {0, 65535, 65535, 32768, 50000, 700, 65000};
    // Letterbox, no bars, and larger than the screen
    static const struct { struct mp_rect video; int w, h; } modes[] = {
        {{0, 6, W, H - 4}, 21, 13}, {{5, 0, W - 7, H}, 97, 71}, {{0, 0, W, H}, 31, 40},
        {{-9, -3, W + 5, H + 8}, 25, 90}, {{4, 4, W - 4, H - 4}, 40, 32},
    };
    int mode = rnd(MP_ARRAY_SIZE(modes)), vw = modes[mode].w, vh = modes[mode].h;
    struct mp_rect full = modes[mode].video, video = full;
    mp_rect_intersection(&video, &(struct mp_rect){0, 0, W, H});
    void *ctx = talloc_new(NULL);
    struct sub_bitmaps in = {
        .num_parts = 2 + rnd(MAX_PARTS - 1),
        .region_colors[1].mode = SUB_COLOR_VIDEO,
        .region_res = {full.x0, full.y0, mp_rect_w(full) / (float)vw, mp_rect_h(full) / (float)vh},
    };
    in.parts = talloc_zero_array(ctx, struct sub_bitmap, in.num_parts);
    for (int n = 0; n < in.num_parts; n++) {
        struct sub_bitmap *b = &in.parts[n];
        bool sign = rnd(2);
        int w = sign ? vw : W, h = sign ? vh : H;
        b->w = b->dw = 1 + rnd(w);
        b->h = b->dh = 1 + rnd(h);
        // Signs can also be in black bars
        b->x = sign ? rnd(w + 8) - 4 - b->w / 2 : rnd(w - b->w + 1);
        b->y = sign ? rnd(h + 8) - 4 - b->h / 2 : rnd(h - b->h + 1);
        b->id = n + 1;
        b->region_color = b->region_scaled = sign;
        b->region_deep = true;
        b->stride = 8 * (b->w + rnd(3));
        uint16_t *pixels = talloc_zero_size(ctx, b->stride * b->h);
        b->bitmap = pixels;
        for (int i = 0; i < b->stride * b->h / 8; i++) {
            int alpha = alphas[rnd(MP_ARRAY_SIZE(alphas))];
            for (int k = 0; k < 3; k++)
                pixels[4 * i + k] = alpha * (rnd(1001) / 1000.0);
            pixels[4 * i + 3] = alpha;
        }
        if (!b->region_color && rnd(3))
            convert_to_8bit(ctx, b);
    }

    uint64_t last_id = 0;
    struct split_regions *s = split_regions(ctx, &in, video, &last_id);
    double error = 0;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            // Signs are cut at the edges of the video, so right next to them in black
            // bars, colors aren't interpolated with those within the video.
            float mx = in.region_res.scale_x / 2, my = in.region_res.scale_y / 2;
            if (!mp_rect_contains(&video, x, y) && x + 0.5 > video.x0 - mx &&
                x + 0.5 < video.x1 + mx && y + 0.5 > video.y0 - my && y + 0.5 < video.y1 + my)
                continue;

            double expected[3] = {0.7, 0.2, 0.4}, res[3] = {0.7, 0.2, 0.4};
            for (int n = 0; n < in.num_parts; n++)
                draw_part(expected, &in, &in.parts[n], x, y);
            for (int n = 0; n < s->num_before && mp_rect_contains(&video, x, y); n++) {
                assert_true(s->before[n].region_scaled);
                draw_part(res, &in, &s->before[n], x, y);
            }
            for (int n = 0; n < s->num_after; n++)
                draw_part(res, &in, &s->after[n], x, y);
            for (int k = 0; k < 3; k++)
                error = MPMAX(error, fabs(res[k] - expected[k]));
        }
    }
    for (int n = 0; n < s->num_after; n++)
        *covered += s->after[n].region_color && !s->after[n].region_scaled;
    talloc_free(ctx);
    return error;
}

// Signs right next to the video, in black bars. Because of rounding, they can seem
// to touch it, but must not be drawn with it, where they would be cut off.
static void check_edges(int size, int pos, int dst_size)
{
    static uint16_t pixels[2 * 2 * 4];
    int end = pos + dst_size;
    struct mp_rect video = {pos, pos, end, end};
    float scale = dst_size / (float)size;
    struct sub_bitmap parts[8] = {
        // Outside: right, below, left, above
        {.x = size, .y = size / 2}, {.x = size / 2, .y = size},
        {.x = -2, .y = size / 2}, {.x = size / 2, .y = -2},
        // One pixel within the video
        {.x = size - 1, .y = size / 2}, {.x = size / 2, .y = size - 1},
        {.x = -1, .y = size / 2}, {.x = size / 2, .y = -1},
    };
    for (int n = 0; n < 8; n++) {
        struct sub_bitmap *b = &parts[n];
        b->w = b->h = b->dw = b->dh = 2;
        b->stride = 16;
        b->bitmap = pixels;
        b->region_color = b->region_scaled = b->region_deep = 1;
        b->id = n + 1;
    }
    struct sub_bitmaps in = {
        .num_parts = 8,
        .parts = parts,
        .region_colors[1].mode = SUB_COLOR_VIDEO,
        .region_res = {pos, pos, scale, scale},
    };
    uint64_t last_id = 0;
    struct split_regions *s = split_regions(NULL, &in, video, &last_id);
    assert_int_equal(s->num_before, 4);
    assert_int_equal(s->num_after, 8);
    for (int n = 0; n < 4; n++) {
        assert_int_equal(s->before[n].id, n + 5);
        // Not changed at all
        assert_int_equal(s->after[n].id, n + 1);
        // Only what is outside
        const struct sub_bitmap *a = &s->after[n + 4];
        assert_int_equal(n % 2 ? a->y : a->x, n < 2 ? size : -1);
        assert_int_equal(n % 2 ? a->h : a->w, 1);
        assert_int_equal(n % 2 ? a->w : a->h, 2);
    }
    talloc_free(s);
}

static void test_edges(void)
{
    static const int sizes[] = {240, 480, 576, 720, 1080, 1920, 2160};
    check_edges(1080, 100, 313);
    for (int n = 0; n < MP_ARRAY_SIZE(sizes); n++) {
        for (int dst_size = 16; dst_size < 2200; dst_size++)
            check_edges(sizes[n], dst_size * 7 % 300, dst_size);
    }
}

// A sign covering dialogue, for all combinations of alpha. All colors of
// typesetting have to be changed by tone mapping, but not those of dialogue.
static double test_tone_mapping(bool deep)
{
    enum { SIZE = 256 };
    static uint16_t sign[SIZE * SIZE][4], dialogue[SIZE * SIZE][4];
    static const double video[3] = {0.8, 0.3, 0.05}, s_color[3] = {0.1, 0.9, 0.6},
                        d_color[3] = {1, 0.8, 0.2};
    for (int i = 0; i < SIZE * SIZE; i++) {
        sign[i][3] = i % SIZE * 257;
        dialogue[i][3] = i / SIZE * 257;
        for (int k = 0; k < 3; k++) {
            sign[i][k] = lrint(s_color[k] * sign[i][3]);
            dialogue[i][k] = lrint(d_color[k] * dialogue[i][3]);
        }
    }
    struct sub_bitmap parts[2] = {
        {.id = 1, .w = SIZE, .h = SIZE, .stride = 8 * SIZE, .bitmap = dialogue, .region_deep = true},
        {.id = 2, .w = SIZE, .h = SIZE, .stride = 8 * SIZE, .bitmap = sign, .region_deep = true,
         .region_color = 1},
    };
    void *ctx = talloc_new(NULL);
    if (!deep)
        convert_to_8bit(ctx, &parts[0]);
    struct sub_bitmaps in = {
        .num_parts = 2,
        .parts = parts,
        .region_colors[1].mode = SUB_COLOR_VIDEO,
    };
    uint64_t last_id = 0;
    struct split_regions *s = split_regions(NULL, &in, (struct mp_rect){0, 0, SIZE, SIZE}, &last_id);
    assert_int_equal(s->num_before, 1);
    assert_int_equal(s->num_after, 2);

    double error = 0;
    for (int i = 0; i < SIZE * SIZE; i++) {
        double sa = i % SIZE / 255.0, da = i / SIZE / 255.0, res[3];
        for (int k = 0; k < 3; k++)
            res[k] = tone_map(sa * s_color[k] + (1 - sa) * video[k]);
        for (int n = 0; n < 2; n++)
            draw(res, lookup(&s->after[n], i % SIZE, i / SIZE), s->after[n].region_color);
        for (int k = 0; k < 3; k++) {
            double expected = da * sa * tone_map(s_color[k]) + (1 - sa) * da * d_color[k] +
                              (1 - da) * tone_map(sa * s_color[k] + (1 - sa) * video[k]);
            error = MPMAX(error, fabs(res[k] - expected));
        }
    }
    talloc_free(s);
    talloc_free(ctx);
    return error;
}

int main(void)
{
    double error = 0;
    int num_kept = 0, num_converted = 0;
    for (int n = 0; n < 1000; n++)
        error = MPMAX(error, test_random(&num_kept, &num_converted));
    printf("largest error: %g, %d parts with 8 bits kept, %d changed\n", error, num_kept, num_converted);
    assert_true(error < 1e-3 && num_kept > 500 && num_converted > 500);
    error = 0;
    int covered = 0;
    for (int n = 0; n < 1000; n++)
        error = MPMAX(error, test_scaled(&covered));
    printf("signs with another resolution: %g, %d parts drawn again\n", error, covered);
    assert_true(error < 1e-3 && covered > 500);
    test_edges();
    error = test_tone_mapping(true);
    printf("with tone mapping: %g\n", error);
    assert_true(error < 1e-3);
    // Colors of dialogue are rounded before
    error = test_tone_mapping(false);
    printf("with tone mapping, 8 bits: %g\n", error);
    assert_true(error < 0.5 / 255 + 1e-3);
    return 0;
}
