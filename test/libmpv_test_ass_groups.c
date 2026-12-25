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

#include "libmpv_common.h"

// One square of 4x4 pixels for each group, from left to right. Drawings are signs
// by default.
#define EVENT(style, text) "Dialogue: 0,0:00:00.00,0:01:00.00," style ",,0,0,0,," text \
                           "{\\p1}m 0 0 l 4 0 4 4 0 4\n"
static const char script[] =
    "memory://[Script Info]\n"
    "ScriptType: v4.00+\n"
    "PlayResX: 16\n"
    "PlayResY: 16\n"
    "Style Group: Songs=Opening\n"
    "[V4+ Styles]\n"
    "Format: Name, Fontname, Fontsize, PrimaryColour, Outline, Shadow, Alignment\n"
    "Style: Default,Sans,16,&H000000FF,0,0,7\n"
    "Style: Opening,Sans,16,&H000000FF,0,0,7\n"
    "[Events]\n"
    "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
    EVENT("Default", "{dialogue}{\\pos(0,0)}")
    EVENT("Default", "{\\pos(4,0)}")
    EVENT("Opening", "{\\pos(8,0)}")
    EVENT("Default", "{ts}{group:Logos}{\\pos(12,0)}");

// Check which squares are visible, e.g. "13" for the first and third one.
static void check_visible(const char *expect)
{
    const char *cmd[] = {"screenshot-raw", "subtitles", "bgr0", NULL};
    mpv_node res;
    int ret = mpv_command_ret(ctx, cmd, &res);
    if (ret < 0)
        fail("Taking a screenshot failed: %s\n", mpv_error_string(ret));

    int64_t w = 0, h = 0, stride = 0;
    const uint8_t *data = NULL;
    for (int n = 0; n < res.u.list->num; n++) {
        const char *key = res.u.list->keys[n];
        const mpv_node *val = &res.u.list->values[n];
        if (!strcmp(key, "w"))
            w = val->u.int64;
        if (!strcmp(key, "h"))
            h = val->u.int64;
        if (!strcmp(key, "stride"))
            stride = val->u.int64;
        if (!strcmp(key, "data"))
            data = val->u.ba->data;
    }
    if (w != 16 || h != 16 || !data)
        fail("Unexpected screenshot: %" PRId64 "x%" PRId64 "\n", w, h);

    char visible[5] = {0};
    int num = 0;
    for (int n = 0; n < 4; n++) {
        const uint8_t *p = &data[2 * stride + (n * 4 + 2) * 4];
        if (p[0] < 10 && p[1] < 10 && p[2] > 245)
            visible[num++] = '1' + n;
    }
    mpv_free_node_contents(&res);
    if (strcmp(expect, visible) != 0)
        fail("Expected squares '%s', but got '%s'!\n", expect, visible);
}

static void change_groups(const char *operation, const char *value)
{
    const char *cmd[] = {"change-list", "sub-ass-hide-groups", operation, value, NULL};
    command(cmd);
}

int main(int argc, char *argv[])
{
    if (argc != 2)
        return 1;

    ctx = mpv_create();
    if (!ctx)
        return 1;

    atexit(exit_cleanup);

    // Set before there is a track, and with a group which doesn't exist
    set_property_string("sub-ass-hide-groups", "signs,Unknown");
    set_property_string("pause", "yes");
    set_property_string("image-display-duration", "inf");
    // Drawing subtitles on images with transparency isn't supported
    set_property_string("vf", "format=bgr0");
    initialize();
    reload_file(argv[1]);
    // Subtitles aren't displayed before the first frame
    while (wrap_wait_event()->event_id != MPV_EVENT_PLAYBACK_RESTART) {}
    const char *cmd[] = {"sub-add", script, NULL};
    command(cmd);

    check_string("sub-ass-groups", "Dialogue,Signs,Songs,Logos");
    check_visible("134");
    change_groups("toggle", "Songs");
    check_visible("14");
    change_groups("append", "Dialogue");
    check_visible("4");
    change_groups("remove", "signs");
    check_visible("24");
    change_groups("set", "LOGOS");
    check_visible("123");

    // This creates the track again
    set_property_string("sub-ass-style-overrides", "PlayResX=16");
    check_visible("123");
    change_groups("clr", "");
    check_visible("1234");

    // Invalid names are ignored
    set_property_string("sub-ass-hide-groups", "a=b,Songs");
    check_visible("124");

    command_string("quit");
    while (wrap_wait_event()->event_id != MPV_EVENT_SHUTDOWN) {}

    return 0;
}
