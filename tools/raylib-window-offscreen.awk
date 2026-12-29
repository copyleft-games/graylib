# raylib-window-offscreen.awk - GLFW's platform without a window system
#
# Copyright 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: awk -f raylib-window-offscreen.awk rglfw.c > corrected/rglfw.c
#        awk -f raylib-window-offscreen.awk null_window.c > corrected/null_window.c
#
# GLFW can work without a window system (its Null platform) and take its context
# from EGL, which draws on the graphics chip through the render node.  raylib
# leaves that platform out and answers for it with a function that says no.
# On Linux this puts the real one in its place, for grl_window_set_offscreen().
# The functions that GLFW's other platforms have under the same names are
# renamed, as raylib does for Wayland beside X11.
#
# And the platform's native context is OSMesa, which Mesa no longer has: what
# raylib asks for (the native one) is taken from EGL instead.
#
# Nothing else changes: the platform is only used when it is asked for by name.
# The program fails, and with it the build, unless it finds each place once.

FNR == 1 { window = FILENAME ~ /null_window\.c$/ }

!window && /^GLFWbool _glfwConnectNull\(int platformID, _GLFWplatform\* platform\)$/ {
	split ("createNativeWindow acquireMonitor releaseMonitor createKeyTables translateKey", names, " ")
	print "#if defined(__linux__) /* graylib: tools/raylib-window-offscreen.awk */"
	for (i = 1; i <= 5; i++)
		print "    #define " names[i] " " names[i] "Null"
	print "    #include \"external/glfw/src/null_init.c\""
	print "    #include \"external/glfw/src/null_monitor.c\""
	print "    #include \"null_window.c\""
	print "    #include \"external/glfw/src/null_joystick.c\""
	for (i = 1; i <= 5; i++)
		print "    #undef " names[i]
	print "#else"
	inside = 1
	found++
}

window && /if \(ctxconfig->source == GLFW_NATIVE_CONTEXT_API \|\|$/ && !/else/ {
	sub(/ctxconfig->source == GLFW_NATIVE_CONTEXT_API \|\|/, "/* graylib */")
	native++
}

window && /else if \(ctxconfig->source == GLFW_EGL_CONTEXT_API\)$/ {
	sub(/\(ctxconfig->source == GLFW_EGL_CONTEXT_API\)/, \
	    "(ctxconfig->source == GLFW_EGL_CONTEXT_API || ctxconfig->source == GLFW_NATIVE_CONTEXT_API)")
	egl++
}

{ print }

inside && /^}/ {
	print "#endif"
	inside = 0
	closed++
}

END {
	if (window ? (native != 1 || egl != 1) : (found != 1 || closed != 1)) {
		print "raylib-window-offscreen.awk: GLFW's Null platform is not as expected in " FILENAME \
			"; see the comment in tools/raylib-window-offscreen.awk" > "/dev/stderr"
		exit 1
	}
}
