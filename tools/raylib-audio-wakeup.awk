# raylib-audio-wakeup.awk - wake the audio device thread before joining it
#
# Copyright 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: awk -f raylib-audio-wakeup.awk miniaudio.h > corrected/miniaudio.h
#
# miniaudio's ma_device_uninit() marks the device uninitialized and joins
# its thread, but does not call the backend's onDeviceDataLoopWakeup().
# With ALSA that thread waits in poll() without a timeout, so when the
# sound device takes no more data the join, and CloseAudioDevice(), never
# return.  This adds the call, between the change of state and the join:
#
# - After the change of state the woken thread sees "uninitialized" and
#   ends.  Woken before it, the thread could go back to waiting.
# - ma_device_stop() is not the way: it waits for the thread to confirm
#   the stop, which miniaudio no longer does here because it can deadlock
#   when device and backend disagree (see the comment in the function).
#
# The awk program fails, and with it the build, unless it finds the one
# join it is meant for, or when that function already wakes the thread:
# after an update of raylib that fixes this, remove the correction
# (rules.mk, RAYLIB_AUDIO_FIXES) instead of adjusting it.

/^MA_API void ma_device_uninit\(ma_device\* pDevice\)/ { inside = 1 }

inside && /onDeviceDataLoopWakeup/ { already = 1 }

inside && /^ *ma_thread_wait\(&pDevice->thread\);/ {
	print "        /* graylib: the thread may be waiting for the sound device (tools/raylib-audio-wakeup.awk) */"
	print "        if (pDevice->pContext->callbacks.onDeviceDataLoopWakeup != NULL) {"
	print "            pDevice->pContext->callbacks.onDeviceDataLoopWakeup(pDevice);"
	print "        }"
	added++
}

inside && /^}/ { inside = 0 }

{ print }

END {
	if (already || added != 1) {
		print "raylib-audio-wakeup.awk: ma_device_uninit() is not as expected (" \
			(already ? "it wakes its thread already" : added + 0 " joins found") \
			"); see the comment in tools/raylib-audio-wakeup.awk" > "/dev/stderr"
		exit 1
	}
}
