/* stub-alsa.h
 *
 * Copyright 2026 Zach Podbielniak
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Control of the stand-in ALSA library (stub-alsa.c).  The test looks
 * the functions up with dlsym(): it must load the library itself, before
 * miniaudio asks for libasound.so.2.
 */

#ifndef STUB_ALSA_H
#define STUB_ALSA_H

#include <poll.h>
#include <glib.h>

/* what the device does once it has accepted its writes */
typedef enum
{
    STUB_ALSA_STALLED,      /* never writable again, no error */
    STUB_ALSA_UNPLUGGED,    /* an error for ever, never writable */
    STUB_ALSA_PLAYING       /* takes everything, one write in a millisecond */
} StubAlsaBehaviour;

typedef void (*StubAlsaSetBehaviour) (gint behaviour,
                                      gint writes_allowed);
typedef gint (*StubAlsaGetCount)     (void);
typedef const gchar *(*StubAlsaGetName) (void);
typedef void (*StubAlsaGetHeard)     (gfloat *last);

void stub_alsa_set_behaviour (gint behaviour,
                              gint writes_allowed);
gint stub_alsa_get_writes    (void);
gint stub_alsa_get_opens     (void);
gint stub_alsa_get_closes    (void);
/* ALSA's name of the output that was opened last */
const gchar *stub_alsa_get_name (void);
/* waits for some more writes; the last frame of them, left and right */
void stub_alsa_get_heard     (gfloat *last);

/* the part of ALSA's interface that miniaudio calls for playback */
int snd_pcm_open (void **pcm, const char *name, int stream, int mode);
int snd_pcm_close (void *pcm);
long snd_pcm_writei (void *pcm, const void *buffer, gulong size);
int snd_pcm_poll_descriptors_count (void *pcm);
int snd_pcm_poll_descriptors (void *pcm,
                              struct pollfd *pfds,
                              unsigned int space);
int snd_pcm_poll_descriptors_revents (void *pcm,
                                      struct pollfd *pfds,
                                      unsigned int nfds,
                                      unsigned short *revents);
int snd_pcm_state (void *pcm);
int snd_pcm_prepare (void *pcm);
int snd_pcm_start (void *pcm);
int snd_pcm_drop (void *pcm);
int snd_pcm_recover (void *pcm, int err, int silent);
size_t snd_pcm_hw_params_sizeof (void);
size_t snd_pcm_sw_params_sizeof (void);
int snd_pcm_hw_params_any (void *pcm, void *params);
int snd_pcm_hw_params_set_access (void *pcm, void *params, int access);
int snd_pcm_hw_params_test_format (void *pcm, void *params, int format);
int snd_pcm_hw_params_set_format (void *pcm, void *params, int format);
int snd_pcm_hw_params_set_channels_near (void *pcm,
                                         void *params,
                                         unsigned int *channels);
int snd_pcm_hw_params_set_rate_resample (void *pcm,
                                         void *params,
                                         unsigned int resample);
int snd_pcm_hw_params_set_rate_near (void *pcm,
                                     void *params,
                                     unsigned int *rate,
                                     int *dir);
int snd_pcm_hw_params_set_periods_near (void *pcm,
                                        void *params,
                                        unsigned int *periods,
                                        int *dir);
int snd_pcm_hw_params_set_buffer_size_near (void *pcm,
                                            void *params,
                                            gulong *size);
int snd_pcm_hw_params (void *pcm, void *params);
int snd_pcm_sw_params_current (void *pcm, void *params);
int snd_pcm_sw_params_set_avail_min (void *pcm, void *params, gulong value);
int snd_pcm_sw_params_get_boundary (const void *params, gulong *value);
int snd_pcm_sw_params_set_start_threshold (void *pcm,
                                           void *params,
                                           gulong value);
int snd_pcm_sw_params_set_stop_threshold (void *pcm,
                                          void *params,
                                          gulong value);
int snd_pcm_sw_params (void *pcm, void *params);
void *snd_pcm_get_chmap (void *pcm);
int snd_device_name_hint (int card, const char *iface, void ***hints);
char *snd_device_name_get_hint (const void *hint, const char *id);
int snd_device_name_free_hint (void **hints);
int snd_card_get_index (const char *name);
int snd_config_update_free_global (void);

#endif /* STUB_ALSA_H */
