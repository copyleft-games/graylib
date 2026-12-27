# raylib-audio-pulse.awk - PulseAudio lookups that find nothing
#
# Copyright 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: awk -f raylib-audio-pulse.awk miniaudio.h > corrected/miniaudio.h
#
# libpulse answers a lookup that failed with no info and a negative end of
# list.  miniaudio's ma_context_get_device_info_sink_callback__pulse() reads
# through that NULL and crashes; PipeWire's server answers so under load, and
# every server does when the output that was asked for has just been unplugged.
# And ma_context_get_sink_info__pulse() leaves its result unset then.  This
# makes the first return and the second begin with zeros, so the device fails to
# open and the caller can take another.
#
# The program fails, and with it the build, unless it finds each place once.

/^static void ma_context_get_device_info_sink_callback__pulse\(.*\)$/ { callback = 1 }
/^static ma_result ma_context_get_sink_info__pulse\(.*\)$/ { lookup = 1 }

callback && /if \(endOfList > 0\) \{/ {
	sub(/endOfList > 0/, "endOfList != 0 || pInfo == NULL")
	checked++
}

{ print }

lookup && /ma_pa_operation\* pOP;/ {
	print "    MA_ZERO_OBJECT(pSinkInfo); /* graylib: tools/raylib-audio-pulse.awk */"
	zeroed++
}

/^}/ { callback = 0; lookup = 0 }

END {
	if (checked != 1 || zeroed != 1) {
		print "raylib-audio-pulse.awk: miniaudio's PulseAudio lookups are not as expected (" \
			checked + 0 " and " zeroed + 0 "); see the comment in tools/raylib-audio-pulse.awk" > "/dev/stderr"
		exit 1
	}
}
