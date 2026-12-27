/* test-audio-output.c
 *
 * Copyright 2026 Zach Podbielniak
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Choosing the output the device plays on, and mono.
 *
 * The outputs are those of a stand-in for libasound (stub-alsa.c), so the
 * machine's own are never opened; PulseAudio is pointed at nothing.
 */

#include <glib.h>

#ifdef __linux__

#include <dlfcn.h>
#include <raylib.h>
#include "src/grl-enums.h"
#include "src/audio/grl-audio-device.h"
#include "src/audio/grl-audio-stream.h"
#include "stub-alsa.h"

/* 0.5 after raylib's pan law, x (3 - x x) / 2 at x = 1/2 */
#define LEVEL (0.5f * 0.6875f)

static StubAlsaSetBehaviour stub_set_behaviour;
static StubAlsaGetCount     stub_get_opens;
static StubAlsaGetCount     stub_get_closes;
static StubAlsaGetName      stub_get_name;
static StubAlsaGetHeard     stub_get_heard;

static void
load_stub (void)
{
    void *stub = dlopen (STUB_ALSA_PATH, RTLD_NOW | RTLD_LOCAL);

    if (stub == NULL)
        g_error ("%s", dlerror ());
    g_assert_true (dlopen ("libasound.so.2", RTLD_NOW | RTLD_NOLOAD) == stub);
    stub_set_behaviour = (StubAlsaSetBehaviour)dlsym (stub, "stub_alsa_set_behaviour");
    stub_get_opens = (StubAlsaGetCount)dlsym (stub, "stub_alsa_get_opens");
    stub_get_closes = (StubAlsaGetCount)dlsym (stub, "stub_alsa_get_closes");
    stub_get_name = (StubAlsaGetName)dlsym (stub, "stub_alsa_get_name");
    stub_get_heard = (StubAlsaGetHeard)dlsym (stub, "stub_alsa_get_heard");
    g_assert_true (stub_set_behaviour != NULL && stub_get_opens != NULL && stub_get_closes != NULL &&
                   stub_get_name != NULL && stub_get_heard != NULL);
    stub_set_behaviour ((gint)STUB_ALSA_PLAYING, G_MAXINT);
    SetTraceLogLevel (LOG_WARNING);
}

static void
assert_output (const gchar *alsa,
               const gchar *name)
{
    g_autofree gchar *now = grl_audio_device_get_output ();

    g_assert_cmpstr (stub_get_name (), ==, alsa);
    if (name != NULL)
        g_assert_cmpstr (now, ==, name);
}

/* All there are, by the names a player knows; none without audio. */
static void
test_list (void)
{
    static const gchar *const wanted[] = { "Default output", "First output", "Second output", NULL };
    const gint                opens = stub_get_opens ();
    g_auto(GStrv)             any = NULL;
    g_auto(GStrv)             alsa = NULL;
    g_auto(GStrv)             none = NULL;

    any = grl_audio_device_list_outputs ();
    g_assert_cmpstrv (any, wanted);
    grl_audio_device_set_preferred_backend (GRL_AUDIO_BACKEND_ALSA);
    alsa = grl_audio_device_list_outputs ();
    g_assert_cmpstrv (alsa, wanted);
    grl_audio_device_set_preferred_backend (GRL_AUDIO_BACKEND_NONE);
    none = grl_audio_device_list_outputs ();
    g_assert_cmpuint (g_strv_length (none), ==, 0);
    grl_audio_device_set_preferred_backend (GRL_AUDIO_BACKEND_AUTO);
    /* asking opens nothing */
    g_assert_cmpint (stub_get_opens (), ==, opens);
    g_assert_null (grl_audio_device_get_output ());
}

/* Before the device opens, while it is open, one that is not there, and back. */
static void
test_choose (void)
{
    GrlAudioDevice *device;
    gint            opens;

    g_assert_true (grl_audio_device_set_output ("Second output"));
    g_assert_cmpint (stub_get_opens (), ==, 0);
    device = grl_audio_device_get_default ();
    g_assert_true (grl_audio_device_is_ready (device));
    assert_output ("stub_second", "Second output");
    /* the same again: nothing happens */
    opens = stub_get_opens ();
    g_assert_true (grl_audio_device_set_output ("Second output"));
    g_assert_cmpint (stub_get_opens (), ==, opens);
    /* another, while it plays */
    grl_audio_device_set_master_volume (device, 0.5f);
    g_assert_true (grl_audio_device_set_output ("First output"));
    g_assert_true (grl_audio_device_is_ready (device));
    assert_output ("stub_first", "First output");
    g_assert_cmpfloat (GetMasterVolume (), ==, 0.5f);
    grl_audio_device_set_master_volume (device, 1.0f);
    /* one that is not there: the default */
    g_assert_false (grl_audio_device_set_output ("Unplugged headphones"));
    g_assert_true (grl_audio_device_is_ready (device));
    assert_output ("default", NULL);
    g_assert_false (grl_audio_device_set_output ("Unplugged headphones"));
    /* an empty name is no name */
    g_assert_true (grl_audio_device_set_output (""));
    assert_output ("default", NULL);
    g_assert_true (grl_audio_device_set_output (NULL));
    /* what is chosen while it is closed counts when it opens */
    grl_audio_device_close (device);
    g_assert_cmpint (stub_get_opens (), ==, stub_get_closes ());
    opens = stub_get_opens ();
    g_assert_true (grl_audio_device_set_output ("First output"));
    g_assert_cmpint (stub_get_opens (), ==, opens);
    g_assert_true (grl_audio_device_init_audio (device));
    assert_output ("stub_first", "First output");
}

static void
play_left (gpointer buffer,
           guint    n_frames,
           gpointer user_data)
{
    gfloat *out = buffer;
    guint   i;

    (void)user_data;
    for (i = 0; i < n_frames; i++)
    {
        out[2 * i] = 0.5f;
        out[2 * i + 1] = 0.0f;
    }
}

/* What was loaded and what plays goes on at another output, at the right speed;
 * and mono is mono, also there. */
static void
test_goes_on (void)
{
    static gfloat             silence[48000];
    const Wave                wave = { 48000, 48000, 32, 1, silence };
    g_autoptr(GrlAudioStream) stream = NULL;
    GrlAudioDevice           *device;
    Sound                     before;
    Sound                     after;
    gfloat                    heard[2];

    g_assert_true (grl_audio_device_set_output ("First output"));
    device = grl_audio_device_get_default ();
    (void)grl_audio_device_init_audio (device);
    g_assert_true (grl_audio_device_is_ready (device));
    before = LoadSoundFromWave (wave);
    stream = grl_audio_stream_new (48000, 32, 2);
    grl_audio_stream_set_callback (stream, play_left, NULL, NULL);
    grl_audio_stream_play (stream);
    stub_get_heard (heard);
    g_assert_cmpfloat_with_epsilon (heard[0], LEVEL, 1e-4f);
    g_assert_cmpfloat_with_epsilon (heard[1], 0.0f, 1e-4f);

    /* the second output has another rate: the mix keeps the first one's */
    g_assert_true (grl_audio_device_set_output ("Second output"));
    after = LoadSoundFromWave (wave);
    g_assert_cmpuint (after.frameCount, ==, before.frameCount);
    stub_get_heard (heard);
    g_assert_cmpfloat_with_epsilon (heard[0], LEVEL, 1e-4f);
    g_assert_cmpfloat_with_epsilon (heard[1], 0.0f, 1e-4f);

    g_assert_false (grl_audio_device_get_mono ());
    grl_audio_device_set_mono (TRUE);
    g_assert_true (grl_audio_device_get_mono ());
    stub_get_heard (heard);
    g_assert_cmpfloat_with_epsilon (heard[0], 0.5f * LEVEL, 1e-4f);
    g_assert_cmpfloat_with_epsilon (heard[1], 0.5f * LEVEL, 1e-4f);
    g_assert_true (grl_audio_device_set_output (NULL));
    stub_get_heard (heard);
    g_assert_cmpfloat_with_epsilon (heard[1], 0.5f * LEVEL, 1e-4f);
    grl_audio_device_set_mono (FALSE);
    stub_get_heard (heard);
    g_assert_cmpfloat_with_epsilon (heard[1], 0.0f, 1e-4f);

    /* asked for while it is closed */
    grl_audio_device_close (device);
    grl_audio_device_set_mono (TRUE);
    g_assert_true (grl_audio_device_init_audio (device));
    stub_get_heard (heard);
    g_assert_cmpfloat_with_epsilon (heard[1], 0.5f * LEVEL, 1e-4f);
    grl_audio_device_set_mono (FALSE);
    UnloadSound (before);
    UnloadSound (after);
}

int
main (int   argc,
      char *argv[])
{
    g_test_init (&argc, &argv, NULL);
    g_unsetenv ("GRL_AUDIO_BACKEND");
    g_setenv ("PULSE_SERVER", "unix:/nonexistent/test-audio-output", TRUE);
    load_stub ();

    g_test_add_func ("/audio-output/list", test_list);
    g_test_add_func ("/audio-output/choose", test_choose);
    g_test_add_func ("/audio-output/goes-on", test_goes_on);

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
    g_test_add_func ("/audio-output/list", test_not_here);
    return g_test_run ();
}

#endif
