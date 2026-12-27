/* raylib-audio-output.inc - part of graylib's copy of raylib's raudio.c
 *
 * Copyright 2026 Zach Podbielniak
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The outputs miniaudio knows, and the one InitAudioDevice() opens.  Called by
 * src/audio/grl-audio-device.c only, on the thread that opens and closes the
 * device.  See raylib-audio-output.awk.
 */

void grl_raudio_set_output(const char *name);
int grl_raudio_get_output(char *name, int size);
int grl_raudio_is_wanted(void);
void grl_raudio_list_outputs(void (*each)(const char *name, void *data), void *data);

/* the output that is wanted, "" for the default */
static char grl_raudio_wanted[MA_MAX_DEVICE_NAME_LENGTH + 1] = "";
/* what InitAudioDevice() asks for: 0, the output's own, the first time */
static ma_uint32 grl_raudio_rate = AUDIO_DEVICE_SAMPLE_RATE;
static int grl_raudio_found = 0;
/* its name: ma_device_get_name() does not know that of a card that is in use */
static char grl_raudio_name[MA_MAX_DEVICE_NAME_LENGTH + 1] = "";

/* NULL, the default, when none is wanted or it is not there. */
static ma_device_id *grl_raudio_find_output(ma_context *context)
{
    static ma_device_id found;
    ma_device_info *outputs = NULL;
    ma_uint32 count = 0;
    ma_uint32 i;

    grl_raudio_found = 0;
    if (grl_raudio_wanted[0] == '\0') return NULL;
    if (ma_context_get_devices(context, &outputs, &count, NULL, NULL) != MA_SUCCESS) return NULL;
    for (i = 0; i < count; i++)
    {
        if (strcmp(outputs[i].name, grl_raudio_wanted) == 0)
        {
            found = outputs[i].id;
            grl_raudio_found = 1;
            memcpy(grl_raudio_name, outputs[i].name, sizeof(grl_raudio_name));
            return &found;
        }
    }
    return NULL;
}

/* The next InitAudioDevice() opens it; NULL or "" for the default. */
void grl_raudio_set_output(const char *name)
{
    grl_raudio_wanted[0] = '\0';
    if (name != NULL) strncat(grl_raudio_wanted, name, MA_MAX_DEVICE_NAME_LENGTH);
}

/* The name of the one that is open; 0 when there is none. */
int grl_raudio_get_output(char *name, int size)
{
    if (!AUDIO.System.isReady || size <= 0) return 0;
    if (grl_raudio_found)
    {
        name[0] = '\0';
        strncat(name, grl_raudio_name, (size_t)size - 1);
        return 1;
    }
    return ma_device_get_name(&AUDIO.System.device, ma_device_type_playback, name, (size_t)size, NULL) == MA_SUCCESS;
}

/* Whether the one that is open is the one that was wanted. */
int grl_raudio_is_wanted(void)
{
    return AUDIO.System.isReady && grl_raudio_found;
}

/* Uses a connection of its own, so the device can be open or not. */
void grl_raudio_list_outputs(void (*each)(const char *name, void *data), void *data)
{
    ma_context_config config = ma_context_config_init();
    ma_context context;
    ma_device_info *outputs = NULL;
    ma_uint32 count = 0;
    ma_uint32 i;

    if (ma_context_init(NULL, 0, &config, &context) != MA_SUCCESS) return;
    if (ma_context_get_devices(&context, &outputs, &count, NULL, NULL) == MA_SUCCESS)
        for (i = 0; i < count; i++) each(outputs[i].name, data);
    ma_context_uninit(&context);
}
