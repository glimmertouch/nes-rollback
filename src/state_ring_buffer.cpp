#include "state_ring_buffer.hpp"

#include <cstring>
#include <stdexcept>

namespace {

constexpr size_t align_up(size_t value, size_t alignment) noexcept {
    return (value + alignment - 1) & ~(alignment - 1);
}

} // namespace

StateRingBuffer::StateRingBuffer(Config cfg)
    : capacity_(cfg.capacity),
      state_size_(cfg.state_size),
      slot_stride_(align_up(cfg.state_size, kCacheLineBytes)),
      meta_(cfg.capacity) {
    if (capacity_ == 0 || state_size_ == 0) {
        throw std::invalid_argument("StateRingBuffer requires non-zero capacity and state_size");
    }
    const size_t total_bytes = capacity_ * slot_stride_;
    auto* raw = static_cast<uint8_t*>(
        ::operator new[](total_bytes, std::align_val_t{kCacheLineBytes}));
    std::memset(raw, 0, total_bytes);
    pool_.reset(raw);
}

std::span<uint8_t> StateRingBuffer::acquire_write_slot(uint64_t frame_id) noexcept {
    const size_t idx = static_cast<size_t>(frame_id % capacity_);
    // 写入完成前先标无效，避免 save_state 失败时留下半残脏数据
    meta_[idx].valid = false;
    return {pool_.get() + idx * slot_stride_, state_size_};
}

uint32_t StateRingBuffer::commit_write(uint64_t frame_id, FrameInput input) noexcept {
    const size_t idx = static_cast<size_t>(frame_id % capacity_);
    const std::span<const uint8_t> bytes(pool_.get() + idx * slot_stride_, state_size_);
    const uint32_t hash = fnv1a_32(bytes);

    meta_[idx] = SlotMeta{
        .frame_id = frame_id,
        .hash = hash,
        .input = input,
        .valid = true,
    };
    return hash;
}

bool StateRingBuffer::contains(uint64_t frame_id) const noexcept {
    const size_t idx = static_cast<size_t>(frame_id % capacity_);
    return meta_[idx].valid && meta_[idx].frame_id == frame_id;
}

std::optional<StateRingBuffer::SlotView> StateRingBuffer::get(uint64_t frame_id) const noexcept {
    const size_t idx = static_cast<size_t>(frame_id % capacity_);
    const SlotMeta& m = meta_[idx];
    if (!m.valid || m.frame_id != frame_id) {
        return std::nullopt;
    }
    return SlotView{
        .frame_id = m.frame_id,
        .hash = m.hash,
        .input = m.input,
        .state = std::span<const uint8_t>(pool_.get() + idx * slot_stride_, state_size_),
    };
}

void StateRingBuffer::truncate_after(uint64_t last_valid_frame) noexcept {
    for (SlotMeta& m : meta_) {
        if (m.valid && m.frame_id > last_valid_frame) {
            m.valid = false;
        }
    }
}

size_t StateRingBuffer::valid_count() const noexcept {
    size_t count = 0;
    for (const SlotMeta& m : meta_) {
        if (m.valid) {
            ++count;
        }
    }
    return count;
}

uint32_t StateRingBuffer::fnv1a_32(std::span<const uint8_t> data) noexcept {
    uint32_t h = 2166136261u;
    for (uint8_t byte : data) {
        h ^= byte;
        h *= 16777619u;
    }
    return h;
}
