# astrea-host: the host service that keeps the host viewer and the hologram on the same camera, in C. It links the
# secure network library (../../net). camera-replay is a test tool that drives the camera logic from standard input.
#   make            # build into host/service/build
#   make SAN=1      # the same with AddressSanitizer and UndefinedBehaviorSanitizer (build-san/)
#   make clean
# Needs a C compiler, make and libssl-dev (sudo apt install build-essential libssl-dev).
CC ?= gcc
BUILD := build
LIB_BUILD := build
CFLAGS := -std=gnu11 -Wall -Wextra -O2 -g -pthread -Isrc -I../../net/src -I../../renderer/src -I../../driver/holo-io $(EXTRA_CFLAGS)
ifdef SAN
CFLAGS += -fsanitize=address,undefined -fno-omit-frame-pointer
BUILD := build-san
LIB_BUILD := build-san
LIB_FLAGS := SAN=1
endif
NET_LIB := ../../net/$(LIB_BUILD)/libastrea-net.a
LDLIBS := -lssl -lcrypto -lm -pthread

all: $(BUILD)/astrea-host $(BUILD)/camera-replay

$(BUILD)/%.o: src/%.c $(wildcard src/*.h) | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD):
	mkdir -p $(BUILD)

$(NET_LIB): $(wildcard ../../net/src/*.c ../../net/src/*.h)
	$(MAKE) -C ../../net $(LIB_FLAGS) $(LIB_BUILD)/libastrea-net.a

$(BUILD)/agent-models.o: ../../net/src/agent-models.c $(wildcard ../../net/src/*.h) | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/astrea-host: $(BUILD)/astrea-host.o $(BUILD)/camera-control.o $(BUILD)/viewer-link.o $(BUILD)/agent-models.o $(NET_LIB)
	$(CC) $(CFLAGS) $^ -o $@ $(LDLIBS)

$(BUILD)/camera-replay: $(BUILD)/camera-replay.o $(BUILD)/camera-control.o
	$(CC) $(CFLAGS) $^ -o $@ -lm

clean:
	rm -rf build build-san

.PHONY: all clean
