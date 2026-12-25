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

// Two lines at the same time, and one before and after them.
static const char text_script[] =
    "memory://[Script Info]\n"
    "ScriptType: v4.00+\n"
    "Style Group: Songs=Opening\n"
    "[V4+ Styles]\n"
    "Format: Name, Fontname, Fontsize, PrimaryColour, Outline, Shadow, Alignment\n"
    "Style: Default,Sans,16,&H00FFFFFF,0,0,2\n"
    "Style: Opening,Sans,16,&H00FFFFFF,0,0,2\n"
    "[Events]\n"
    "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
    "Dialogue: 0,0:00:01.00,0:00:02.00,Default,,0,0,0,,Hello\n"
    "Dialogue: 0,0:00:03.00,0:00:04.00,Default,,0,0,0,,{\\pos(8,8)}Sign\n"
    "Dialogue: 0,0:00:03.00,0:00:04.50,Opening,,0,0,0,,Song\n"
    "Dialogue: 0,0:00:05.00,0:00:06.00,Default,,0,0,0,,World\n";

// Has to be freed with mpv_free_node_contents().
static mpv_node take_screenshot(void)
{
    const char *cmd[] = {"screenshot-raw", "subtitles", "bgr0", NULL};
    mpv_node res;
    int ret = mpv_command_ret(ctx, cmd, &res);
    if (ret < 0)
        fail("Taking a screenshot failed: %s\n", mpv_error_string(ret));
    return res;
}

// Check which squares are visible, e.g. "13" for the first and third one.
static void check_visible(const char *expect)
{
    mpv_node res = take_screenshot();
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

static void wait_restart(void)
{
    while (wrap_wait_event()->event_id != MPV_EVENT_PLAYBACK_RESTART) {}
}

static void load(const char *path, const char *sub)
{
    reload_file(path);
    // Subtitles aren't displayed before the first frame
    wait_restart();
    const char *cmd[] = {"sub-add", sub, NULL};
    command(cmd);
}

static void test_picture(const char *file)
{
    // Set before there is a track, and with a group which doesn't exist
    set_property_string("sub-ass-hide-groups", "signs,Unknown");
    set_property_string("image-display-duration", "inf");
    load(file, script);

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
}

static void sub_seek(const char *skip, const char *expect)
{
    const char *cmd[] = {"sub-seek", skip, NULL};
    command(cmd);
    wait_restart();
    check_string("sub-text", expect);
}

static void check_lines(int expect)
{
    mpv_node lines;
    get_property("sub-lines", MPV_FORMAT_NODE, &lines);
    if (lines.u.list->num != expect)
        fail("Expected %d lines, but got %d!\n", expect, lines.u.list->num);
    mpv_free_node_contents(&lines);
}

static bool same_picture(const mpv_node *a, const mpv_node *b)
{
    const mpv_byte_array *data[2] = {0};
    for (int i = 0; i < 2; i++) {
        const mpv_node_list *list = (i ? b : a)->u.list;
        for (int n = 0; n < list->num; n++) {
            if (!strcmp(list->keys[n], "data"))
                data[i] = list->values[n].u.ba;
        }
        if (!data[i])
            fail("Screenshot without data\n");
    }
    return data[0]->size == data[1]->size && !memcmp(data[0]->data, data[1]->data, data[0]->size);
}

// Without ASS rendering, all current lines are displayed as a single text.
static void test_plain_text(const char *option, const char *value, const char *def)
{
    set_property_string(option, value);
    // This can create the track again, so wait until it's complete
    command_string("seek 3.1 absolute+exact");
    wait_restart();
    static const char *const hidden[] = {"Dialogue,Signs,Songs", "Signs", "Songs", ""};
    mpv_node shots[4];
    for (int n = 0; n < 4; n++) {
        set_property_string("sub-ass-hide-groups", hidden[n]);
        shots[n] = take_screenshot();
    }
    set_property_string("sub-visibility", "no");
    mpv_node empty = take_screenshot();
    set_property_string("sub-visibility", "yes");

    if (!same_picture(&shots[0], &empty))
        fail("%s=%s: hidden lines are displayed\n", option, value);
    if (same_picture(&shots[3], &empty)) {
        printf("There is no font, skipping %s=%s\n", option, value);
    } else {
        for (int n = 0; n < 4; n++) {
            for (int i = 0; i < n; i++) {
                if (same_picture(&shots[n], &shots[i]))
                    fail("%s=%s: same picture for '%s' and '%s'\n", option, value, hidden[n], hidden[i]);
            }
        }
    }
    for (int n = 0; n < 4; n++)
        mpv_free_node_contents(&shots[n]);
    mpv_free_node_contents(&empty);
    set_property_string(option, def);
    command_string("seek 3.1 absolute+exact");
    wait_restart();
}

static void test_text(const char *file)
{
    // 7 seconds which can be seeked, with 10 FPS
    char path[70 * 512] = "mf://";
    size_t len = strlen(path), file_len = strlen(file);
    if ((file_len + 1) * 70 + len >= sizeof(path))
        fail("Path is too long: %s\n", file);
    for (int n = 0; n < 70; n++) {
        if (n)
            path[len++] = ',';
        memcpy(path + len, file, file_len + 1);
        len += file_len;
    }
    set_property_string("mf-fps", "10");
    set_property_string("sub-font-size", "300"); // for 720 pixels
    load(path, text_script);

    check_lines(4);
    sub_seek("1", "Hello");
    sub_seek("1", "Sign\nSong");
    sub_seek("1", "World");
    sub_seek("-1", "Sign\nSong");
    check_double("sub-start", 3);
    check_double("sub-end", 4.5);

    set_property_string("sub-ass-hide-groups", "Songs");
    check_lines(3);
    check_string("sub-text", "Sign");
    check_string("sub-text/ass", "{\\pos(8,8)}Sign");
    check_double("sub-end", 4);
    set_property_string("sub-ass-hide-groups", "Signs");
    check_string("sub-text", "Song");
    check_double("sub-end", 4.5);
    set_property_string("sub-ass-hide-groups", "Signs,Songs");
    check_lines(2);
    check_string("sub-text", "");
    double start;
    if (mpv_get_property(ctx, "sub-start", MPV_FORMAT_DOUBLE, &start) >= 0)
        fail("sub-start is %f for a hidden line\n", start);

    test_plain_text("sub-ass", "no", "yes");
    test_plain_text("sub-ass-override", "strip", "scale");

    // Steps over the hidden lines
    set_property_string("sub-ass-hide-groups", "Signs,Songs");
    sub_seek("1", "World");
    sub_seek("-1", "Hello");
    sub_seek("1", "World");
    set_property_string("sub-ass-hide-groups", "Dialogue,Signs");
    sub_seek("-1", "Song");
    set_property_string("sub-ass-hide-groups", "Songs");
    check_string("sub-text", "Sign");

    // Gaps are only closed if there is nothing else in between
    command_string("seek 2.5 absolute+exact");
    wait_restart();
    set_property_string("sub-fix-timing-threshold", "3100");
    set_property_string("sub-fix-timing", "yes");
    set_property_string("sub-ass-hide-groups", "Signs");
    check_string("sub-text", "");
    set_property_string("sub-ass-hide-groups", "Signs,Songs");
    check_string("sub-text", "Hello");
    set_property_string("sub-fix-timing", "no");
    check_string("sub-text", "");

    // Doesn't change the delay, as there is nothing to go to
    set_property_string("sub-ass-hide-groups", "Dialogue,Signs,Songs");
    check_lines(0);
    command_string("sub-step 1");
    check_double("sub-delay", 0);
    set_property_string("sub-ass-hide-groups", "Signs,Songs");
    command_string("sub-step 1");
    check_string("sub-text", "World");
}

int main(int argc, char *argv[])
{
    if (argc < 2)
        return 1;

    ctx = mpv_create();
    if (!ctx)
        return 1;

    atexit(exit_cleanup);

    set_property_string("pause", "yes");
    // Drawing subtitles on images with transparency isn't supported
    set_property_string("vf", "format=bgr0");
    initialize();

    if (argc > 2 && !strcmp(argv[2], "text")) {
        test_text(argv[1]);
    } else {
        test_picture(argv[1]);
    }

    command_string("quit");
    while (wrap_wait_event()->event_id != MPV_EVENT_SHUTDOWN) {}

    return 0;
}
