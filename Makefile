CXX      := /usr/bin/g++
CXXFLAGS := -std=c++20 -O2 -Wall -Wextra -Wpedantic
INCLUDES := -Isrc -isystem third_party/libretro/include

SDL2_CFLAGS := $(shell pkg-config --cflags sdl2 2>/dev/null)
SDL2_LIBS   := $(shell pkg-config --libs sdl2 2>/dev/null)

ROOT_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
CORE_SO  := $(ROOT_DIR)/third_party/libretro/lib/fceumm_libretro.so
ROMS_DIR := $(ROOT_DIR)/assets/roms
PLAY_ROM := $(ROMS_DIR)/super_mario.nes
DEFS     := -DNES_DEFAULT_CORE_PATH=\"$(CORE_SO)\" -DNES_PLAY_ROM_PATH=\"$(PLAY_ROM)\" -DNES_ROMS_DIR=\"$(ROMS_DIR)\"

CLIENT_SRCS := src/main.cpp \
               src/libretro_core.cpp \
               src/sdl_frontend.cpp \
               src/state_ring_buffer.cpp \
               src/udp_transport.cpp \
               src/lockstep_session.cpp \
               src/rollback_session.cpp
SERVER_SRCS := src/relay_server.cpp
HDRS        := $(wildcard src/*.hpp)

BUILD_DIR   := build
CLIENT_BIN  := $(BUILD_DIR)/nes_rollback
SERVER_BIN  := $(BUILD_DIR)/relay_server

.PHONY: all clean compile_commands run run-server test test-net bench

all: $(CLIENT_BIN) $(SERVER_BIN) compile_commands

$(BUILD_DIR):
	@mkdir -p $(BUILD_DIR)

$(CLIENT_BIN): $(CLIENT_SRCS) $(HDRS) third_party/libretro/include/libretro.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $(SDL2_CFLAGS) $(DEFS) $(CLIENT_SRCS) -ldl $(SDL2_LIBS) -o $@

$(SERVER_BIN): $(SERVER_SRCS) src/protocol.hpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -Isrc $(SERVER_SRCS) -o $@

compile_commands: | $(BUILD_DIR)
	@python3 -c 'import json, pathlib, shlex; root = "$(ROOT_DIR)"; c_base = ["$(CXX)", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Isrc", "-isystem", "third_party/libretro/include"] + shlex.split("$(SDL2_CFLAGS)") + ["-DNES_DEFAULT_CORE_PATH=\"$(CORE_SO)\"", "-DNES_PLAY_ROM_PATH=\"$(PLAY_ROM)\"", "-DNES_ROMS_DIR=\"$(ROMS_DIR)\""]; s_base = ["$(CXX)", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Isrc"]; entries = [{"directory": root, "file": f"{root}/{s}", "arguments": c_base + ["-c", s]} for s in shlex.split("$(CLIENT_SRCS)")] + [{"directory": root, "file": f"{root}/{s}", "arguments": s_base + ["-c", s]} for s in shlex.split("$(SERVER_SRCS)")]; pathlib.Path("$(BUILD_DIR)/compile_commands.json").write_text(json.dumps(entries, indent=2) + "\n")'
	@echo "Generated $(BUILD_DIR)/compile_commands.json"

run: $(CLIENT_BIN)
	./$(CLIENT_BIN) $(if $(GAME),--game $(GAME),)

run-server: $(SERVER_BIN)
	./$(SERVER_BIN)

test: $(CLIENT_BIN)
	./$(CLIENT_BIN) --self-test --game tank

# 自动化对比实验：同一局 90 坦克（240 帧），测 0ms 无丢包 vs 40ms/5% 丢包下 D=0 与 D=4 的锁步表现
test-net: $(CLIENT_BIN) $(SERVER_BIN)
	python3 scripts/test_lockstep.py

bench: $(CLIENT_BIN) $(SERVER_BIN)
	python3 scripts/bench_compare.py

clean:
	rm -rf $(BUILD_DIR)
