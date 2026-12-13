CXX      := /usr/bin/g++
CXXFLAGS := -std=c++20 -O2 -Wall -Wextra -Wpedantic
INCLUDES := -Isrc -isystem third_party/libretro/include

ROOT_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
CORE_SO  := $(ROOT_DIR)/third_party/libretro/lib/fceumm_libretro.so
TEST_ROM := $(ROOT_DIR)/assets/roms/test.nes
DEFS     := -DNES_DEFAULT_CORE_PATH=\"$(CORE_SO)\" -DNES_DEFAULT_ROM_PATH=\"$(TEST_ROM)\"

SRCS      := $(wildcard src/*.cpp)
HDRS      := $(wildcard src/*.hpp)
BUILD_DIR := build
TARGET    := $(BUILD_DIR)/nes_rollback

.PHONY: all clean compile_commands run

all: $(TARGET) compile_commands

$(BUILD_DIR):
	@mkdir -p $(BUILD_DIR)

$(TARGET): $(SRCS) $(HDRS) third_party/libretro/include/libretro.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $(DEFS) $(SRCS) -ldl -o $@

compile_commands: | $(BUILD_DIR)
	@python3 -c 'import json, pathlib, shlex; root = "$(ROOT_DIR)"; base = ["$(CXX)", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Isrc", "-isystem", "third_party/libretro/include", "-DNES_DEFAULT_CORE_PATH=\"$(CORE_SO)\"", "-DNES_DEFAULT_ROM_PATH=\"$(TEST_ROM)\""]; entries = [{"directory": root, "file": f"{root}/{s}", "arguments": base + ["-c", s]} for s in shlex.split("$(SRCS)")]; pathlib.Path("$(BUILD_DIR)/compile_commands.json").write_text(json.dumps(entries, indent=2) + "\n")'
	@echo "Generated $(BUILD_DIR)/compile_commands.json"

run: $(TARGET)
	./$(TARGET)

clean:
	rm -rf $(BUILD_DIR)
