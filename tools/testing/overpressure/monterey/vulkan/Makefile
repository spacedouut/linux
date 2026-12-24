# SPDX-License-Identifier: GPL-2.0-only

CC ?= cc
SHADER_COMPILER ?= glslangValidator
OUT_DIR ?= $(abspath ../../../../../../out/vulkan/draw)
CFLAGS ?= -O2 -Wall -Wextra -Werror -std=c11
CPPFLAGS ?=
LDFLAGS ?=
LDLIBS ?= -lvulkan

PROGRAM := $(OUT_DIR)/vulkan-draw-test
VERT_SPV := $(OUT_DIR)/fullscreen.vert.spv
FRAG_SPV := $(OUT_DIR)/pattern.frag.spv

.PHONY: all host-selftest clean

all: $(PROGRAM) $(VERT_SPV) $(FRAG_SPV)

$(OUT_DIR):
	mkdir -p "$@"

$(PROGRAM): draw.c | $(OUT_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o "$@" "$<" $(LDLIBS)

$(VERT_SPV): fullscreen.vert | $(OUT_DIR)
	$(SHADER_COMPILER) -V --target-env vulkan1.0 -S vert -o "$@" "$<"

$(FRAG_SPV): pattern.frag | $(OUT_DIR)
	$(SHADER_COMPILER) -V --target-env vulkan1.0 -S frag -o "$@" "$<"

host-selftest: all
	"$(PROGRAM)" --host-selftest --repeat "$(VERT_SPV)" "$(FRAG_SPV)"
	"$(PROGRAM)" --host-selftest "$(VERT_SPV)" "$(FRAG_SPV)"

clean:
	rm -f "$(PROGRAM)" "$(VERT_SPV)" "$(FRAG_SPV)"
