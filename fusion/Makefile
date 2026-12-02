# Fusion core in C: the static library used by the workers and the single-node program astrea-fuse.
#   make            # build into fusion/build
#   make SAN=1      # the same with AddressSanitizer and UndefinedBehaviorSanitizer (build-san/)
#   make clean
# -ffp-contract=off keeps the floating point results identical on x86-64 and aarch64; never add -ffast-math.
CC ?= gcc
BUILD := build
CFLAGS := -std=gnu11 -Wall -Wextra -O2 -g -ffp-contract=off -Isrc
ifdef SAN
CFLAGS += -fsanitize=address,undefined -fno-omit-frame-pointer
BUILD := build-san
endif
LDLIBS := -lm

LIB_SOURCES := src/tsdf.c src/preprocess.c src/view-io.c src/fusion-cli.c
LIB_OBJECTS := $(patsubst src/%.c,$(BUILD)/%.o,$(LIB_SOURCES))

all: $(BUILD)/libastrea-fusion.a $(BUILD)/astrea-fuse

$(BUILD)/%.o: src/%.c $(wildcard src/*.h) | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/libastrea-fusion.a: $(LIB_OBJECTS)
	ar rcs $@ $^

$(BUILD)/astrea-fuse: $(BUILD)/astrea-fuse.o $(BUILD)/libastrea-fusion.a
	$(CC) $(CFLAGS) $^ -o $@ $(LDLIBS)

clean:
	rm -rf build build-san

.PHONY: all clean
