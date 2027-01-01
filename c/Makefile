# SPDX-License-Identifier: MIT
#
# C prototype of the OpenNetSound audio engine.
#
#   make test    build and run the host tests of the real-time core
#   make engine  build the Linux program ons-engine-c (ALSA, sockets, threads)
#   make bench   build bench_core, the cost of each stage of the core (run it on the target)
#   make m4      compile the real-time core for the Cortex-M4 (arm-none-eabi-gcc)
#   make clean

CC      ?= cc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -Wall -Wextra -Wshadow -Wconversion -Wno-sign-conversion -Icore
LDLIBS  += -lm
BUILD   ?= build
# Platform code: sockets and time counters, conversion warnings are noise there
PLATFORM_CFLAGS = $(filter-out -Wconversion -Wno-sign-conversion,$(CFLAGS))

CORE_SRC := core/rtp.c core/jitter_buffer.c core/asrc.c core/matrix.c core/engine.c
CORE_HDR := $(wildcard core/*.h)

M4_CC     ?= arm-none-eabi-gcc
M4_CFLAGS := -std=c11 -O2 -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard \
             -ffreestanding -fsingle-precision-constant -Wall -Wextra -Wdouble-promotion -Icore

.PHONY: all test engine bench m4 clean

all: test engine

$(BUILD)/ons-engine-c: linux/main.c $(CORE_SRC) $(CORE_HDR)
	@mkdir -p $(BUILD)
	$(CC) $(PLATFORM_CFLAGS) $(LDFLAGS) -o $@ linux/main.c $(CORE_SRC) -lasound -lpthread $(LDLIBS)

engine: $(BUILD)/ons-engine-c

$(BUILD)/bench_core: bench/bench_core.c $(CORE_SRC) $(CORE_HDR)
	@mkdir -p $(BUILD)
	$(CC) $(PLATFORM_CFLAGS) $(LDFLAGS) -o $@ bench/bench_core.c $(CORE_SRC) $(LDLIBS)

bench: $(BUILD)/bench_core

$(BUILD)/test_core: tests/test_core.c $(CORE_SRC) $(CORE_HDR)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -D_DEFAULT_SOURCE -o $@ tests/test_core.c $(CORE_SRC) $(LDLIBS)

test: $(BUILD)/test_core
	$(BUILD)/test_core

m4: $(CORE_SRC) $(CORE_HDR)
	@mkdir -p $(BUILD)/m4
	for f in $(CORE_SRC); do \
		$(M4_CC) $(M4_CFLAGS) -c $$f -o $(BUILD)/m4/$$(basename $$f .c).o || exit 1; \
	done
	arm-none-eabi-size $(BUILD)/m4/*.o

clean:
	rm -rf $(BUILD)
