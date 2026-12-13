#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <vector>

// 零堆分配环形快照池（零 SDL / 零 Libretro 依赖）：
// - 构造时按 64 字节缓存行对齐一次性分配整块连续内存；
// - 热路径按 frame_id % capacity O(1) 定位槽位，通过 std::span 零拷贝读写；
// - 自动计算 FNV-1a 32-bit 状态指纹，供倒带校验与后续联机 Desync 检测复用。
class StateRingBuffer {
public:
    static constexpr size_t kCacheLineBytes = 64;

    struct Config {
        size_t capacity = 300;   // 最多保留多少帧（300 帧 @ 60 FPS = 5 秒）
        size_t state_size = 0;   // 单帧快照字节数（由 core.serialize_size() 提供）
    };

    struct FrameInput {
        uint16_t p1 = 0;
        uint16_t p2 = 0;
    };

    struct SlotView {
        uint64_t frame_id = 0;
        uint32_t hash = 0;
        FrameInput input{};
        std::span<const uint8_t> state;
    };

    explicit StateRingBuffer(Config cfg);

    StateRingBuffer(const StateRingBuffer&) = delete;
    StateRingBuffer& operator=(const StateRingBuffer&) = delete;
    StateRingBuffer(StateRingBuffer&&) noexcept = default;
    StateRingBuffer& operator=(StateRingBuffer&&) noexcept = default;
    ~StateRingBuffer() = default;

    // 第一步：获取 frame_id 对应槽位的可写内存视图（直接传给 core.save_state，零额外拷贝）
    std::span<uint8_t> acquire_write_slot(uint64_t frame_id) noexcept;

    // 第二步：快照写入成功后提交元数据并计算状态指纹哈希
    uint32_t commit_write(uint64_t frame_id, FrameInput input) noexcept;

    // O(1) 查询某帧是否仍在有效历史窗口内（未被后续新帧覆盖）
    bool contains(uint64_t frame_id) const noexcept;

    // O(1) 取出某帧只读快照视图与元数据；若已过期或未写入返回 std::nullopt
    std::optional<SlotView> get(uint64_t frame_id) const noexcept;

    // 倒带后玩家接管新时间线时，将 frame_id > last_valid_frame 的旧未来槽位标记失效
    void truncate_after(uint64_t last_valid_frame) noexcept;

    size_t capacity() const noexcept { return capacity_; }
    size_t state_size() const noexcept { return state_size_; }
    size_t slot_stride() const noexcept { return slot_stride_; }
    size_t total_pool_bytes() const noexcept { return capacity_ * slot_stride_; }

    // 统计当前池中有效历史帧数（仅用于 HUD/日志显示）
    size_t valid_count() const noexcept;

    static uint32_t fnv1a_32(std::span<const uint8_t> data) noexcept;

private:
    struct SlotMeta {
        uint64_t frame_id = 0;
        uint32_t hash = 0;
        FrameInput input{};
        bool valid = false;
    };

    struct AlignedDeleter {
        void operator()(uint8_t* ptr) const noexcept {
            ::operator delete[](ptr, std::align_val_t{kCacheLineBytes});
        }
    };

    size_t capacity_ = 0;
    size_t state_size_ = 0;
    size_t slot_stride_ = 0;
    std::unique_ptr<uint8_t[], AlignedDeleter> pool_;
    std::vector<SlotMeta> meta_;
};
