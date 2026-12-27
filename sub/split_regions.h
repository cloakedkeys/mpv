#pragma once

#include <stdint.h>

#include "common/common.h"
#include "osd.h"

// Parts of SUBBITMAP_REGIONS, divided into those blended with the video before
// tone mapping, and those drawn afterwards.
struct split_regions {
    // Drawn in order onto the video
    struct sub_bitmap *before;
    int num_before;
    // Same, but on top of the result
    struct sub_bitmap *after;
    int num_after;
};

// Pixels of the screen which are covered by a part, at least partially.
struct mp_rect sub_region_bounds(const struct sub_bitmaps *s, const struct sub_bitmap *b);

// Draw all parts using SUB_COLOR_VIDEO before converting colors. The result is
// the same as from drawing everything in order:
//  - If one of them covers something which has to be drawn after converting,
//    it's drawn again on top of only that, and that gets more transparent.
//  - The parts outside of the video are only drawn afterwards.
//  - Parts with region_scaled still have it if they are drawn as a whole. What is
//    drawn again on top of others is already scaled.
// Parts using SUB_COLOR_VIDEO need region_deep. New or changed parts have it too,
// and get unique ids based on *last_id, with the highest bit set. Pixels of all
// others still belong to in.
struct split_regions *split_regions(void *ta_parent, const struct sub_bitmaps *in,
                                    struct mp_rect video, uint64_t *last_id);
