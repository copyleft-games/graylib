/* grl-audio-device.h
 *
 * Copyright 2025 Zach Podbielniak
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Audio device singleton for managing the audio subsystem.
 */

#pragma once

#if !defined(GRAYLIB_INSIDE) && !defined(GRAYLIB_COMPILATION)
#error "Only <graylib.h> can be included directly."
#endif

#include <glib-object.h>
#include "../grl-version.h"
#include "../grl-enums.h"

G_BEGIN_DECLS

#define GRL_TYPE_AUDIO_DEVICE (grl_audio_device_get_type ())

GRL_AVAILABLE_IN_ALL
G_DECLARE_DERIVABLE_TYPE (GrlAudioDevice, grl_audio_device, GRL, AUDIO_DEVICE, GObject)

/**
 * GrlAudioDeviceClass:
 * @parent_class: The parent class
 *
 * The class structure for #GrlAudioDevice.
 */
struct _GrlAudioDeviceClass
{
    GObjectClass parent_class;

    /*< private >*/
    gpointer _reserved[8];
};

/*
 * Singleton access
 */

/**
 * grl_audio_device_get_default:
 *
 * Gets the default audio device singleton. The audio device is created
 * and initialized on first call.
 *
 * Returns: (transfer none): The default #GrlAudioDevice
 */
GRL_AVAILABLE_IN_ALL
GrlAudioDevice *    grl_audio_device_get_default        (void);

/*
 * Lifecycle
 */

/**
 * grl_audio_device_init_audio:
 * @self: A #GrlAudioDevice
 *
 * Initializes the audio device. This is called automatically by
 * grl_audio_device_get_default(), but can be called explicitly
 * for manual control.
 *
 * Returns: %TRUE if initialization succeeded
 */
GRL_AVAILABLE_IN_ALL
gboolean            grl_audio_device_init_audio         (GrlAudioDevice     *self);

/**
 * grl_audio_device_close:
 * @self: A #GrlAudioDevice
 *
 * Closes the audio device and releases all audio resources.
 * After calling this, the audio device can be reinitialized
 * with grl_audio_device_init_audio().
 *
 * This returns also when the sound device is stuck and takes no more
 * data; with a system raylib (`RAYLIB_SHARED=1`) it may wait for ever
 * then.
 */
GRL_AVAILABLE_IN_ALL
void                grl_audio_device_close              (GrlAudioDevice     *self);

/**
 * grl_audio_device_is_ready:
 * @self: A #GrlAudioDevice
 *
 * Checks if the audio device is initialized and ready.
 *
 * Returns: %TRUE if the audio device is ready
 */
GRL_AVAILABLE_IN_ALL
gboolean            grl_audio_device_is_ready           (GrlAudioDevice     *self);

/*
 * Master volume control
 */

/**
 * grl_audio_device_set_master_volume:
 * @self: A #GrlAudioDevice
 * @volume: Master volume (0.0 to 1.0)
 *
 * Sets the master volume for all audio output.
 */
GRL_AVAILABLE_IN_ALL
void                grl_audio_device_set_master_volume  (GrlAudioDevice     *self,
                                                         gfloat              volume);

/**
 * grl_audio_device_get_master_volume:
 * @self: A #GrlAudioDevice
 *
 * Gets the current master volume setting.
 *
 * This returns the value that was set via grl_audio_device_set_master_volume().
 * For the actual system volume, use grl_audio_device_get_master_volume_actual().
 *
 * Returns: The master volume (0.0 to 1.0)
 */
GRL_AVAILABLE_IN_ALL
gfloat              grl_audio_device_get_master_volume  (GrlAudioDevice     *self);

/**
 * grl_audio_device_get_master_volume_actual:
 * @self: A #GrlAudioDevice
 *
 * Gets the actual master volume from the audio system.
 *
 * This queries the audio system directly for the current volume level,
 * which may differ from the value set via grl_audio_device_set_master_volume()
 * if the system volume was changed externally.
 *
 * Returns: The actual master volume (0.0 to 1.0)
 */
GRL_AVAILABLE_IN_ALL
gfloat              grl_audio_device_get_master_volume_actual (GrlAudioDevice *self);

/**
 * grl_audio_device_set_default_buffer_size:
 * @self: A #GrlAudioDevice
 * @size: The default buffer size in samples
 *
 * Sets the default buffer size for new audio streams.
 *
 * This affects the latency and performance of audio streams created
 * after this call. Smaller buffers reduce latency but may cause
 * audio glitches on slower systems. The default is typically 4096.
 *
 * Note: This must be called before creating audio streams to take effect.
 */
GRL_AVAILABLE_IN_ALL
void                grl_audio_device_set_default_buffer_size (GrlAudioDevice *self,
                                                              gint            size);

/**
 * grl_audio_device_set_preferred_backend:
 * @backend: the backend to open the device through
 *
 * Sets the backend the next grl_audio_device_init_audio() (or the first
 * grl_audio_device_get_default()) opens the device through; an open
 * device is not reopened.  The environment variable `GRL_AUDIO_BACKEND`
 * wins over this.
 */
GRL_AVAILABLE_IN_ALL
void                grl_audio_device_set_preferred_backend (GrlAudioBackend backend);

/**
 * grl_audio_device_get_preferred_backend:
 *
 * Gets the backend the device will open through: what
 * `GRL_AUDIO_BACKEND` names when set, else what
 * grl_audio_device_set_preferred_backend() set
 * (%GRL_AUDIO_BACKEND_AUTO by default).
 *
 * Returns: the effective backend preference
 */
GRL_AVAILABLE_IN_ALL
GrlAudioBackend     grl_audio_device_get_preferred_backend (void);

/**
 * grl_audio_device_list_outputs:
 *
 * Asks the system for the outputs there are now: speakers, headphones, a
 * television.  This is done through the backend that would open the device
 * (grl_audio_device_get_preferred_backend()); with %GRL_AUDIO_BACKEND_AUTO that
 * is PulseAudio where it runs, also PipeWire's, since ALSA does not know the
 * outputs behind a sound server.  It takes some milliseconds, more when the
 * server is slow: not for every frame.
 *
 * Returns: (transfer full) (array zero-terminated=1): their names, as a player
 *   knows them; empty with no output, no audio, or a system raylib
 *
 * Since: 0.41
 */
GRL_AVAILABLE_IN_ALL
gchar **            grl_audio_device_list_outputs      (void);

/**
 * grl_audio_device_set_output:
 * @name: (nullable): one of grl_audio_device_list_outputs(), or %NULL for
 *   the default output of the system
 *
 * Chooses where the sound comes out.  An open device is closed and opened
 * again: sounds, music and streams stay as they are and go on after a gap of some
 * tenths of a second.  Otherwise it counts when the device is opened.
 *
 * When there is no output of that name, or it does not open, the default is
 * used, and @name is kept: it counts the next time the device opens.  With a
 * chosen output, %GRL_AUDIO_BACKEND_AUTO tries PulseAudio before ALSA.
 *
 * Returns: %FALSE when the device is open now and plays somewhere else
 *
 * Since: 0.41
 */
GRL_AVAILABLE_IN_ALL
gboolean            grl_audio_device_set_output        (const gchar        *name);

/**
 * grl_audio_device_get_output:
 *
 * Returns: (transfer full) (nullable): the name of the output that plays now, or
 *   %NULL when the device is closed or with a system raylib
 *
 * Since: 0.41
 */
GRL_AVAILABLE_IN_ALL
gchar *             grl_audio_device_get_output        (void);

/**
 * grl_audio_device_set_mono:
 * @mono: whether both sides play the same
 *
 * Makes everything the device plays mono, for who hears with one ear: the mean of
 * both sides goes to both.  It counts at once, or when the device is opened.
 *
 * Since: 0.41
 */
GRL_AVAILABLE_IN_ALL
void                grl_audio_device_set_mono          (gboolean            mono);

/**
 * grl_audio_device_get_mono:
 *
 * Returns: whether both sides play the same
 *
 * Since: 0.41
 */
GRL_AVAILABLE_IN_ALL
gboolean            grl_audio_device_get_mono          (void);

/**
 * grl_audio_backend_parse:
 * @name: (nullable): a backend name
 * @backend: (out): return location for the backend
 *
 * Reads a backend name as `GRL_AUDIO_BACKEND` takes it: `auto`,
 * `alsa`, `pipewire` (ALSA, through pipewire-alsa), `pulse` or
 * `pulseaudio`, `none` (also `off`, `null`, `0`), ignoring case.
 *
 * Returns: %TRUE if @name names a backend (then @backend is set)
 */
GRL_AVAILABLE_IN_ALL
gboolean            grl_audio_backend_parse (const gchar     *name,
                                             GrlAudioBackend *backend);

G_END_DECLS
