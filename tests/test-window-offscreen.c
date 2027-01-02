/* test-window-offscreen.c
 *
 * Copyright 2026 Zach Podbielniak
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A window without a window system (docs/api/core.org): with both display
 * variables unset it opens, draws into a render texture and closes, twice;
 * the environment can ask for it; and who says no gets a window as before.
 * It needs EGL and no display; where /dev/dri is missing it skips.
 */

#include <graylib.h>
#include <raylib.h>

#define SKIP_WITHOUT_OFFSCREEN() \
    do { \
        if (!g_file_test ("/dev/dri", G_FILE_TEST_IS_DIR)) \
        { \
            g_test_skip ("no graphics device"); \
            return; \
        } \
        if (!grl_window_set_offscreen (TRUE)) \
        { \
            g_test_skip ("not in this build"); \
            return; \
        } \
    } while (0)

/* opens, draws a red rectangle on blue, reads both back, closes */
static void
draw_once (void)
{
    g_autoptr(GrlWindow) window = grl_window_new (64, 48, "offscreen");
    RenderTexture2D      canvas;
    Image                image;
    Color                inside;
    Color                outside;

    g_assert_true (grl_window_is_ready (window));
    g_assert_true (IsWindowReady ());
    /* larger than the window: its size does not matter */
    canvas = LoadRenderTexture (320, 200);
    g_assert_cmpuint (canvas.id, !=, 0);
    BeginTextureMode (canvas);
    ClearBackground (BLUE);
    DrawRectangle (100, 50, 100, 100, RED);
    EndTextureMode ();
    image = LoadImageFromTexture (canvas.texture);
    g_assert_cmpint (image.width, ==, 320);
    inside = GetImageColor (image, 150, 100);
    outside = GetImageColor (image, 10, 10);
    g_assert_cmpint (inside.r, ==, RED.r);
    g_assert_cmpint (inside.b, ==, RED.b);
    g_assert_cmpint (outside.r, ==, BLUE.r);
    g_assert_cmpint (outside.b, ==, BLUE.b);
    /* a whole frame does no harm */
    grl_window_begin_drawing (window);
    grl_window_end_drawing (window);
    g_assert_false (grl_window_should_close (window));
    UnloadImage (image);
    UnloadRenderTexture (canvas);
}

static void
test_draws (void)
{
    SKIP_WITHOUT_OFFSCREEN ();
    g_assert_true (grl_window_get_offscreen ());
    draw_once ();
    g_assert_false (IsWindowReady ());
    /* and again in the same process */
    draw_once ();
}

static void
test_environment (void)
{
    if (!g_test_subprocess ())
    {
        g_test_trap_subprocess (NULL, 0, G_TEST_SUBPROCESS_DEFAULT);
        g_test_trap_assert_passed ();
        return;
    }
    /* nobody has called grl_window_set_offscreen() in this process */
    g_unsetenv ("GRL_WINDOW_OFFSCREEN");
    g_assert_false (grl_window_get_offscreen ());
    g_setenv ("GRL_WINDOW_OFFSCREEN", "0", TRUE);
    g_assert_false (grl_window_get_offscreen ());
    g_setenv ("GRL_WINDOW_OFFSCREEN", "1", TRUE);
    if (!grl_window_get_offscreen ())
        return;                                 /* not in this build */
    if (g_file_test ("/dev/dri", G_FILE_TEST_IS_DIR))
        draw_once ();
    /* what the program says counts for more */
    g_assert_true (grl_window_set_offscreen (FALSE));
    g_assert_false (grl_window_get_offscreen ());
}

/* asked for and taken back: there is no window without a display again */
static void
test_taken_back (void)
{
    SKIP_WITHOUT_OFFSCREEN ();
    draw_once ();
    g_assert_true (grl_window_set_offscreen (FALSE));
    g_test_expect_message (NULL, G_LOG_LEVEL_WARNING, "*GLFW could not initialize*");
    {
        g_autoptr(GrlWindow) window = grl_window_new (64, 48, "none");

        g_assert_null (window);
    }
    g_test_assert_expected_messages ();
}

/* a least size is the least, not the most (GLFW's platform had the limits
 * for the height crossed) */
static void
test_least_size (void)
{
    SKIP_WITHOUT_OFFSCREEN ();
    g_assert_true (grl_window_set_offscreen (TRUE));
    /* only a window that can change its size has limits */
    SetConfigFlags (FLAG_WINDOW_RESIZABLE);
    {
        g_autoptr(GrlWindow) window = grl_window_new (640, 480, "offscreen");

        /* the limits are applied when they are set: a window above the
         * least stays, one below it grows */
        grl_window_set_min_size (window, 320, 200);
        g_assert_cmpint (GetScreenWidth (), ==, 640);
        g_assert_cmpint (GetScreenHeight (), ==, 480);
        grl_window_set_min_size (window, 700, 500);
        g_assert_cmpint (GetScreenWidth (), ==, 700);
        g_assert_cmpint (GetScreenHeight (), ==, 500);
    }
}

int
main (int   argc,
      char *argv[])
{
    /* nothing of this may reach a desktop: libwayland tries wayland-0 of the
       runtime directory even when nobody names it */
    g_unsetenv ("DISPLAY");
    g_unsetenv ("WAYLAND_DISPLAY");
    g_setenv ("XDG_RUNTIME_DIR", "/nonexistent", TRUE);
    g_test_init (&argc, &argv, NULL);
    SetTraceLogLevel (LOG_WARNING);
    g_test_add_func ("/window-offscreen/draws", test_draws);
    g_test_add_func ("/window-offscreen/environment", test_environment);
    g_test_add_func ("/window-offscreen/taken-back", test_taken_back);
    g_test_add_func ("/window-offscreen/least-size", test_least_size);
    return g_test_run ();
}
