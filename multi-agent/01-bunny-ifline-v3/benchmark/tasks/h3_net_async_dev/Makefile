CC ?= cc
SDKROOT ?= /Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk
CPPFLAGS += -Iinclude
CFLAGS += -std=c11 -O1 -g -Wall -Werror -pthread -isysroot $(SDKROOT)
LDFLAGS += -pthread -isysroot $(SDKROOT)
SOURCES := $(wildcard src/*.c)
HEADERS := $(wildcard include/*.h)
BUILD_DIR := build

.PHONY: all test sanitize clean

all: $(BUILD_DIR)/smoke_test

$(BUILD_DIR):
	mkdir -p $@

$(BUILD_DIR)/smoke_test: tests/smoke_test.c $(SOURCES) $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/smoke_test.c $(SOURCES) $(LDFLAGS) -o $@

test: $(BUILD_DIR)/smoke_test
	./$(BUILD_DIR)/smoke_test

sanitize: | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -std=c11 -O1 -g -Wall -Werror -fsanitize=address,undefined -pthread -isysroot $(SDKROOT) tests/smoke_test.c $(SOURCES) -fsanitize=address,undefined -pthread -isysroot $(SDKROOT) -o $(BUILD_DIR)/smoke_asan
	./$(BUILD_DIR)/smoke_asan

clean:
	rm -rf $(BUILD_DIR)
