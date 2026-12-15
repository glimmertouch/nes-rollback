#pragma once

#include "protocol.hpp"
#include "udp_transport.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// Lesson 04 GGPO 风格预测回滚决策大脑（零 SDL / 零 Libretro / 零 StateRingBuffer 耦合）：
// - 负责握手、UDP 收发、远端输入预测（Last-Input）、猜错判定与 confirmed_frame 推进；
// - 实际快照加载（load_state）与静默重演（step）由外层组合根 main.cpp 执行，保持严格单一职责。
class RollbackSession {
public:
    struct Config {
        std::string server_ip = "127.0.0.1";
        uint16_t server_port = 9000;
        uint32_t room_id = 1001;
        uint32_t client_id = 0;
        uint32_t input_delay = 2;
        uint32_t max_rollback = 12; // 最大预测超前帧数（12 帧 = 200ms），触顶后暂停等对端
    };

    struct FrameInputs {
        uint16_t p1_mask = 0;
        uint16_t p2_mask = 0;
        bool predicted = false; // 本帧远端输入是否来自预测
    };

    struct Stats {
        uint64_t stall_ticks = 0;
        uint64_t packets_sent = 0;
        uint64_t packets_recv = 0;
        uint64_t resends = 0;
        uint64_t predictions_checked = 0;
        uint64_t mispredictions = 0;
        uint64_t rollbacks = 0;
        uint32_t max_rollback_depth = 0;
        uint32_t p99_rollback_depth = 0;
        uint64_t hash_ok = 0;
        uint64_t desync_count = 0;
        uint32_t last_checked_frame = 0;
        uint32_t last_local_hash = 0;
        uint32_t last_remote_hash = 0;
        bool last_check_ok = true;
    };

    explicit RollbackSession(const Config& cfg);

    // 非阻塞读空 UDP 缓冲；未开局前每 50ms 幂等重发 JOIN
    void poll_network(uint64_t now_ms);

    bool is_started() const noexcept { return started_; }
    bool is_waiting() const noexcept { return waiting_; }
    uint8_t local_slot() const noexcept { return local_slot_; }
    uint32_t room_id() const noexcept { return room_id_; }
    uint32_t input_delay() const noexcept { return input_delay_; }
    uint32_t max_rollback() const noexcept { return max_rollback_; }
    int64_t confirmed_frame() const noexcept { return confirmed_frame_; }

    // 1) 推进 confirmed_frame，检测是否推翻了过去的猜测：
    //    若存在最早猜错帧 f (< current_frame)，返回 f 让外层 load_state(f) 并静默重演 f..current_frame-1
    std::optional<uint32_t> consume_rollback_target(uint32_t current_frame);

    // 2) 重演第 f 帧时调用：优先返回真实输入；若 f 尚未收到真实输入，用最新确认输入重预测并刷新预测记录
    FrameInputs inputs_for_replay(uint32_t frame_id);

    // 3) 取出新跨过 60 倍数且已彻底盖棺定论（<= confirmed_frame + 1 且 < current_frame）的待校验帧号
    std::optional<uint32_t> pop_confirmed_hash_frame(uint32_t current_frame);

    // 4) 提交本帧本地键盘输入（预订到 current_frame + input_delay）并带 16 帧冗余发包
    void submit_local_input(uint32_t current_frame, uint16_t local_retro_mask, uint64_t now_ms);

    // 5) 获取当前帧输入：有真实用真实，没到立刻用 Last-Input 猜；仅在触顶 max_rollback 时返回 nullopt 等待
    std::optional<FrameInputs> try_acquire_frame(uint32_t current_frame, uint64_t now_ms);

    // 记录并发送已确认帧的 FNV-1a 状态哈希，与对端比对检测 Desync
    void report_state_hash(uint32_t frame_id, uint32_t state_hash);

    Stats stats() const;

private:
    static constexpr size_t kInputRingSize = 128;
    static constexpr size_t kHashRingSize = 64;
    static constexpr uint32_t kHashCheckInterval = 60;
    static constexpr uint64_t kJoinRetryMs = 50;
    static constexpr uint64_t kStallResendMs = 50;

    struct LocalSlot {
        uint32_t frame_id = UINT32_MAX;
        uint8_t packed = 0;
        bool valid = false;
    };

    struct RemoteSlot {
        uint32_t frame_id = UINT32_MAX;
        uint8_t actual_packed = 0;
        bool has_actual = false;
        uint8_t predicted_packed = 0;
        bool was_predicted = false;
    };

    struct HashSlot {
        uint32_t frame_id = UINT32_MAX;
        uint32_t local_hash = 0;
        uint32_t remote_hash = 0;
        bool has_local = false;
        bool has_remote = false;
        bool checked = false;
    };

    FrameInputs combine_inputs(uint8_t local_packed, uint8_t remote_packed, bool predicted) const noexcept;
    void send_join(uint64_t now_ms);
    void send_input_packet(uint32_t latest_frame, uint64_t now_ms);
    void seed_initial_delay_frames();
    void handle_incoming_packet(std::span<const uint8_t> pkt);
    void check_hash_slot(HashSlot& slot);

    UdpTransport transport_;
    uint32_t room_id_ = 0;
    uint32_t client_id_ = 0;
    uint32_t input_delay_ = 2;
    uint32_t max_rollback_ = 12;

    bool waiting_ = false;
    bool started_ = false;
    uint8_t local_slot_ = 0;

    int64_t confirmed_frame_ = -1;
    uint8_t last_confirmed_remote_packed_ = 0;
    uint32_t next_hash_frame_ = kHashCheckInterval;

    uint64_t last_join_send_ms_ = 0;
    uint64_t last_input_send_ms_ = 0;
    bool has_sent_any_input_ = false;
    uint32_t latest_local_frame_ = 0;

    std::array<LocalSlot, kInputRingSize> local_ring_{};
    std::array<RemoteSlot, kInputRingSize> remote_ring_{};
    std::array<HashSlot, kHashRingSize> hash_ring_{};

    Stats stats_{};
    std::vector<uint32_t> rollback_depths_;
};
