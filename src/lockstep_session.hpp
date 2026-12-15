#pragma once

#include "protocol.hpp"
#include "udp_transport.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <string>

// Lesson 03 严格锁步（带可配 Input Delay + 8 帧冗余抗丢包 + 50ms 僵局重发 + Desync 检测）
class LockstepSession {
public:
    struct Config {
        std::string server_ip = "127.0.0.1";
        uint16_t server_port = 9000;
        uint32_t room_id = 1001;
        uint32_t client_id = 0; // 0 表示自动生成随机 ID
        uint32_t input_delay = 2;
    };

    struct FrameInputs {
        uint16_t p1_mask = 0;
        uint16_t p2_mask = 0;
    };

    struct Stats {
        uint64_t stall_ticks = 0;
        uint64_t packets_sent = 0;
        uint64_t packets_recv = 0;
        uint64_t resends = 0;
        uint64_t hash_ok = 0;
        uint64_t desync_count = 0;
        uint32_t last_checked_frame = 0;
        uint32_t last_local_hash = 0;
        uint32_t last_remote_hash = 0;
        bool last_check_ok = true;
    };

    explicit LockstepSession(const Config& cfg);

    // 非阻塞读空内核 UDP 接收缓冲；握手阶段每 50ms 幂等重发 JOIN
    void poll_network(uint64_t now_ms);

    bool is_started() const noexcept { return started_; }
    bool is_waiting() const noexcept { return waiting_; }
    uint8_t local_slot() const noexcept { return local_slot_; }
    uint32_t room_id() const noexcept { return room_id_; }
    uint32_t input_delay() const noexcept { return input_delay_; }

    // 采集本地按键并预订到 target_frame = current_frame + input_delay，打包最近 8 帧发送
    void submit_local_input(uint32_t current_frame, uint16_t local_retro_mask, uint64_t now_ms);

    // 尝试取出 current_frame 的双方完整输入；若对端未到则计数并按 50ms 触发重发破僵局
    std::optional<FrameInputs> try_acquire_frame(uint32_t current_frame, uint64_t now_ms);

    // 记录并发送某帧状态哈希，与对端哈希核对检测 Desync
    void report_state_hash(uint32_t frame_id, uint32_t state_hash);

    Stats stats() const noexcept { return stats_; }

private:
    static constexpr size_t kInputRingSize = 128;
    static constexpr size_t kHashRingSize = 64;
    static constexpr uint64_t kJoinRetryMs = 50;
    static constexpr uint64_t kStallResendMs = 50;

    struct InputSlot {
        uint32_t frame_id = 0;
        uint8_t packed = 0;
        bool valid = false;
    };

    struct HashSlot {
        uint32_t frame_id = UINT32_MAX;
        uint32_t local_hash = 0;
        uint32_t remote_hash = 0;
        bool has_local = false;
        bool has_remote = false;
        bool checked = false;
    };

    void send_join(uint64_t now_ms);
    void send_input_packet(uint32_t latest_frame, uint64_t now_ms);
    void seed_initial_delay_frames();
    void handle_incoming_packet(std::span<const uint8_t> pkt);
    void check_hash_slot(HashSlot& slot);

    UdpTransport transport_;
    uint32_t room_id_ = 0;
    uint32_t client_id_ = 0;
    uint32_t input_delay_ = 0;

    bool waiting_ = false;
    bool started_ = false;
    uint8_t local_slot_ = 0;

    uint64_t last_join_send_ms_ = 0;
    uint64_t last_input_send_ms_ = 0;
    bool has_sent_any_input_ = false;
    uint32_t latest_local_frame_ = 0;

    std::array<InputSlot, kInputRingSize> local_ring_{};
    std::array<InputSlot, kInputRingSize> remote_ring_{};
    std::array<HashSlot, kHashRingSize> hash_ring_{};

    Stats stats_{};
};
