# SPDX-FileCopyrightText: 2026 shadPS4 Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later
SHADERS := copy fill reduce atomic pingpong spin
CC ?= cc
e3v_probe: e3v_probe.c e3v_tests.inc $(SHADERS:%=shaders/%.inc)
	$(CC) -O2 -g -Wall -Wextra -Wno-missing-field-initializers -o $@ e3v_probe.c -lvulkan
shaders/%.inc: shaders/%.comp shaders/common.glsl
	glslc --target-env=vulkan1.3 -O -mfmt=c -o $@ $<
clean:
	rm -f e3v_probe
