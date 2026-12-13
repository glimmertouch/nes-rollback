// Lesson 02: 零堆分配环形快照池 + 按住 R 键实时 60 FPS 时光倒流
// 用法：
//   ./build/02_rewind_ring_buffer [rom.nes] [core.so]
//   ./build/02_rewind_ring_buffer --self-test [rom.nes] [core.so]

#include "libretro_core.hpp"
#include "sdl_frontend.hpp"
#include "state_ring_buffer.hpp"

#include <chrono>
#include <cstdint>
#include <exception>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifndef NES_DEFAULT_CORE_PATH
#define NES_DEFAULT_CORE_PATH "./third_party/libretro/lib/fceumm_libretro.so"
#endif

#ifndef NES_PLAY_ROM_PATH
#define NES_PLAY_ROM_PATH "./assets/roms/super_mario.nes"
#endif

namespace {

constexpr size_t kHistoryFrames = 300; // 300 帧 @ 60 FPS = 5 秒倒带历史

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

std::string format_hex(uint32_t value) {
    std::ostringstream oss;
    oss << "0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0') << value;
    return oss.str();
}

// 封装固定帧率节拍器 + 音频水位微调 + 长时间卡顿防补帧暴走
class FramePacer {
public:
    struct AudioWaterline {
        bool enabled = false;
        uint32_t queued_bytes = 0;
        uint32_t target_bytes = 0;
    };

    explicit FramePacer(double fps)
        : base_period_(std::chrono::duration_cast<Clock::duration>(
              std::chrono::duration<double>(1.0 / fps))),
          next_deadline_(Clock::now()) {}

    void wait_next_frame(AudioWaterline audio) {
        auto period = base_period_;
        if (audio.enabled) {
            const uint32_t band = audio.target_bytes / 5;
            if (audio.queued_bytes > audio.target_bytes + band) {
                period += kAudioNudge;
            } else if (audio.queued_bytes < audio.target_bytes - band) {
                period -= kAudioNudge;
            }
        }

        next_deadline_ += period;
        const auto now = Clock::now();
        if (next_deadline_ > now) {
            std::this_thread::sleep_until(next_deadline_);
        } else if (now - next_deadline_ > base_period_ * 4) {
            // 若因拖动窗口或系统卡顿落后超过 4 帧，放弃拼命补帧，直接把闹钟对齐到现在
            next_deadline_ = now;
        }
    }

private:
    using Clock = std::chrono::steady_clock;
    static constexpr auto kAudioNudge = std::chrono::microseconds(500);

    Clock::duration base_period_;
    Clock::time_point next_deadline_;
};

// 封装窗口标题限频刷新（状态切换时立即刷新，其余每 15 轮刷新一次）
class TitleHud {
public:
    explicit TitleHud(double fps) : fps_(fps) {}

    void update(SdlFrontend& frontend, bool rewinding, uint64_t frame_id, size_t history_frames) {
        const bool mode_changed = (rewinding != last_rewinding_);
        if (!mode_changed && (ticks_ % kRefreshInterval != 0)) {
            ++ticks_;
            return;
        }
        last_rewinding_ = rewinding;
        ++ticks_;

        std::ostringstream oss;
        if (rewinding) {
            oss << "[REWIND] ";
        }
        const double sec = (fps_ > 1.0) ? (static_cast<double>(history_frames) / fps_) : 0.0;
        oss << "NES Rollback - Lesson 02 | Frame " << frame_id
            << " | History " << std::fixed << std::setprecision(1) << sec << "s";
        frontend.set_title(oss.str());
    }

private:
    static constexpr uint64_t kRefreshInterval = 15;

    double fps_ = 60.0;
    uint64_t ticks_ = 0;
    bool last_rewinding_ = false;
};

// 无窗口确定性自测：验证环形覆盖 (>300帧)、倒带恢复逐字节哈希一致与未来时间线截断
int run_self_test(LibretroCore& core) {
    const size_t state_sz = core.serialize_size();
    StateRingBuffer ring({.capacity = kHistoryFrames, .state_size = state_sz});

    uint64_t current_frame = 0;
    constexpr uint64_t kTotalFrames = 380; // 超过 300 帧容量，触发环形覆盖
    for (uint64_t f = 0; f < kTotalFrames; ++f) {
        const uint16_t p1 = (f == 60) ? LibretroCore::kBtnStart
                          : ((f > 90 && (f % 4 == 0)) ? LibretroCore::kBtnRight : 0);
        auto dst = ring.acquire_write_slot(current_frame);
        if (!core.save_state(dst)) {
            std::cerr << "[FAIL] save_state failed at frame " << current_frame << "\n";
            return 1;
        }
        ring.commit_write(current_frame, {.p1 = p1, .p2 = 0});
        core.step(p1);
        ++current_frame;
    }

    if (ring.contains(0) || ring.contains(79) || !ring.contains(80) || !ring.contains(379)) {
        std::cerr << "[FAIL] ring wrap-around boundary mismatch\n";
        return 1;
    }

    const auto slot_200 = ring.get(200);
    const auto slot_300 = ring.get(300);
    if (!slot_200 || !slot_300) {
        std::cerr << "[FAIL] missing frame 200 or 300\n";
        return 1;
    }
    if (!core.load_state(slot_200->state)) {
        std::cerr << "[FAIL] load_state(200) failed\n";
        return 1;
    }
    for (uint64_t f = 200; f < 300; ++f) {
        const auto s = ring.get(f);
        if (!s) {
            std::cerr << "[FAIL] missing frame " << f << " during replay\n";
            return 1;
        }
        core.step(s->input.p1, s->input.p2);
    }
    std::vector<uint8_t> replayed_300(state_sz);
    core.save_state(replayed_300);
    const uint32_t replayed_hash = StateRingBuffer::fnv1a_32(replayed_300);
    if (replayed_hash != slot_300->hash) {
        std::cerr << "[FAIL] replay hash mismatch: got " << format_hex(replayed_hash)
                  << " expected " << format_hex(slot_300->hash) << "\n";
        return 1;
    }

    ring.truncate_after(200);
    if (!ring.contains(200) || ring.contains(201) || ring.contains(379)) {
        std::cerr << "[FAIL] truncate_after(200) failed\n";
        return 1;
    }

    std::cout << "=== Lesson 02 Self-Test PASS ===\n"
              << "Pool bytes       : " << ring.total_pool_bytes() << " bytes ("
              << ring.capacity() << " slots x " << ring.slot_stride() << "B aligned)\n"
              << "Wrap-around      : frame 0..79 evicted, 80..379 valid\n"
              << "Replay 200->300  : PASS (hash " << format_hex(replayed_hash) << " exact match)\n"
              << "Truncate >200    : PASS (valid_count=" << ring.valid_count() << ")\n";
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    std::string rom_path = NES_PLAY_ROM_PATH;
    std::string core_path = NES_DEFAULT_CORE_PATH;
    bool self_test = false;
    bool no_audio = false;

    int positional = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--self-test") {
            self_test = true;
        } else if (arg == "--no-audio") {
            no_audio = true;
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

        if (self_test) {
            return run_self_test(core);
        }

        const auto av = core.av_info();
        StateRingBuffer ring({.capacity = kHistoryFrames, .state_size = core.serialize_size()});

        std::cout << "=== Lesson 02: Rewind Ring Buffer ===\n"
                  << "ROM        : " << rom_path << "\n"
                  << "Video      : " << av.base_width << " x " << av.base_height
                  << " @ " << av.fps << " FPS\n"
                  << "StatePool  : " << ring.capacity() << " slots x " << ring.slot_stride()
                  << " B (aligned 64B, total "
                  << (static_cast<double>(ring.total_pool_bytes()) / (1024.0 * 1024.0)) << " MB)\n"
                  << "Controls   : WASD/Arrows=D-Pad  J=B  K=A  Tab=Select  Enter=Start  Hold R=Rewind  Esc=Quit\n";

        SdlFrontend frontend({
            .title = "NES Rollback - Lesson 02",
            .width = av.base_width,
            .height = av.base_height,
            .scale = 3,
            .audio_sample_rate = no_audio ? 0.0 : av.sample_rate,
        });

        FramePacer pacer(av.fps);
        TitleHud hud(av.fps);

        // 逻辑帧号：每轮循环开始时，core 精确处于准备运行 current_frame 之前的状态
        uint64_t current_frame = 0;
        bool was_rewinding = false;

        SdlFrontend::PadState p1{};
        while (frontend.poll_input(p1)) {
            if (p1.rewind) {
                if (!was_rewinding) {
                    frontend.clear_audio();
                    was_rewinding = true;
                }
                if (current_frame > 0 && ring.contains(current_frame - 1)) {
                    --current_frame;
                    if (const auto slot = ring.get(current_frame)) {
                        core.load_state(slot->state);
                        core.step(slot->input.p1, slot->input.p2); // 静默跑 1 帧只为刷新画面
                        const auto frame = core.latest_frame();
                        frontend.present(frame.pixels, frame.width, frame.height);
                        core.load_state(slot->state);              // 拨回帧首，维持循环不变量
                    }
                }
            } else {
                if (was_rewinding) {
                    was_rewinding = false;
                    const auto slot = ring.get(current_frame);
                    ring.truncate_after(current_frame);
                    std::cout << "[rewind] Resumed at frame " << current_frame
                              << " (state hash=" << format_hex(slot ? slot->hash : 0) << ")\n";
                }

                const uint16_t p1_mask = pack_joypad_mask(p1);
                auto write_buf = ring.acquire_write_slot(current_frame);
                if (core.save_state(write_buf)) {
                    ring.commit_write(current_frame, {.p1 = p1_mask, .p2 = 0});
                }

                core.step(p1_mask);
                const auto frame = core.latest_frame();
                frontend.present(frame.pixels, frame.width, frame.height);
                frontend.queue_audio(core.audio_samples());
                ++current_frame;
            }

            hud.update(frontend, was_rewinding, current_frame, ring.valid_count());
            pacer.wait_next_frame({
                .enabled = !was_rewinding && frontend.has_audio(),
                .queued_bytes = frontend.queued_audio_bytes(),
                .target_bytes = frontend.target_audio_bytes(),
            });
        }
    } catch (const std::exception& ex) {
        std::cerr << "[ERROR] " << ex.what() << "\n";
        return 1;
    }

    return 0;
}
