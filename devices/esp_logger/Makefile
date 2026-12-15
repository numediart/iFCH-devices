SHELL := /bin/bash
IDF_ACTIVATE := ./env.sh
IDF_PY := python "$$IDF_PATH/tools/idf.py"
IDF_CMD := source "$(IDF_ACTIVATE)" && $(IDF_PY)
FIRMWARE_VERSION := $(shell sed -n 's/^#define VERSION "iFCH-logger v\([^"]*\)"/\1/p' main/globals.h)
.DEFAULT_GOAL := help
.PHONY: clean build firmware flash help

clean:
	$(IDF_CMD) fullclean

build:
	$(IDF_CMD) build

firmware: build
	@test -f build/iFCH_logger.bin || { echo "Application firmware image not found"; exit 1; }
	@test -n "$(FIRMWARE_VERSION)" || { echo "Firmware version not found in main/globals.h"; exit 1; }
	@cp build/iFCH_logger.bin build/iFCH_logger_v$(FIRMWARE_VERSION).bin
	@echo "Application firmware: build/iFCH_logger_v$(FIRMWARE_VERSION).bin"

flash:
	$(IDF_CMD) build flash

help:
	@echo "Usage:"
	@echo "  make help        # Show this help message"
	@echo "  make build       # Build the binary"
	@echo "  make firmware    # Build the application .bin for the desktop updater"
	@echo "  make flash       # Build and flash the device"
	@echo "  make clean       # Clean build directory"