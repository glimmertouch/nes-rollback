// Lesson 01: 面向对象组合（LibretroCore + SdlFrontend）的可玩红白机前端
// 用法：./build/01_sdl2_frontend [rom.nes] [core.so] [--debug-audio]

#include "libretro_core.hpp"
#include "sdl_frontend.hpp"

#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>

#ifndef NES_DEFAULT_CORE_PATH
#define NES_DEFAULT_CORE_PATH "./third_party/libretro/lib/fceumm_libretro.so"
#endif

#ifndef NES_PLAY_ROM_PATH
#define NES_PLAY_ROM_PATH "./assets/roms/super_mario.nes"
#endif

namespace {

// 将平台无关的 PadState 转换成 Libretro 16-bit 手柄位图
uint16_t pack_joypad_mask(const SdlFrontend::PadState& pad) noexcept {
    uint16_t mask = 0;
    if (pad.up)     mask |= LibretroCore::kBtnUp;
    if (pad.down)   mask |= LibretroCore::kBtnDown;
    if (pad.left)   mask |= LibretroCore::kBtnLeft;
    if (pad.right)  mask |= LibretroCore::kBtnRight;
    if (pad.b)      mask |= LibretroCore::kBtnB;
    if (pad.a)      mask |= LibretroCore::kBtnA;
    if (pad.select) mask |= LibretroCore::kBtnSelect;
    if (pad.start)  mask |= LibretroCore::kBtnStart;
    return mask;
}

} // namespace

int main(int argc, char** argv) {
    std::string rom_path = NES_PLAY_ROM_PATH;
    std::string core_path = NES_DEFAULT_CORE_PATH;
    bool debug_audio = false;

    int positional = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--debug-audio") {
            debug_audio = true;
        } else if (positional == 0) {
            rom_path = std::string(arg);
            ++positional;
        } else if (positional == 1) {
            core_path = std::string(arg);
            ++positional;
        }
    }

    try {
        LibretroCore core(core_path);
        if (!core.load_game(rom_path)) {
            std::cerr << "Failed to load ROM: " << rom_path << "\n";
            return 1;
        }

        const auto av = core.av_info();
        std::cout << "=== Lesson 01: SDL2 NES Frontend ===\n"
                  << "ROM        : " << rom_path << "\n"
                  << "Video      : " << av.base_width << " x " << av.base_height
                  << " @ " << av.fps << " FPS\n"
                  << "Audio      : " << av.sample_rate << " Hz stereo S16\n"
                  << "Controls   : WASD/Arrows=D-Pad  J=B  K=A  Tab=Select  Enter=Start  Esc=Quit\n";

        SdlFrontend::Config sdl_cfg{};
        sdl_cfg.title = "NES Rollback - Lesson 01";
        sdl_cfg.width = av.base_width;
        sdl_cfg.height = av.base_height;
        sdl_cfg.scale = 3;
        sdl_cfg.audio_sample_rate = av.sample_rate;
        SdlFrontend frontend(sdl_cfg);

        using Clock = std::chrono::steady_clock;
        const auto base_period = std::chrono::duration_cast<Clock::duration>(
            std::chrono::duration<double>(1.0 / av.fps));
        const auto nudge = std::chrono::microseconds(500);
        auto next_frame = Clock::now();
        auto stat_start = next_frame;
        uint64_t frame_num = 0;

        SdlFrontend::PadState p1{};
        while (frontend.poll_input(p1)) {
            core.step(pack_joypad_mask(p1));

            const auto frame = core.latest_frame();
            frontend.present(frame.pixels, frame.width, frame.height);
            frontend.queue_audio(core.audio_samples());

            // 围绕 target_bytes 的窄死区（±20%）做 ±0.5ms 微调，在队列掉到 0 之前提前补齐
            auto step_period = base_period;
            if (frontend.has_audio()) {
                const uint32_t queued = frontend.queued_audio_bytes();
                const uint32_t target = frontend.target_audio_bytes();
                const uint32_t band = target / 5;
                if (queued > target + band) {
                    step_period += nudge;
                } else if (queued < target - band) {
                    step_period -= nudge;
                }
            }

            ++frame_num;
            if (debug_audio && (frame_num % 60 == 0)) {
                const auto now = Clock::now();
                const double sec = std::chrono::duration<double>(now - stat_start).count();
                std::cout << "[audio] fps=" << (60.0 / sec)
                          << " queued=" << frontend.queued_audio_bytes()
                          << " target=" << frontend.target_audio_bytes() << "\n";
                stat_start = now;
            }

            next_frame += step_period;
            const auto now = Clock::now();
            if (next_frame > now) {
                std::this_thread::sleep_until(next_frame);
            } else if (now - next_frame > base_period * 4) {
                // 防止拖动窗口或挂起后补帧暴走
                next_frame = now;
            }
        }
    } catch (const std::exception& ex) {
        std::cerr << "[ERROR] " << ex.what() << "\n";
        return 1;
    }

    return 0;
}
