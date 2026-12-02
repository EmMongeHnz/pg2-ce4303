# Job codec shared by the worker and the dispatcher: JOB_ASSIGN and JOB_RESULT messages <-> fusion objects.
#   make            # build into jobs/build
#   make SAN=1      # the same with AddressSanitizer and UndefinedBehaviorSanitizer (build-san/)
#   make clean
# Needs libzstd-dev (sudo apt install libzstd-dev).
CC ?= gcc
BUILD := build
CFLAGS := -std=gnu11 -Wall -Wextra -O2 -g -Isrc -I../net/src -I../fusion/src $(EXTRA_CFLAGS)
ifdef SAN
CFLAGS += -fsanitize=address,undefined -fno-omit-frame-pointer
BUILD := build-san
endif

all: $(BUILD)/libastrea-jobs.a

$(BUILD)/%.o: src/%.c $(wildcard src/*.h) $(wildcard ../net/src/*.h) $(wildcard ../fusion/src/*.h) | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/libastrea-jobs.a: $(BUILD)/job-codec.o
	ar rcs $@ $^

clean:
	rm -rf build build-san

.PHONY: all clean
