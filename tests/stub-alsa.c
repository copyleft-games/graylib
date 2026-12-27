/* stub-alsa.c
 *
 * Copyright 2026 Zach Podbielniak
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A stand-in for libasound.so.2 with a playback device that stops making
 * progress, for test-audio-close.c, and with several outputs, for
 * test-audio-output.c.
 *
 * It is built as a shared library whose soname is libasound.so.2.  Once
 * the test has loaded it, miniaudio's dlopen ("libasound.so.2") gets this
 * copy, so the test needs neither ALSA nor a sound server and never
 * touches the machine's sound device.  Only the functions miniaudio calls
 * for playback are here; it looks the others up and lives without them.
 *
 * What the device does is set with stub_alsa_set_behaviour():
 *
 * - STALLED: accepts a number of writes, then never becomes writable
 *   again and never reports an error (a PCM whose server or hardware
 *   stopped consuming).
 * - UNPLUGGED: accepts a number of writes, then its descriptor reports an
 *   error for ever without ever being writable (a removed card).
 * - PLAYING: goes on for ever.
 *
 * The prototypes repeat <alsa/asoundlib.h> with plain types, so
 * alsa-lib-devel is not needed to build it.
 */

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <glib.h>
#include "stub-alsa.h"

#define STUB_FORMAT_FLOAT_LE (14)   /* SND_PCM_FORMAT_FLOAT_LE */
#define STUB_STATE_RUNNING   (3)    /* SND_PCM_STATE_RUNNING */
#define STUB_PARAMS_SIZE     (64)   /* opaque to the caller */

/* There is one device; its state is process-wide. */
static struct
{
    gint     behaviour;       /* StubAlsaBehaviour */
    gint     writes_allowed;  /* writes to accept before it stops */
    gint     writes;          /* accepted since the last open (atomic) */
    gint     opens;           /* snd_pcm_open() calls (atomic) */
    gint     closes;          /* snd_pcm_close() calls (atomic) */
    gint     fds[2];          /* the pipe behind the poll descriptor */
    gulong   buffer_size;
    gboolean open;
    gchar    name[64];        /* the last one opened */
    gfloat   last[2];         /* the last frame written, both sides */
} stub;

/* ---- control, called by the test ---------------------------------------- */

void
stub_alsa_set_behaviour (gint behaviour,
                         gint writes_allowed)
{
    stub.behaviour = behaviour;
    stub.writes_allowed = writes_allowed;
}

gint
stub_alsa_get_writes (void)
{
    return g_atomic_int_get (&stub.writes);
}

gint
stub_alsa_get_opens (void)
{
    return g_atomic_int_get (&stub.opens);
}

gint
stub_alsa_get_closes (void)
{
    return g_atomic_int_get (&stub.closes);
}

const gchar *
stub_alsa_get_name (void)
{
    return stub.name;
}

void
stub_alsa_get_heard (gfloat *last)
{
    /* wait for the write after this call */
    const gint before = stub_alsa_get_writes ();
    guint      i;

    for (i = 0; i < 5000 && stub_alsa_get_writes () - before < 20; i++)
        g_usleep (1000);
    last[0] = stub.last[0];
    last[1] = stub.last[1];
}

/* ---- the device --------------------------------------------------------- */

int
snd_pcm_open (void       **pcm,
              const char  *name,
              int          stream,
              int          mode)
{
    (void)stream;
    (void)mode;

    /* like a card: one at a time.  miniaudio opens the output again to ask
     * what it can do, and does without when that fails. */
    if (stub.open)
        return -EBUSY;
    /* a card that nobody knows does not open */
    if (strcmp (name, "default") != 0 && strncmp (name, "stub_", 5) != 0)
        return -1;
    g_strlcpy (stub.name, name, sizeof stub.name);

    /*
     * The descriptor is the read end of a pipe.  A byte in it makes it
     * ready, and it is never read, so the device is writable until
     * snd_pcm_writei() has taken its last write and drains it.
     */
    if (pipe (stub.fds) != 0)
        return -1;
    if (stub.writes_allowed > 0 && write (stub.fds[1], "w", 1) != 1)
        return -1;
    if (stub.writes_allowed == 0 && stub.behaviour == STUB_ALSA_UNPLUGGED)
        close (stub.fds[1]);

    g_atomic_int_set (&stub.writes, 0);
    g_atomic_int_inc (&stub.opens);
    stub.open = TRUE;
    *pcm = &stub;
    return 0;
}

int
snd_pcm_close (void *pcm)
{
    (void)pcm;

    stub.open = FALSE;
    close (stub.fds[0]);
    if (!(stub.behaviour == STUB_ALSA_UNPLUGGED &&
          g_atomic_int_get (&stub.writes) >= stub.writes_allowed))
        close (stub.fds[1]);
    g_atomic_int_inc (&stub.closes);
    return 0;
}

long
snd_pcm_writei (void       *pcm,
                const void *buffer,
                gulong      size)
{
    gchar byte;

    (void)pcm;
    if (size > 0)
        memcpy (stub.last, (const gfloat *)buffer + 2 * (size - 1), sizeof stub.last);
    /* one that never stops would else take data as fast as it comes */
    if (stub.behaviour == STUB_ALSA_PLAYING)
        g_usleep (1000);

    /* the last accepted write: from here on it makes no progress */
    if (g_atomic_int_add (&stub.writes, 1) + 1 == stub.writes_allowed)
    {
        if (read (stub.fds[0], &byte, 1) != 1)
            return -1;
        if (stub.behaviour == STUB_ALSA_UNPLUGGED)
            close (stub.fds[1]);
    }
    return (long)size;
}

int
snd_pcm_poll_descriptors_count (void *pcm)
{
    (void)pcm;
    return 1;
}

int
snd_pcm_poll_descriptors (void          *pcm,
                          struct pollfd *pfds,
                          unsigned int   space)
{
    (void)pcm;

    if (space < 1)
        return 0;
    pfds[0].fd = stub.fds[0];
    pfds[0].events = POLLIN;
    pfds[0].revents = 0;
    return 1;
}

int
snd_pcm_poll_descriptors_revents (void           *pcm,
                                  struct pollfd  *pfds,
                                  unsigned int    nfds,
                                  unsigned short *revents)
{
    (void)pcm;
    (void)nfds;

    /* a readable pipe means a writable device; a hung-up one an error */
    *revents = 0;
    if ((pfds[0].revents & POLLIN) != 0)
        *revents = POLLOUT;
    else if ((pfds[0].revents & (POLLHUP | POLLERR)) != 0)
        *revents = POLLERR;
    return 0;
}

int
snd_pcm_state (void *pcm)
{
    (void)pcm;
    return STUB_STATE_RUNNING;
}

int
snd_pcm_prepare (void *pcm)
{
    (void)pcm;
    return 0;
}

int
snd_pcm_start (void *pcm)
{
    (void)pcm;
    return 0;
}

int
snd_pcm_drop (void *pcm)
{
    (void)pcm;
    return 0;
}

int
snd_pcm_recover (void *pcm,
                 int   err,
                 int   silent)
{
    (void)pcm;
    (void)silent;
    return err;
}

/* ---- parameters: whatever is asked for is fine --------------------------- */

size_t
snd_pcm_hw_params_sizeof (void)
{
    return STUB_PARAMS_SIZE;
}

size_t
snd_pcm_sw_params_sizeof (void)
{
    return STUB_PARAMS_SIZE;
}

int
snd_pcm_hw_params_any (void *pcm,
                       void *params)
{
    (void)pcm;
    (void)params;
    return 0;
}

int
snd_pcm_hw_params_set_access (void *pcm,
                              void *params,
                              int   access)
{
    (void)pcm;
    (void)params;
    (void)access;
    return 0;
}

int
snd_pcm_hw_params_test_format (void *pcm,
                               void *params,
                               int   format)
{
    (void)pcm;
    (void)params;
    return format == STUB_FORMAT_FLOAT_LE ? 0 : -1;
}

int
snd_pcm_hw_params_set_format (void *pcm,
                              void *params,
                              int   format)
{
    return snd_pcm_hw_params_test_format (pcm, params, format);
}

int
snd_pcm_hw_params_set_channels_near (void         *pcm,
                                     void         *params,
                                     unsigned int *channels)
{
    (void)pcm;
    (void)params;
    (void)channels;
    return 0;
}

int
snd_pcm_hw_params_set_rate_resample (void         *pcm,
                                     void         *params,
                                     unsigned int  resample)
{
    (void)pcm;
    (void)params;
    (void)resample;
    return 0;
}

int
snd_pcm_hw_params_set_rate_near (void         *pcm,
                                 void         *params,
                                 unsigned int *rate,
                                 int          *dir)
{
    (void)pcm;
    (void)params;
    (void)dir;
    /* each has one rate of its own */
    *rate = strcmp (stub.name, "stub_second") == 0 ? 48000 : 44100;
    return 0;
}

int
snd_pcm_hw_params_set_periods_near (void         *pcm,
                                    void         *params,
                                    unsigned int *periods,
                                    int          *dir)
{
    (void)pcm;
    (void)params;
    (void)dir;
    (void)periods;
    return 0;
}

int
snd_pcm_hw_params_set_buffer_size_near (void   *pcm,
                                        void   *params,
                                        gulong *size)
{
    (void)pcm;
    (void)params;
    stub.buffer_size = *size;
    return 0;
}

int
snd_pcm_hw_params (void *pcm,
                   void *params)
{
    (void)pcm;
    (void)params;
    return 0;
}

int
snd_pcm_sw_params_current (void *pcm,
                           void *params)
{
    (void)pcm;
    (void)params;
    return 0;
}

int
snd_pcm_sw_params_set_avail_min (void   *pcm,
                                 void   *params,
                                 gulong  value)
{
    (void)pcm;
    (void)params;
    (void)value;
    return 0;
}

int
snd_pcm_sw_params_get_boundary (const void *params,
                                gulong     *value)
{
    (void)params;
    *value = stub.buffer_size;
    return 0;
}

int
snd_pcm_sw_params_set_start_threshold (void   *pcm,
                                       void   *params,
                                       gulong  value)
{
    (void)pcm;
    (void)params;
    (void)value;
    return 0;
}

int
snd_pcm_sw_params_set_stop_threshold (void   *pcm,
                                      void   *params,
                                      gulong  value)
{
    (void)pcm;
    (void)params;
    (void)value;
    return 0;
}

int
snd_pcm_sw_params (void *pcm,
                   void *params)
{
    (void)pcm;
    (void)params;
    return 0;
}

/* no channel map: miniaudio uses its default */
void *
snd_pcm_get_chmap (void *pcm)
{
    (void)pcm;
    return NULL;
}

/* no list of devices: miniaudio then names the device itself */
/* Two outputs besides the default, as cards with a sound server have them. */
static const gchar *const outputs[][2] = {
    { "default", "Default output" },
    { "stub_first", "First output\nits second line" },
    { "stub_second", "Second output" }
};

int
snd_device_name_hint (int          card,
                      const char  *iface,
                      void      ***hints)
{
    guint i;

    (void)card;
    (void)iface;
    *hints = calloc (G_N_ELEMENTS (outputs) + 1, sizeof (void *));
    if (*hints == NULL)
        return -1;
    for (i = 0; i < G_N_ELEMENTS (outputs); i++)
        (*hints)[i] = (void *)outputs[i];
    return 0;
}

/* the caller frees it with free() */
char *
snd_device_name_get_hint (const void *hint,
                          const char *id)
{
    const gchar *const *output = hint;

    if (strcmp (id, "NAME") == 0)
        return strdup (output[0]);
    if (strcmp (id, "DESC") == 0)
        return strdup (output[1]);
    return strdup ("Output");
}

int
snd_device_name_free_hint (void **hints)
{
    free (hints);
    return 0;
}

int
snd_card_get_index (const char *name)
{
    (void)name;
    return -1;
}

int
snd_config_update_free_global (void)
{
    return 0;
}
