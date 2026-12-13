// Lesson 00: 极简 Libretro 前端与确定性回滚验证（零图形依赖，仅链 -ldl）
// 默认读取 CMake 注入的 fceumm_libretro.so 与 assets/roms/test.nes，也可通过命令行覆盖：
//   ./build/00_hello_libretro [core.so] [rom.nes]

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <iostream>
#include <vector>

#include "libretro.h"

#ifndef NES_DEFAULT_CORE_PATH
#define NES_DEFAULT_CORE_PATH "./third_party/libretro/lib/fceumm_libretro.so"
#endif

#ifndef NES_DEFAULT_ROM_PATH
#define NES_DEFAULT_ROM_PATH "./assets/roms/test.nes"
#endif

namespace {

// 模拟两个玩家的 8-bit 手柄按键状态（后续联机时改为从网络输入队列注入）
uint16_t g_joypad_mask[2] = {0, 0};

// 回调统计与最近一帧 XRGB8888 像素缓冲
unsigned g_frame_count = 0;
unsigned g_last_w = 0;
unsigned g_last_h = 0;
std::vector<uint32_t> g_last_pixels;

// ---- 回调 1：环境协商（像素格式与位图输入能力） ----
bool my_environment(unsigned cmd, void* data) {
    if (cmd == RETRO_ENVIRONMENT_SET_PIXEL_FORMAT) {
        const auto fmt = *static_cast<const enum retro_pixel_format*>(data);
        return fmt == RETRO_PIXEL_FORMAT_XRGB8888;
    }
    if (cmd == RETRO_ENVIRONMENT_GET_INPUT_BITMASKS) {
        return true;
    }
    return false;
}

// ---- 回调 2：视频输出（每跑完 1 帧，核心将 256x240 像素指针交给我们） ----
void my_video_refresh(const void* data, unsigned width, unsigned height, size_t pitch) {
    ++g_frame_count;
    if (!data) return;
    g_last_w = width;
    g_last_h = height;
    g_last_pixels.resize(static_cast<size_t>(width) * height);
    const auto* src = static_cast<const uint8_t*>(data);
    for (unsigned y = 0; y < height; ++y) {
        std::memcpy(&g_last_pixels[static_cast<size_t>(y) * width],
                    src + static_cast<size_t>(y) * pitch,
                    static_cast<size_t>(width) * sizeof(uint32_t));
    }
}

// ---- 回调 3：音频输出（第 0 关暂不播放） ----
size_t my_audio_batch(const int16_t* /*data*/, size_t frames) {
    return frames;
}

// ---- 回调 4：手柄输入轮询与读取 ----
void my_input_poll() {}

int16_t my_input_state(unsigned port, unsigned device, unsigned /*index*/, unsigned id) {
    if (port >= 2 || device != RETRO_DEVICE_JOYPAD) return 0;
    if (id == RETRO_DEVICE_ID_JOYPAD_MASK) {
        return static_cast<int16_t>(g_joypad_mask[port]);
    }
    return (g_joypad_mask[port] & (1u << id)) ? 1 : 0;
}

template <typename Fn>
Fn load_sym(void* handle, const char* name) {
    void* sym = dlsym(handle, name);
    if (!sym) {
        std::cerr << "dlsym failed for " << name << ": " << dlerror() << "\n";
        std::exit(1);
    }
    // POSIX dlsym 返回 void*，用 memcpy 转函数指针避免 -Wpedantic 告警
    Fn fn{};
    static_assert(sizeof(Fn) == sizeof(void*));
    std::memcpy(&fn, &sym, sizeof(Fn));
    return fn;
}

} // namespace

int main(int argc, char** argv) {
    const char* core_path = (argc > 1) ? argv[1] : NES_DEFAULT_CORE_PATH;
    const char* rom_path  = (argc > 2) ? argv[2] : NES_DEFAULT_ROM_PATH;

    // 第 1 步：dlopen 加载黑盒 .so，并按名解析导出函数
    void* handle = dlopen(core_path, RTLD_LAZY);
    if (!handle) {
        std::cerr << "dlopen failed (" << core_path << "): " << dlerror() << "\n";
        return 1;
    }

    auto retro_init              = load_sym<void(*)()>(handle, "retro_init");
    auto retro_deinit            = load_sym<void(*)()>(handle, "retro_deinit");
    auto retro_set_environment   = load_sym<void(*)(retro_environment_t)>(handle, "retro_set_environment");
    auto retro_set_video_refresh = load_sym<void(*)(retro_video_refresh_t)>(handle, "retro_set_video_refresh");
    auto retro_set_audio_batch   = load_sym<void(*)(retro_audio_sample_batch_t)>(handle, "retro_set_audio_sample_batch");
    auto retro_set_input_poll    = load_sym<void(*)(retro_input_poll_t)>(handle, "retro_set_input_poll");
    auto retro_set_input_state   = load_sym<void(*)(retro_input_state_t)>(handle, "retro_set_input_state");
    auto retro_set_port_device   = load_sym<void(*)(unsigned, unsigned)>(handle, "retro_set_controller_port_device");
    auto retro_load_game         = load_sym<bool(*)(const retro_game_info*)>(handle, "retro_load_game");
    auto retro_unload_game       = load_sym<void(*)()>(handle, "retro_unload_game");
    auto retro_run               = load_sym<void(*)()>(handle, "retro_run");
    auto retro_serialize_size    = load_sym<size_t(*)()>(handle, "retro_serialize_size");
    auto retro_serialize         = load_sym<bool(*)(void*, size_t)>(handle, "retro_serialize");
    auto retro_unserialize       = load_sym<bool(*)(const void*, size_t)>(handle, "retro_unserialize");

    // 第 2 步：注册 5 个回调插槽（必须在 retro_init 之前）
    retro_set_environment(my_environment);
    retro_set_video_refresh(my_video_refresh);
    retro_set_audio_batch(my_audio_batch);
    retro_set_input_poll(my_input_poll);
    retro_set_input_state(my_input_state);

    // 第 3 步：主板通电初始化
    retro_init();

    // 第 4 步：读入 .nes 卡带字节并插入主板
    std::ifstream rom_file(rom_path, std::ios::binary | std::ios::ate);
    if (!rom_file) {
        std::cerr << "Cannot open ROM: " << rom_path << "\n";
        dlclose(handle);
        return 1;
    }
    std::vector<char> rom_bytes(static_cast<size_t>(rom_file.tellg()));
    rom_file.seekg(0);
    rom_file.read(rom_bytes.data(), static_cast<std::streamsize>(rom_bytes.size()));

    retro_game_info game{};
    game.path = rom_path;
    game.data = rom_bytes.data();
    game.size = rom_bytes.size();
    if (!retro_load_game(&game)) {
        std::cerr << "retro_load_game failed!\n";
        dlclose(handle);
        return 1;
    }
    retro_set_port_device(0, RETRO_DEVICE_JOYPAD);
    retro_set_port_device(1, RETRO_DEVICE_JOYPAD);

    // 第 5 步：进入主循环先预热 60 帧，再测快照与回滚确定性
    for (int i = 0; i < 60; ++i) {
        retro_run();
    }

    const size_t state_sz = retro_serialize_size();
    std::vector<uint8_t> snap_base(state_sz);
    std::vector<uint8_t> snap_run_a(state_sz);
    std::vector<uint8_t> snap_run_b(state_sz);
    std::vector<uint8_t> snap_wrong_p2(state_sz);

    const auto t0 = std::chrono::steady_clock::now();
    retro_serialize(snap_base.data(), state_sz);
    const auto t1 = std::chrono::steady_clock::now();

    auto run_100_frames = [&](uint16_t p1_btn, uint16_t p2_btn) {
        const auto s0 = std::chrono::steady_clock::now();
        for (int f = 0; f < 100; ++f) {
            g_joypad_mask[0] = (f % 3 == 0) ? p1_btn : 0;
            g_joypad_mask[1] = (f % 5 == 0) ? p2_btn : 0;
            retro_run();
        }
        const auto s1 = std::chrono::steady_clock::now();
        return std::chrono::duration<double, std::micro>(s1 - s0).count() / 100.0;
    };

    const uint16_t kBtnA = 1u << RETRO_DEVICE_ID_JOYPAD_A;
    const uint16_t kBtnB = 1u << RETRO_DEVICE_ID_JOYPAD_B;

    const double avg_frame_us = run_100_frames(kBtnA, kBtnB);
    retro_serialize(snap_run_a.data(), state_sz);

    // 第 6 步：验证“时光倒流回滚”——先喂错 P2 按键确认状态变化，再倒回重演验证逐字节一致
    const auto u0 = std::chrono::steady_clock::now();
    retro_unserialize(snap_base.data(), state_sz);
    const auto u1 = std::chrono::steady_clock::now();

    run_100_frames(kBtnA, 0);
    retro_serialize(snap_wrong_p2.data(), state_sz);

    retro_unserialize(snap_base.data(), state_sz);
    run_100_frames(kBtnA, kBtnB);
    retro_serialize(snap_run_b.data(), state_sz);

    const bool exact_match = (snap_run_a == snap_run_b);
    const bool p2_mutated  = (snap_run_a != snap_wrong_p2);

    std::cout << "=== Lesson 00: Minimal Libretro Frontend ===\n"
              << "Core             : " << core_path << "\n"
              << "ROM              : " << rom_path << "\n"
              << "Video frame      : " << g_last_w << " x " << g_last_h
              << " (callbacks: " << g_frame_count << ")\n"
              << "SaveState size   : " << state_sz << " bytes ("
              << (static_cast<double>(state_sz) / 1024.0) << " KB)\n"
              << "Avg retro_run()  : " << avg_frame_us << " us/frame\n"
              << "serialize() cost : "
              << std::chrono::duration<double, std::micro>(t1 - t0).count() << " us\n"
              << "unserialize()    : "
              << std::chrono::duration<double, std::micro>(u1 - u0).count() << " us\n"
              << "P2 input mutates state?   : " << (p2_mutated ? "YES" : "NO") << "\n"
              << "Rollback 100-frame exact? : " << (exact_match ? "PASS (byte-for-byte identical)" : "FAIL") << "\n";

    // 第 7 步：卸载卡带、清理并关闭 .so
    retro_unload_game();
    retro_deinit();
    dlclose(handle);
    return (exact_match && p2_mutated) ? 0 : 1;
}
