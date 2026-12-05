# VitalGuard - build for QNX Neutrino 8.0 with the QNX SDP 8.0 toolchain (qcc).
# Copyright (c) 2026 Sagar Rana. SPDX-License-Identifier: MIT
#
#   source ~/qnx800/qnxsdp-env.sh      # sets QNX_HOST / QNX_TARGET / PATH
#   make                               # x86_64 target (QEMU)  -> build/x86_64/bin
#   make ARCH=aarch64le                # Raspberry Pi 4/5      -> build/aarch64le/bin
#   make host-test                     # portable core tests with host gcc (no QNX needed)
#   make deploy TARGET_IP=<ip>         # copy to the target and (re)start it

ARCH    ?= x86_64
SLOG2   ?= 1

ifeq ($(ARCH),x86_64)
  QCC_VARIANT := gcc_ntox86_64
else ifeq ($(ARCH),aarch64le)
  QCC_VARIANT := gcc_ntoaarch64le
else
  $(error ARCH must be x86_64 or aarch64le)
endif

CC      := qcc -V$(QCC_VARIANT)
CFLAGS  := -O2 -g -Wall -Wextra -Wno-unused-parameter -std=gnu11 \
           -Isrc/core -Isrc/qnx
LDLIBS  := -lm
ifeq ($(SLOG2),1)
  CFLAGS += -DVG_SLOG2
  LDLIBS += -lslog2
endif

OUT     := build/$(ARCH)
BIN     := $(OUT)/bin
OBJ     := $(OUT)/obj

CORE_SRC   := src/core/vg_core.c src/core/vg_plant_model.c src/core/vg_util.c
COMMON_SRC := src/qnx/vg_common.c src/qnx/vg_text.c
LIB_OBJS   := $(patsubst src/%.c,$(OBJ)/%.o,$(CORE_SRC) $(COMMON_SRC))

PROGS := vg_sup vg_ctrl vg_plant vg_pumpd vgctl vgmon vg_hog
TARGETS := $(addprefix $(BIN)/,$(PROGS))

.PHONY: all clean host-test deploy check-qcc

all: check-qcc $(TARGETS)
	@echo "Built for QNX 8.0 $(ARCH): $(BIN)"
	@file $(TARGETS) 2>/dev/null || true

check-qcc:
	@command -v qcc >/dev/null 2>&1 || { \
	  echo "qcc not found: run 'source <sdp>/qnxsdp-env.sh' first (QNX SDP 8.0)"; exit 1; }

$(OBJ)/%.o: src/%.c $(wildcard src/core/*.h src/qnx/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BIN)/vg_hog: $(OBJ)/qnx/vg_hog.o
	@mkdir -p $(BIN)
	$(CC) -o $@ $^ -lm

$(BIN)/%: $(OBJ)/qnx/%.o $(LIB_OBJS)
	@mkdir -p $(BIN)
	$(CC) -o $@ $^ $(LDLIBS)

# ---- host-side verification of the portable core (Linux/macOS gcc/clang) ----
HOST_CC ?= gcc
host-test:
	@mkdir -p build/host
	$(HOST_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Isrc/core -Isrc/qnx \
	  tests/test_core.c tests/test_text.c src/core/*.c src/qnx/vg_text.c -lm -o build/host/test_core
	./build/host/test_core

# ---- deployment (see scripts/deploy.sh) ----------------------------------------
TARGET_IP ?= 172.31.1.105
deploy: all
	scripts/deploy.sh $(TARGET_IP) $(ARCH)

clean:
	rm -rf build
