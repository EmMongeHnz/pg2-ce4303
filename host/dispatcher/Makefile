# astrea-dispatch: the coordinator side of the distributed fusion, in C. It links the secure network library (../../net),
# the fusion core (../../fusion) and the job codec (../../jobs).
#   make            # build into host/dispatcher/build
#   make SAN=1      # the same with AddressSanitizer and UndefinedBehaviorSanitizer (build-san/)
#   make clean
# Needs a C compiler, make, libssl-dev and libzstd-dev (sudo apt install build-essential libssl-dev libzstd-dev).
CC ?= gcc
BUILD := build
LIB_BUILD := build
CFLAGS := -std=gnu11 -Wall -Wextra -O2 -g -pthread -Isrc -I../../net/src -I../../fusion/src -I../../jobs/src $(EXTRA_CFLAGS)
ifdef SAN
CFLAGS += -fsanitize=address,undefined -fno-omit-frame-pointer
BUILD := build-san
LIB_BUILD := build-san
LIB_FLAGS := SAN=1
endif
NET_LIB := ../../net/$(LIB_BUILD)/libastrea-net.a
FUSION_LIB := ../../fusion/$(LIB_BUILD)/libastrea-fusion.a
JOBS_LIB := ../../jobs/$(LIB_BUILD)/libastrea-jobs.a
ZSTD_LIBS ?= -lzstd
LDLIBS := -lssl -lcrypto $(ZSTD_LIBS) -lm -pthread

all: $(BUILD)/astrea-dispatch

$(BUILD)/%.o: src/%.c $(wildcard src/*.h) | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD):
	mkdir -p $(BUILD)

$(NET_LIB): $(wildcard ../../net/src/*.c ../../net/src/*.h)
	$(MAKE) -C ../../net $(LIB_FLAGS) $(LIB_BUILD)/libastrea-net.a

$(FUSION_LIB): $(wildcard ../../fusion/src/*.c ../../fusion/src/*.h)
	$(MAKE) -C ../../fusion $(LIB_FLAGS) $(LIB_BUILD)/libastrea-fusion.a

$(JOBS_LIB): $(wildcard ../../jobs/src/*.c ../../jobs/src/*.h) $(wildcard ../../net/src/*.h ../../fusion/src/*.h)
	$(MAKE) -C ../../jobs $(LIB_FLAGS) $(LIB_BUILD)/libastrea-jobs.a

$(BUILD)/astrea-dispatch: $(BUILD)/astrea-dispatch.o $(JOBS_LIB) $(NET_LIB) $(FUSION_LIB)
	$(CC) $(CFLAGS) $^ -o $@ $(LDLIBS)

clean:
	rm -rf build build-san

.PHONY: all clean
