CC ?= clang
SDKROOT ?= /Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk
CPPFLAGS += -Iinclude
CFLAGS += -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined
LDFLAGS += -fsanitize=address,undefined -pthread
SOURCES := $(wildcard src/*.c)
HEADERS := $(wildcard include/*.h)

.PHONY: all test clean
all: smoke_test

smoke_test: $(SOURCES) $(HEADERS) tests/smoke_test.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -isysroot $(SDKROOT) $(SOURCES) tests/smoke_test.c $(LDFLAGS) -o $@

test: smoke_test
	./smoke_test

clean:
	rm -f smoke_test
	rm -rf smoke_test.dSYM
