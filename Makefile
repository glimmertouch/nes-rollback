CXX      := /usr/bin/g++
CXXFLAGS := -std=c++20 -O2 -Wall -Wextra -Wpedantic
INCLUDES := -Isrc -isystem third_party/libretro/include

SDL2_CFLAGS := $(shell pkg-config --cflags sdl2 2>/dev/null)
SDL2_LIBS   := $(shell pkg-config --libs sdl2 2>/dev/null)

ROOT_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
CORE_SO  := $(ROOT_DIR)/third_party/libretro/lib/fceumm_libretro.so
PLAY_ROM := $(ROOT_DIR)/assets/roms/super_mario.nes
DEFS     := -DNES_DEFAULT_CORE_PATH=\"$(CORE_SO)\" -DNES_PLAY_ROM_PATH=\"$(PLAY_ROM)\"

SRCS      := $(wildcard src/*.cpp)
HDRS      := $(wildcard src/*.hpp)
BUILD_DIR := build
TARGET    := $(BUILD_DIR)/nes_rollback

.PHONY: all clean compile_commands run test

all: $(TARGET) compile_commands

$(BUILD_DIR):
	@mkdir -p $(BUILD_DIR)

$(TARGET): $(SRCS) $(HDRS) third_party/libretro/include/libretro.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $(SDL2_CFLAGS) $(DEFS) $(SRCS) -ldl $(SDL2_LIBS) -o $@

compile_commands: | $(BUILD_DIR)
	@python3 -c 'import json, pathlib, shlex; root = "$(ROOT_DIR)"; base = ["$(CXX)", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Isrc", "-isystem", "third_party/libretro/include"] + shlex.split("$(SDL2_CFLAGS)") + ["-DNES_DEFAULT_CORE_PATH=\"$(CORE_SO)\"", "-DNES_PLAY_ROM_PATH=\"$(PLAY_ROM)\""]; entries = [{"directory": root, "file": f"{root}/{s}", "arguments": base + ["-c", s]} for s in shlex.split("$(SRCS)")]; pathlib.Path("$(BUILD_DIR)/compile_commands.json").write_text(json.dumps(entries, indent=2) + "\n")'
	@echo "Generated $(BUILD_DIR)/compile_commands.json"

run: $(TARGET)
	./$(TARGET)

test: $(TARGET)
	./$(TARGET) --self-test

clean:
	rm -rf $(BUILD_DIR)
