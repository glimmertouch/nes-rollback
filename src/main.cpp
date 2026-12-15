// Lesson 03: 三模式红白机客户端（solo 单人 / local2p 同机双人 / net 双端 UDP 严格锁步）
// 用法示例：
//   ./build/nes_rollback --game mario                             # 单人模式（默认，含 R 键倒带）
//   ./build/nes_rollback --game tank --mode local2p               # 同机双人模式（含 R 键倒带）
//   ./build/nes_rollback --game tank --server 127.0.0.1:9000 --room 1001 --delay-frames 2
//   ./build/nes_rollback --self-test --game tank                  # 单机环形池自测

#include "libretro_core.hpp"
#include "lockstep_session.hpp"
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

#ifndef NES_ROMS_DIR
#define NES_ROMS_DIR "./assets/roms"
#endif

namespace {

constexpr size_t kHistoryFrames = 300; // 300 帧 @ 60 FPS = 5 秒倒带历史
constexpr uint32_t kHashCheckInterval = 60;

enum class AppMode {
    kSolo,
    kLocal2P,
    kNetLockstep,
};

struct CliOptions {
    AppMode mode = AppMode::kSolo;
    std::string rom_path = NES_PLAY_ROM_PATH;
    std::string core_path = NES_DEFAULT_CORE_PATH;
    std::string server_ip = "127.0.0.1";
    uint16_t server_port = 9000;
    uint32_t room_id = 1001;
    uint32_t delay_frames = 2;
    uint32_t headless_frames = 0; // >0 时以无窗口脚本输入模式运行联机压测
    bool self_test = false;
    bool enable_audio = false; // WSLg 声卡易抖动，默认静音，传 --audio 按需开启
    bool debug_log = false;    // --debug：联机时每秒输出一行 FPS / 卡帧 / 哈希状态
};

uint64_t steady_now_ms() noexcept {
    using Clock = std::chrono::steady_clock;
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count());
}

std::string resolve_game_rom(std::string_view spec) {
    const std::string dir = NES_ROMS_DIR;
    if (spec == "tank" || spec == "battle_city") {
        return dir + "/battle_city.nes";
    }
    if (spec == "mario" || spec == "super_mario") {
        return dir + "/super_mario.nes";
    }
    if (spec == "test") {
        return dir + "/test.nes";
    }
    return std::string(spec);
}

bool parse_host_port(std::string_view text, std::string& ip_out, uint16_t& port_out) {
    const size_t colon = text.rfind(':');
    if (colon == std::string_view::npos) {
        ip_out = std::string(text);
        return true;
    }
    ip_out = std::string(text.substr(0, colon));
    const std::string port_str(text.substr(colon + 1));
    if (port_str.empty()) {
        return false;
    }
    const unsigned long p = std::stoul(port_str);
    if (p == 0 || p > 65535) {
        return false;
    }
    port_out = static_cast<uint16_t>(p);
    return true;
}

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

    void reset() noexcept { next_deadline_ = Clock::now(); }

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
            next_deadline_ = now;
        }
    }

private:
    using Clock = std::chrono::steady_clock;
    static constexpr auto kAudioNudge = std::chrono::microseconds(500);

    Clock::duration base_period_;
    Clock::time_point next_deadline_;
};

// 单机 / 本地双人标题栏 HUD
class LocalTitleHud {
public:
    explicit LocalTitleHud(double fps, std::string mode_tag)
        : fps_(fps), mode_tag_(std::move(mode_tag)) {}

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
        oss << "NES [" << mode_tag_ << "] | Frame " << frame_id
            << " | History " << std::fixed << std::setprecision(1) << sec << "s";
        frontend.set_title(oss.str());
    }

private:
    static constexpr uint64_t kRefreshInterval = 15;
    double fps_ = 60.0;
    std::string mode_tag_;
    uint64_t ticks_ = 0;
    bool last_rewinding_ = false;
};

// 联机锁步标题栏 HUD
class NetTitleHud {
public:
    void update(SdlFrontend& frontend, const LockstepSession& session, uint32_t frame_id) {
        if (ticks_ % kRefreshInterval != 0) {
            ++ticks_;
            return;
        }
        ++ticks_;

        std::ostringstream oss;
        if (!session.is_started()) {
            oss << "NES [NET] Room " << session.room_id()
                << (session.is_waiting() ? " | Waiting for opponent..." : " | Connecting...");
        } else {
            const auto st = session.stats();
            oss << "NES [P" << (session.local_slot() + 1)
                << " | Room " << session.room_id()
                << " | D=" << session.input_delay() << "] Frame " << frame_id
                << " | Stalls " << st.stall_ticks
                << " | " << (st.desync_count == 0 ? "Sync OK" : "DESYNC!");
        }
        frontend.set_title(oss.str());
    }

private:
    static constexpr uint64_t kRefreshInterval = 15;
    uint64_t ticks_ = 0;
};

// 单机无窗口环形池自测（保留 Lesson 02 回归验证）
int run_self_test(LibretroCore& core) {
    const size_t state_sz = core.serialize_size();
    StateRingBuffer ring({.capacity = kHistoryFrames, .state_size = state_sz});

    uint64_t current_frame = 0;
    constexpr uint64_t kTotalFrames = 380;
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
    if (!slot_200 || !slot_300 || !core.load_state(slot_200->state)) {
        std::cerr << "[FAIL] state reload failed\n";
        return 1;
    }
    for (uint64_t f = 200; f < 300; ++f) {
        const auto s = ring.get(f);
        if (!s) {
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

    std::cout << "=== RingBuffer Self-Test PASS ===\n"
              << "Pool bytes       : " << ring.total_pool_bytes() << " bytes ("
              << ring.capacity() << " slots x " << ring.slot_stride() << "B aligned)\n"
              << "Replay 200->300  : PASS (hash " << format_hex(replayed_hash) << " exact match)\n"
              << "Truncate >200    : PASS (valid_count=" << ring.valid_count() << ")\n";
    return 0;
}

int run_local_mode(LibretroCore& core, const CliOptions& opt) {
    const auto av = core.av_info();
    StateRingBuffer ring({.capacity = kHistoryFrames, .state_size = core.serialize_size()});
    const bool is_local_2p = (opt.mode == AppMode::kLocal2P);

    std::cout << "=== NES Rollback (" << (is_local_2p ? "Local 2P" : "Solo") << " + Rewind) ===\n"
              << "ROM        : " << opt.rom_path << "\n"
              << "Video      : " << av.base_width << " x " << av.base_height
              << " @ " << av.fps << " FPS\n";
    if (is_local_2p) {
        std::cout << "1P Controls: WASD=D-Pad  J=B  K=A  Tab=Select  Enter=Start\n"
                  << "2P Controls: Arrows=D-Pad  N/KP1=B  M/KP2=A  RShift=Select  Space=Start\n";
    } else {
        std::cout << "1P Controls: WASD/Arrows=D-Pad  J=B  K=A  Tab=Select  Enter=Start\n";
    }
    std::cout << "System     : Hold R=Rewind  Esc=Quit\n";

    SdlFrontend frontend({
        .title = is_local_2p ? "NES [Local 2P]" : "NES [Solo]",
        .width = av.base_width,
        .height = av.base_height,
        .scale = 3,
        .audio_sample_rate = opt.enable_audio ? av.sample_rate : 0.0,
        .key_mode = is_local_2p ? SdlFrontend::KeyMode::kLocal2P : SdlFrontend::KeyMode::kSolo,
    });

    FramePacer pacer(av.fps);
    LocalTitleHud hud(av.fps, is_local_2p ? "Local 2P" : "Solo");

    uint64_t current_frame = 0;
    bool was_rewinding = false;

    SdlFrontend::InputFrame input{};
    while (frontend.poll_input(input)) {
        if (input.rewind) {
            if (!was_rewinding) {
                frontend.clear_audio();
                was_rewinding = true;
            }
            if (current_frame > 0 && ring.contains(current_frame - 1)) {
                --current_frame;
                if (const auto slot = ring.get(current_frame)) {
                    core.load_state(slot->state);
                    core.step(slot->input.p1, slot->input.p2);
                    const auto frame = core.latest_frame();
                    frontend.present(frame.pixels, frame.width, frame.height);
                    core.load_state(slot->state);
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

            const uint16_t p1_mask = pack_joypad_mask(input.p1);
            const uint16_t p2_mask = is_local_2p ? pack_joypad_mask(input.p2) : 0;
            auto write_buf = ring.acquire_write_slot(current_frame);
            if (core.save_state(write_buf)) {
                ring.commit_write(current_frame, {.p1 = p1_mask, .p2 = p2_mask});
            }

            core.step(p1_mask, p2_mask);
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
    return 0;
}

int run_netplay_headless(LibretroCore& core, const CliOptions& opt) {
    const auto av = core.av_info();
    LockstepSession session({
        .server_ip = opt.server_ip,
        .server_port = opt.server_port,
        .room_id = opt.room_id,
        .client_id = 0,
        .input_delay = opt.delay_frames,
    });

    std::vector<uint8_t> hash_buf(core.serialize_size());
    FramePacer pacer(av.fps);

    // 1) 等待开局握手（最多 10 秒）
    const uint64_t wait_start_ms = steady_now_ms();
    while (!session.is_started()) {
        const uint64_t now = steady_now_ms();
        session.poll_network(now);
        if (now - wait_start_ms > 10'000) {
            std::cerr << "[FAIL] Handshake timeout waiting for opponent\n";
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    pacer.reset();
    const uint64_t play_start_ms = steady_now_ms();
    uint64_t last_progress_ms = play_start_ms;
    uint32_t current_frame = 0;

    while (current_frame < opt.headless_frames) {
        const uint64_t now = steady_now_ms();
        session.poll_network(now);

        // 确定性伪随机机器人输入：随机巡逻，且仅在朝上推进时开火（绝不会打爆底部自家老鹰）
        uint16_t scripted_mask = 0;
        if (session.local_slot() == 0) {
            if (current_frame == 40) scripted_mask = LibretroCore::kBtnSelect;
            else if (current_frame == 60) scripted_mask = LibretroCore::kBtnStart;
            else if (current_frame > 90 && (current_frame % 4 == 0)) scripted_mask = LibretroCore::kBtnUp | LibretroCore::kBtnA;
        } else if (current_frame > 90) {
            // 每 40 帧切换一次伪随机方向：偏向向上/向右走位，绝不朝左或朝下开火掏老家
            const uint32_t bucket = current_frame / 40;
            const uint32_t h = (bucket * 2654435761u) >> 29; // 0..7
            if (h <= 3) {
                scripted_mask = LibretroCore::kBtnUp;
                if (current_frame % 12 == 0) {
                    scripted_mask |= LibretroCore::kBtnB;
                }
            } else if (h <= 5) {
                scripted_mask = LibretroCore::kBtnRight;
            } else {
                scripted_mask = LibretroCore::kBtnLeft; // 朝左移动时不开火，防止误伤老家
            }
        }
        session.submit_local_input(current_frame, scripted_mask, now);

        const auto pair = session.try_acquire_frame(current_frame, now);
        if (!pair) {
            if (now - last_progress_ms > 10'000) {
                std::cerr << "[FAIL] Netplay stalled for >10s at frame " << current_frame << "\n";
                return 1;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }

        last_progress_ms = now;
        core.step(pair->p1_mask, pair->p2_mask);
        ++current_frame;

        if (current_frame % kHashCheckInterval == 0 && core.save_state(hash_buf)) {
            session.report_state_hash(current_frame, StateRingBuffer::fnv1a_32(hash_buf));
        }
        pacer.wait_next_frame({});
    }
    const uint64_t play_end_ms = steady_now_ms();

    // 收尾等待 120ms，确保最后一帧 HASH_CHECK 到达并比对完成
    for (int i = 0; i < 24; ++i) {
        session.poll_network(steady_now_ms());
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    uint32_t final_hash = 0;
    if (core.save_state(hash_buf)) {
        final_hash = StateRingBuffer::fnv1a_32(hash_buf);
    }

    const double elapsed_sec =
        std::max(0.001, static_cast<double>(play_end_ms - play_start_ms) / 1000.0);
    const auto st = session.stats();
    std::cout << "[headless P" << (session.local_slot() + 1) << "] frames=" << current_frame
              << " delay=" << opt.delay_frames
              << " eff_fps=" << std::fixed << std::setprecision(1) << (current_frame / elapsed_sec)
              << " stalls=" << st.stall_ticks
              << " resends=" << st.resends
              << " hash_ok=" << st.hash_ok
              << " desync=" << st.desync_count
              << " final_hash=" << format_hex(final_hash) << "\n";
    return (st.desync_count == 0) ? 0 : 1;
}

int run_netplay_gui(LibretroCore& core, const CliOptions& opt) {
    const auto av = core.av_info();
    LockstepSession session({
        .server_ip = opt.server_ip,
        .server_port = opt.server_port,
        .room_id = opt.room_id,
        .client_id = 0,
        .input_delay = opt.delay_frames,
    });

    std::cout << "=== Lesson 03: UDP Lockstep Client ===\n"
              << "ROM        : " << opt.rom_path << "\n"
              << "Server     : " << opt.server_ip << ":" << opt.server_port
              << "  Room=" << opt.room_id << "  InputDelay=" << opt.delay_frames << " frames\n"
              << "Controls   : WASD/Arrows=D-Pad  J=B  K=A  Tab=Select  Enter=Start  Esc=Quit\n";

    SdlFrontend frontend({
        .title = "NES [NET] Connecting...",
        .width = av.base_width,
        .height = av.base_height,
        .scale = 3,
        .audio_sample_rate = opt.enable_audio ? av.sample_rate : 0.0,
        .key_mode = SdlFrontend::KeyMode::kSolo,
    });

    std::vector<uint8_t> hash_buf(core.serialize_size());
    FramePacer pacer(av.fps);
    NetTitleHud hud;

    uint32_t current_frame = 0;
    uint32_t last_log_frame = 0;
    uint64_t last_log_ms = steady_now_ms();
    uint64_t last_log_stalls = 0;
    bool was_started = false;
    SdlFrontend::InputFrame input{};

    auto maybe_log_debug = [&](uint64_t now_ms) {
        if (!opt.debug_log || !was_started || now_ms - last_log_ms < 1000) {
            return;
        }
        const double sec = static_cast<double>(now_ms - last_log_ms) / 1000.0;
        const auto st = session.stats();
        const double fps = static_cast<double>(current_frame - last_log_frame) / sec;
        const uint64_t delta_stalls = st.stall_ticks - last_log_stalls;
        std::cout << "[debug P" << (session.local_slot() + 1) << "] frame=" << current_frame
                  << " fps=" << std::fixed << std::setprecision(1) << fps
                  << " stalls=" << delta_stalls;
        if (st.last_checked_frame > 0) {
            if (st.last_check_ok) {
                std::cout << " hash@" << st.last_checked_frame << "="
                          << format_hex(st.last_local_hash) << " (OK)";
            } else {
                std::cout << " DESYNC@" << st.last_checked_frame
                          << " local=" << format_hex(st.last_local_hash)
                          << " remote=" << format_hex(st.last_remote_hash);
            }
        }
        std::cout << "\n";
        last_log_ms = now_ms;
        last_log_frame = current_frame;
        last_log_stalls = st.stall_ticks;
    };

    while (frontend.poll_input(input)) {
        const uint64_t now_ms = steady_now_ms();
        session.poll_network(now_ms);

        if (!session.is_started()) {
            hud.update(frontend, session, current_frame);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        if (!was_started) {
            was_started = true;
            last_log_ms = now_ms;
            pacer.reset();
        }

        // 1) 提交本端键盘输入（预订到 current_frame + delay_frames）并打包最近 8 帧发送
        session.submit_local_input(current_frame, pack_joypad_mask(input.p1), now_ms);

        // 2) 非阻塞检查对端 current_frame 输入是否到齐：未到则冻屏等待（窗口不假死，50ms 自动重发）
        const auto pair = session.try_acquire_frame(current_frame, now_ms);
        if (!pair) {
            hud.update(frontend, session, current_frame);
            maybe_log_debug(now_ms);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }

        // 3) 凑齐双方完整输入，严格推进 1 帧并渲染
        core.step(pair->p1_mask, pair->p2_mask);
        const auto frame = core.latest_frame();
        frontend.present(frame.pixels, frame.width, frame.height);
        frontend.queue_audio(core.audio_samples());
        ++current_frame;

        // 4) 每 60 帧（1 秒）核对一次 FNV-1a 状态指纹检测 Desync
        if (current_frame % kHashCheckInterval == 0 && core.save_state(hash_buf)) {
            session.report_state_hash(current_frame, StateRingBuffer::fnv1a_32(hash_buf));
        }

        hud.update(frontend, session, current_frame);
        maybe_log_debug(now_ms);
        pacer.wait_next_frame({
            .enabled = frontend.has_audio(),
            .queued_bytes = frontend.queued_audio_bytes(),
            .target_bytes = frontend.target_audio_bytes(),
        });
    }

    const auto st = session.stats();
    std::cout << "[net] Session ended at frame=" << current_frame
              << " stalls=" << st.stall_ticks
              << " resends=" << st.resends
              << " hash_ok=" << st.hash_ok
              << " desync=" << st.desync_count << "\n";
    return 0;
}

void print_usage() {
    std::cout << "Usage: nes_rollback [options]\n"
              << "  --game <mario|tank|test|path.nes>  Select ROM (default: super_mario.nes)\n"
              << "  --mode <solo|local2p|net>          Play mode (default: solo; auto net if --server set)\n"
              << "  --server <ip:port>                 Relay server address (enables netplay)\n"
              << "  --room <id>                        Room ID for netplay (default: 1001)\n"
              << "  --delay-frames <D>                 Lockstep input delay frames (default: 2)\n"
              << "  --debug                            Print 1Hz FPS, stalls, and state hash in netplay\n"
              << "  --audio                            Enable SDL audio output (muted by default)\n"
              << "  --self-test                        Run offline ring-buffer self-test\n"
              << "  --headless-frames <N>              Run N netplay frames without SDL window\n";
}

} // namespace

int main(int argc, char** argv) {
    CliOptions opt{};

    int positional = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            print_usage();
            return 0;
        }
        if (arg == "--self-test") {
            opt.self_test = true;
        } else if (arg == "--debug") {
            opt.debug_log = true;
        } else if (arg == "--audio") {
            opt.enable_audio = true;
        } else if (arg == "--no-audio") {
            opt.enable_audio = false;
        } else if (arg == "--game" && i + 1 < argc) {
            opt.rom_path = resolve_game_rom(argv[++i]);
        } else if (arg == "--core" && i + 1 < argc) {
            opt.core_path = argv[++i];
        } else if (arg == "--mode" && i + 1 < argc) {
            const std::string_view m(argv[++i]);
            if (m == "solo") opt.mode = AppMode::kSolo;
            else if (m == "local2p") opt.mode = AppMode::kLocal2P;
            else if (m == "net") opt.mode = AppMode::kNetLockstep;
            else {
                std::cerr << "Unknown mode: " << m << "\n";
                return 1;
            }
        } else if (arg == "--server" && i + 1 < argc) {
            if (!parse_host_port(argv[++i], opt.server_ip, opt.server_port)) {
                std::cerr << "Invalid --server format (expected ip:port)\n";
                return 1;
            }
            opt.mode = AppMode::kNetLockstep;
        } else if (arg == "--room" && i + 1 < argc) {
            opt.room_id = static_cast<uint32_t>(std::stoul(argv[++i]));
        } else if (arg == "--delay-frames" && i + 1 < argc) {
            opt.delay_frames = static_cast<uint32_t>(std::stoul(argv[++i]));
        } else if (arg == "--headless-frames" && i + 1 < argc) {
            opt.headless_frames = static_cast<uint32_t>(std::stoul(argv[++i]));
        } else if (positional == 0) {
            opt.rom_path = resolve_game_rom(arg);
            ++positional;
        } else if (positional == 1) {
            opt.core_path = std::string(arg);
            ++positional;
        }
    }

    try {
        LibretroCore core(opt.core_path);
        if (!core.load_game(opt.rom_path)) {
            std::cerr << "Failed to load ROM: " << opt.rom_path << "\n";
            return 1;
        }

        if (opt.self_test) {
            return run_self_test(core);
        }
        if (opt.mode == AppMode::kNetLockstep) {
            if (opt.headless_frames > 0) {
                return run_netplay_headless(core, opt);
            }
            return run_netplay_gui(core, opt);
        }
        return run_local_mode(core, opt);
    } catch (const std::exception& ex) {
        std::cerr << "[ERROR] " << ex.what() << "\n";
        return 1;
    }
}
