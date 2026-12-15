#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

// Lesson 03 共享 UDP 线协议（显式小端编码，零结构体对齐 UB，零第三方依赖）
namespace net {

constexpr size_t kMaxRedundantInputs = 16; // 每个 INPUT 包最多捎带最近 16 帧（仅 16 字节，覆盖 12 帧回滚 + 连续丢包）
constexpr size_t kMaxPacketBytes = 64;

enum class MsgType : uint8_t {
    kJoin        = 1, // Client -> Server: 加入/创建房间（幂等重试）
    kJoinWaiting = 2, // Server -> Client: 已入房，等待另一位玩家
    kGameStart   = 3, // Server -> Client: 两人齐备，告知本端槽位(0=P1, 1=P2)并开局
    kInput       = 4, // Client <-> Server <-> Client: 带冗余历史的帧输入包
    kHashCheck   = 5, // Client <-> Server <-> Client: 定期状态指纹校验（Desync 检测）
};

struct JoinMsg {
    uint32_t room_id = 0;
    uint32_t client_id = 0;
};

struct RoomStateMsg {
    MsgType type = MsgType::kJoinWaiting; // kJoinWaiting 或 kGameStart
    uint32_t room_id = 0;
    uint8_t player_slot = 0;              // 0 = P1, 1 = P2
};

struct InputMsg {
    uint32_t room_id = 0;
    uint8_t player_slot = 0;
    uint32_t latest_frame = 0;
    uint8_t count = 0; // 1..kMaxRedundantInputs; inputs[i] 对应 (latest_frame - i)
    std::array<uint8_t, kMaxRedundantInputs> inputs{};
};

struct HashCheckMsg {
    uint32_t room_id = 0;
    uint8_t player_slot = 0;
    uint32_t frame_id = 0;
    uint32_t state_hash = 0;
};

// ---- 1 字节红白机按键编解码（将 Libretro 16-bit 掩码无损压缩成 1 字节 uint8_t） ----
// Bit 布局: 0=B, 1=Select, 2=Start, 3=Up, 4=Down, 5=Left, 6=Right, 7=A
constexpr uint8_t pack_nes_input(uint16_t retro_mask) noexcept {
    uint8_t out = 0;
    if (retro_mask & (1u << 0)) out |= (1u << 0); // B
    if (retro_mask & (1u << 2)) out |= (1u << 1); // Select
    if (retro_mask & (1u << 3)) out |= (1u << 2); // Start
    if (retro_mask & (1u << 4)) out |= (1u << 3); // Up
    if (retro_mask & (1u << 5)) out |= (1u << 4); // Down
    if (retro_mask & (1u << 6)) out |= (1u << 5); // Left
    if (retro_mask & (1u << 7)) out |= (1u << 6); // Right
    if (retro_mask & (1u << 8)) out |= (1u << 7); // A
    return out;
}

constexpr uint16_t unpack_nes_input(uint8_t packed) noexcept {
    uint16_t mask = 0;
    if (packed & (1u << 0)) mask |= (1u << 0); // B
    if (packed & (1u << 1)) mask |= (1u << 2); // Select
    if (packed & (1u << 2)) mask |= (1u << 3); // Start
    if (packed & (1u << 3)) mask |= (1u << 4); // Up
    if (packed & (1u << 4)) mask |= (1u << 5); // Down
    if (packed & (1u << 5)) mask |= (1u << 6); // Left
    if (packed & (1u << 6)) mask |= (1u << 7); // Right
    if (packed & (1u << 7)) mask |= (1u << 8); // A
    return mask;
}

// ---- 小端读写工具 ----
inline void write_u32_le(uint8_t* dst, uint32_t v) noexcept {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline uint32_t read_u32_le(const uint8_t* src) noexcept {
    return static_cast<uint32_t>(src[0]) |
           (static_cast<uint32_t>(src[1]) << 8) |
           (static_cast<uint32_t>(src[2]) << 16) |
           (static_cast<uint32_t>(src[3]) << 24);
}

// ---- 报文序列化（返回实际写入字节数） ----

inline size_t encode_join(const JoinMsg& msg, std::span<uint8_t> dst) noexcept {
    constexpr size_t kSize = 9;
    if (dst.size() < kSize) return 0;
    dst[0] = static_cast<uint8_t>(MsgType::kJoin);
    write_u32_le(dst.data() + 1, msg.room_id);
    write_u32_le(dst.data() + 5, msg.client_id);
    return kSize;
}

inline std::optional<JoinMsg> decode_join(std::span<const uint8_t> src) noexcept {
    if (src.size() != 9 || src[0] != static_cast<uint8_t>(MsgType::kJoin)) {
        return std::nullopt;
    }
    return JoinMsg{
        .room_id = read_u32_le(src.data() + 1),
        .client_id = read_u32_le(src.data() + 5),
    };
}

inline size_t encode_room_state(const RoomStateMsg& msg, std::span<uint8_t> dst) noexcept {
    constexpr size_t kSize = 6;
    if (dst.size() < kSize) return 0;
    dst[0] = static_cast<uint8_t>(msg.type);
    write_u32_le(dst.data() + 1, msg.room_id);
    dst[5] = msg.player_slot;
    return kSize;
}

inline std::optional<RoomStateMsg> decode_room_state(std::span<const uint8_t> src) noexcept {
    if (src.size() != 6) return std::nullopt;
    const auto type = static_cast<MsgType>(src[0]);
    if (type != MsgType::kJoinWaiting && type != MsgType::kGameStart) {
        return std::nullopt;
    }
    return RoomStateMsg{
        .type = type,
        .room_id = read_u32_le(src.data() + 1),
        .player_slot = src[5],
    };
}

inline size_t encode_input(const InputMsg& msg, std::span<uint8_t> dst) noexcept {
    constexpr size_t kSize = 11 + kMaxRedundantInputs; // 19 字节
    if (dst.size() < kSize || msg.count == 0 || msg.count > kMaxRedundantInputs) {
        return 0;
    }
    dst[0] = static_cast<uint8_t>(MsgType::kInput);
    write_u32_le(dst.data() + 1, msg.room_id);
    dst[5] = msg.player_slot;
    write_u32_le(dst.data() + 6, msg.latest_frame);
    dst[10] = msg.count;
    for (size_t i = 0; i < kMaxRedundantInputs; ++i) {
        dst[11 + i] = msg.inputs[i];
    }
    return kSize;
}

inline std::optional<InputMsg> decode_input(std::span<const uint8_t> src) noexcept {
    constexpr size_t kSize = 11 + kMaxRedundantInputs;
    if (src.size() != kSize || src[0] != static_cast<uint8_t>(MsgType::kInput)) {
        return std::nullopt;
    }
    const uint8_t count = src[10];
    if (count == 0 || count > kMaxRedundantInputs) {
        return std::nullopt;
    }
    InputMsg out{};
    out.room_id = read_u32_le(src.data() + 1);
    out.player_slot = src[5];
    out.latest_frame = read_u32_le(src.data() + 6);
    out.count = count;
    for (size_t i = 0; i < kMaxRedundantInputs; ++i) {
        out.inputs[i] = src[11 + i];
    }
    return out;
}

inline size_t encode_hash_check(const HashCheckMsg& msg, std::span<uint8_t> dst) noexcept {
    constexpr size_t kSize = 14;
    if (dst.size() < kSize) return 0;
    dst[0] = static_cast<uint8_t>(MsgType::kHashCheck);
    write_u32_le(dst.data() + 1, msg.room_id);
    dst[5] = msg.player_slot;
    write_u32_le(dst.data() + 6, msg.frame_id);
    write_u32_le(dst.data() + 10, msg.state_hash);
    return kSize;
}

inline std::optional<HashCheckMsg> decode_hash_check(std::span<const uint8_t> src) noexcept {
    if (src.size() != 14 || src[0] != static_cast<uint8_t>(MsgType::kHashCheck)) {
        return std::nullopt;
    }
    return HashCheckMsg{
        .room_id = read_u32_le(src.data() + 1),
        .player_slot = src[5],
        .frame_id = read_u32_le(src.data() + 6),
        .state_hash = read_u32_le(src.data() + 10),
    };
}

} // namespace net
