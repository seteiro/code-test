CC ?= clang
SDKROOT ?= /Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk
export SDKROOT
CPPFLAGS += -Iinclude -D_DARWIN_C_SOURCE
CFLAGS ?= -O2 -g
WARNFLAGS = -std=c11 -Wall -Wextra -Werror -pthread
LDFLAGS += -pthread

SOURCES := $(sort $(wildcard src/*.c))
OBJECTS := $(patsubst src/%.c,build/%.o,$(SOURCES))

.PHONY: all test clean sanitize abi-probe

all: build/libksync.a build/smoke_test

build:
	mkdir -p build

build/%.o: src/%.c | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNFLAGS) -c $< -o $@

build/libksync.a: $(OBJECTS)
	$(AR) rcs $@ $(OBJECTS)

build/smoke_test: tests/smoke_test.c build/libksync.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNFLAGS) tests/smoke_test.c build/libksync.a $(LDFLAGS) -o $@

build/abi_probe: tests/abi_probe.c build/libksync.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNFLAGS) tests/abi_probe.c build/libksync.a $(LDFLAGS) -o $@

test: build/smoke_test
	./build/smoke_test

abi-probe: build/abi_probe
	./build/abi_probe

sanitize:
	rm -rf build/asan
	mkdir -p build/asan
	$(CC) $(CPPFLAGS) -O1 -g $(WARNFLAGS) -fsanitize=address,undefined $(SOURCES) tests/smoke_test.c $(LDFLAGS) -o build/asan/smoke_test
	ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 ./build/asan/smoke_test

clean:
	rm -rf build
