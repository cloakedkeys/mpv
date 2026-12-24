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

static const uint16_t *lookup(const struct sub_bitmap *b, int x, int y)
{
    if (x < b->x || y < b->y || x >= b->x + b->w || y >= b->y + b->h)
        return NULL;
    return (uint16_t *)((uint8_t *)b->bitmap + (y - b->y) * b->stride) + 4 * (x - b->x);
}

// Without tone mapping, the result has to be the same as when drawing in order.
static double test_random(void)
{
    static const int alphas[] = {0, 65535, 65535, 32768, 50000, 700, 65000};
    void *ctx = talloc_new(NULL);
    struct sub_bitmaps in = {
        .deep_regions = true,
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
        b->stride = 8 * (b->w + rnd(3));
        uint16_t *pixels = talloc_zero_size(ctx, b->stride * b->h);
        b->bitmap = pixels;
        for (int i = 0; i < b->stride * b->h / 8; i++) {
            int alpha = alphas[rnd(MP_ARRAY_SIZE(alphas))];
            for (int k = 0; k < 3; k++)
                pixels[4 * i + k] = alpha * (rnd(1001) / 1000.0);
            pixels[4 * i + 3] = alpha;
        }
    }

    struct mp_rect video = {5, 6, W - 7, H - 4};
    uint64_t last_id = 0;
    struct split_regions *s = split_regions(ctx, &in, video, &last_id);
    for (int i = 0; i < s->num_after; i++) {
        struct sub_bitmap *a = &s->after[i];
        for (int n = 0; n < in.num_parts; n++) {
            if (in.parts[n].id == a->id)
                assert_true(in.parts[n].bitmap == a->bitmap && in.parts[n].w == a->w);
        }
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

// A sign covering dialogue, for all combinations of alpha. All colors of
// typesetting have to be changed by tone mapping, but not those of dialogue.
static double test_tone_mapping(void)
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
        {.id = 1, .w = SIZE, .h = SIZE, .stride = 8 * SIZE, .bitmap = dialogue},
        {.id = 2, .w = SIZE, .h = SIZE, .stride = 8 * SIZE, .bitmap = sign, .region_color = 1},
    };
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
    return error;
}

int main(void)
{
    double error = 0;
    for (int n = 0; n < 1000; n++)
        error = MPMAX(error, test_random());
    printf("largest error: %g\n", error);
    assert_true(error < 1e-3);
    error = test_tone_mapping();
    printf("with tone mapping: %g\n", error);
    assert_true(error < 1e-3);
    return 0;
}
