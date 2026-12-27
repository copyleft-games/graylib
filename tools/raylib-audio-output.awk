# raylib-audio-output.awk - let raylib open another output than the default
#
# Copyright 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: awk -f raylib-audio-output.awk raudio.c > corrected/raudio.c
#
# InitAudioDevice() opens the default output at the output's own rate.  This
# hands both choices to tools/raylib-audio-output.inc, which is included in
# front of it: the output that was asked for by name, and the rate of the first
# output that was opened (every sound that is loaded was converted to it).
#
# The program fails, and with it the build, unless it finds each place once.

/^\/\/ Initialize audio device$/ {
	print "#include \"raylib-audio-output.inc\"   // graylib: tools/raylib-audio-output.awk"
	print ""
	included++
}

/^void InitAudioDevice\(void\)$/ { inside = 1 }

inside && /config\.playback\.pDeviceID = NULL;/ {
	sub(/NULL;/, "grl_raudio_find_output(\\&AUDIO.System.context);")
	chosen++
}

inside && /config\.sampleRate = AUDIO_DEVICE_SAMPLE_RATE;/ {
	sub(/AUDIO_DEVICE_SAMPLE_RATE;/, "grl_raudio_rate;")
	rated++
}

{ print }

inside && /AUDIO\.System\.isReady = true;/ {
	print "    grl_raudio_rate = AUDIO.System.device.sampleRate;"
	kept++
}

/^}/ { inside = 0 }

END {
	if (included != 1 || chosen != 1 || rated != 1 || kept != 1) {
		print "raylib-audio-output.awk: InitAudioDevice() is not as expected (" \
			included + 0 ", " chosen + 0 ", " rated + 0 ", " kept + 0 "); see the comment in tools/raylib-audio-output.awk" > "/dev/stderr"
		exit 1
	}
}
