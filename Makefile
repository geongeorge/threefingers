APP_NAME   = threefingers
SRC        = threefingers/main.c
OUTPUT_DIR = ./dist
BIN        = $(OUTPUT_DIR)/$(APP_NAME)

CC         = clang
ARCHS     ?= -arch arm64 -arch x86_64
MIN_MACOS  = 13.0

CFLAGS     = -std=c11 -Os -flto -Wall -Wextra -Werror \
             -fvisibility=hidden -fdata-sections -ffunction-sections \
             -mmacosx-version-min=$(MIN_MACOS) $(ARCHS)
LDFLAGS    = -Wl,-dead_strip \
             -framework CoreFoundation \
             -framework CoreGraphics \
             -framework ApplicationServices \
             -framework IOKit

.PHONY: all build native package install clean

all: build

build:
	@echo "🔨 Building universal $(APP_NAME) (arm64 + x86_64)..."
	@mkdir -p $(OUTPUT_DIR)
	$(CC) $(CFLAGS) $(SRC) -o $(BIN) $(LDFLAGS)
	strip -x $(BIN)
	@echo "✅ Built $(BIN) ($$(stat -f%z $(BIN)) bytes)"

native:
	@echo "🔨 Building native $(APP_NAME)..."
	@mkdir -p $(OUTPUT_DIR)
	$(CC) -std=c11 -Os -flto -Wall -Wextra -Werror \
	      -fvisibility=hidden -fdata-sections -ffunction-sections \
	      -mmacosx-version-min=$(MIN_MACOS) \
	      $(SRC) -o $(BIN) $(LDFLAGS)
	strip -x $(BIN)
	@echo "✅ Built $(BIN) ($$(stat -f%z $(BIN)) bytes)"

package: build
	@echo "✅ Standalone universal binary is ready in $(OUTPUT_DIR)/$(APP_NAME)"

install: build
	install -d /usr/local/bin
	install -m 0755 $(BIN) /usr/local/bin/$(APP_NAME)
	@echo "✅ Installed to /usr/local/bin/$(APP_NAME)"

clean:
	rm -rf $(OUTPUT_DIR) ./dist-brew
