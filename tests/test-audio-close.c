/* test-audio-close.c
 *
 * Copyright 2026 Zach Podbielniak
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Closing the audio device always returns, also when the sound device
 * makes no progress.
 *
 * miniaudio's ma_device_uninit() joins the device thread, which sits in
 * poll() without a timeout until the ALSA device takes more data; without
 * graylib's correction (tools/raylib-audio-wakeup.awk) nothing wakes it,
 * and grl_audio_device_close() waits for ever when the device is stuck.
 *
 * The stuck device is a stand-in for libasound (stub-alsa.c), so every
 * run is the same and the machine's sound device is never opened.  Each
 * case runs in a process of its own with a time limit: a hang is a failed
 * test, not a stuck suite.
 */

#include <glib.h>

#ifdef __linux__

#include <dlfcn.h>
#include "src/grl-enums.h"
#include "src/audio/grl-audio-device.h"
#include "stub-alsa.h"

/* a close that works takes milliseconds */
#define CLOSE_TIMEOUT_US (20 * G_USEC_PER_SEC)
#define OPEN_CLOSE_CYCLES (3)

static StubAlsaSetBehaviour stub_set_behaviour;
static StubAlsaGetCount     stub_get_writes;
static StubAlsaGetCount     stub_get_opens;
static StubAlsaGetCount     stub_get_closes;

/*
 * Loads the stand-in and makes sure that whoever asks for libasound.so.2
 * from here on gets it: no test may open the real device.
 */
static void
load_stub (void)
{
    void *stub;
    void *found;

    stub = dlopen (STUB_ALSA_PATH, RTLD_NOW | RTLD_LOCAL);
    if (stub == NULL)
        g_error ("%s", dlerror ());
    found = dlopen ("libasound.so.2", RTLD_NOW | RTLD_NOLOAD);
    g_assert_true (found == stub);

    stub_set_behaviour = (StubAlsaSetBehaviour)dlsym (stub, "stub_alsa_set_behaviour");
    stub_get_writes = (StubAlsaGetCount)dlsym (stub, "stub_alsa_get_writes");
    stub_get_opens = (StubAlsaGetCount)dlsym (stub, "stub_alsa_get_opens");
    stub_get_closes = (StubAlsaGetCount)dlsym (stub, "stub_alsa_get_closes");
    g_assert_true (stub_set_behaviour != NULL && stub_get_writes != NULL &&
                   stub_get_opens != NULL && stub_get_closes != NULL);
}

/*
 * Opens the device, lets it take @writes writes, waits until its thread
 * is stuck and closes it; several times, since a close must leave a
 * device that opens again.
 */
static void
open_and_close (StubAlsaBehaviour behaviour,
                gint              writes)
{
    GrlAudioDevice *device;
    gint            cycle;

    g_unsetenv ("GRL_AUDIO_BACKEND");
    load_stub ();
    stub_set_behaviour ((gint)behaviour, writes);
    grl_audio_device_set_preferred_backend (GRL_AUDIO_BACKEND_ALSA);

    device = grl_audio_device_get_default ();
    for (cycle = 1; cycle <= OPEN_CLOSE_CYCLES; cycle++)
    {
        g_assert_true (grl_audio_device_init_audio (device));
        g_assert_cmpint (stub_get_opens (), ==, cycle);

        while (stub_get_writes () < writes)
            g_usleep (1000);
        /* the thread goes back to poll(); it stays there for good */
        g_usleep (50000);
        g_assert_cmpint (stub_get_writes (), ==, writes);

        grl_audio_device_close (device);
        g_assert_false (grl_audio_device_is_ready (device));
        g_assert_cmpint (stub_get_closes (), ==, cycle);
    }
}

/* runs the calling test case again in a process with a time limit */
static void
expect_close_returns (void)
{
    g_test_trap_subprocess (NULL, CLOSE_TIMEOUT_US, G_TEST_SUBPROCESS_DEFAULT);
    if (g_test_trap_reached_timeout ())
        g_error ("grl_audio_device_close() did not return");
    g_test_trap_assert_passed ();
}

/* the device never takes anything */
static void
test_stalled (void)
{
    if (g_test_subprocess ())
        open_and_close (STUB_ALSA_STALLED, 0);
    else
        expect_close_returns ();
}

/* the device plays for a while, then stops taking data */
static void
test_stalled_after_playing (void)
{
    if (g_test_subprocess ())
        open_and_close (STUB_ALSA_STALLED, 20);
    else
        expect_close_returns ();
}

/* the card is gone: poll() returns at once with an error, again and again */
static void
test_unplugged (void)
{
    if (g_test_subprocess ())
        open_and_close (STUB_ALSA_UNPLUGGED, 20);
    else
        expect_close_returns ();
}

int
main (int   argc,
      char *argv[])
{
    g_test_init (&argc, &argv, NULL);

    g_test_add_func ("/audio-close/stalled", test_stalled);
    g_test_add_func ("/audio-close/stalled-after-playing", test_stalled_after_playing);
    g_test_add_func ("/audio-close/unplugged", test_unplugged);

    return g_test_run ();
}

#else

/* the stand-in replaces ALSA, which only Linux has */
static void
test_not_here (void)
{
    g_test_skip ("needs ALSA's interface (Linux)");
}

int
main (int   argc,
      char *argv[])
{
    g_test_init (&argc, &argv, NULL);
    g_test_add_func ("/audio-close/stalled", test_not_here);
    return g_test_run ();
}

#endif
