#include "lockstep_session.hpp"

#include <algorithm>
#include <iomanip>
#include <iostream>
#include <random>
#include <sstream>

namespace {

uint32_t generate_client_id() {
    std::random_device rd;
    uint32_t id = rd();
    return (id == 0) ? 1u : id;
}

std::string hex32(uint32_t v) {
    std::ostringstream oss;
    oss << "0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0') << v;
    return oss.str();
}

} // namespace

LockstepSession::LockstepSession(const Config& cfg)
    : transport_(cfg.server_ip, cfg.server_port),
      room_id_(cfg.room_id),
      client_id_(cfg.client_id != 0 ? cfg.client_id : generate_client_id()),
      input_delay_(cfg.input_delay) {}

void LockstepSession::poll_network(uint64_t now_ms) {
    // 1) 尚未开局前每 50ms 幂等重发 JOIN，天然抗握手丢包
    if (!started_ && (last_join_send_ms_ == 0 || now_ms - last_join_send_ms_ >= kJoinRetryMs)) {
        send_join(now_ms);
    }

    // 2) 非阻塞读空内核 UDP 接收缓冲
    std::array<uint8_t, net::kMaxPacketBytes> buf{};
    while (true) {
        const size_t n = transport_.recv(buf);
        if (n == 0) {
            break;
        }
        ++stats_.packets_recv;
        handle_incoming_packet(std::span<const uint8_t>(buf.data(), n));
    }
}

void LockstepSession::submit_local_input(uint32_t current_frame,
                                         uint16_t local_retro_mask,
                                         uint64_t now_ms) {
    if (!started_) {
        return;
    }
    const uint32_t target_frame = current_frame + input_delay_;
    InputSlot& slot = local_ring_[target_frame % kInputRingSize];
    if (slot.valid && slot.frame_id == target_frame) {
        // 当前处于等对端卡帧（stall）状态，target_frame 已提交过，不要覆写历史输入
        return;
    }

    slot = InputSlot{
        .frame_id = target_frame,
        .packed = net::pack_nes_input(local_retro_mask),
        .valid = true,
    };
    latest_local_frame_ = target_frame;
    has_sent_any_input_ = true;
    send_input_packet(target_frame, now_ms);
}

std::optional<LockstepSession::FrameInputs> LockstepSession::try_acquire_frame(
    uint32_t current_frame, uint64_t now_ms) {
    if (!started_) {
        return std::nullopt;
    }

    const InputSlot& loc = local_ring_[current_frame % kInputRingSize];
    const InputSlot& rem = remote_ring_[current_frame % kInputRingSize];
    const bool loc_ok = loc.valid && loc.frame_id == current_frame;
    const bool rem_ok = rem.valid && rem.frame_id == current_frame;

    if (loc_ok && rem_ok) {
        const uint16_t loc_mask = net::unpack_nes_input(loc.packed);
        const uint16_t rem_mask = net::unpack_nes_input(rem.packed);
        if (local_slot_ == 0) {
            return FrameInputs{.p1_mask = loc_mask, .p2_mask = rem_mask};
        }
        return FrameInputs{.p1_mask = rem_mask, .p2_mask = loc_mask};
    }

    // 严格锁步等待对端输入：记录卡帧，并在超过 50ms 时重发最新输入包（含 8 帧冗余）破死锁
    ++stats_.stall_ticks;
    if (has_sent_any_input_ && now_ms - last_input_send_ms_ >= kStallResendMs) {
        send_input_packet(latest_local_frame_, now_ms);
        ++stats_.resends;
    }
    return std::nullopt;
}

void LockstepSession::report_state_hash(uint32_t frame_id, uint32_t state_hash) {
    if (!started_) {
        return;
    }

    // 1) 记录本地指纹，若对端该帧指纹已先到达则立即比对
    HashSlot& slot = hash_ring_[(frame_id / 60) % kHashRingSize];
    if (slot.frame_id != frame_id) {
        slot = HashSlot{.frame_id = frame_id};
    }
    slot.local_hash = state_hash;
    slot.has_local = true;
    check_hash_slot(slot);

    // 2) 发送给对端校验
    std::array<uint8_t, net::kMaxPacketBytes> buf{};
    const size_t len = net::encode_hash_check(
        net::HashCheckMsg{
            .room_id = room_id_,
            .player_slot = local_slot_,
            .frame_id = frame_id,
            .state_hash = state_hash,
        },
        buf);
    if (len > 0 && transport_.send(std::span<const uint8_t>(buf.data(), len))) {
        ++stats_.packets_sent;
    }
}

void LockstepSession::send_join(uint64_t now_ms) {
    std::array<uint8_t, net::kMaxPacketBytes> buf{};
    const size_t len = net::encode_join(
        net::JoinMsg{.room_id = room_id_, .client_id = client_id_},
        buf);
    if (len > 0 && transport_.send(std::span<const uint8_t>(buf.data(), len))) {
        ++stats_.packets_sent;
        last_join_send_ms_ = now_ms;
    }
}

void LockstepSession::send_input_packet(uint32_t latest_frame, uint64_t now_ms) {
    net::InputMsg msg{};
    msg.room_id = room_id_;
    msg.player_slot = local_slot_;
    msg.latest_frame = latest_frame;

    // 最多打包最近 8 帧历史输入（冗余捎带，抗连续 7 个包丢包）
    uint8_t count = 0;
    for (uint32_t i = 0; i < net::kMaxRedundantInputs; ++i) {
        if (i > latest_frame) {
            break;
        }
        const uint32_t f = latest_frame - i;
        const InputSlot& s = local_ring_[f % kInputRingSize];
        if (!s.valid || s.frame_id != f) {
            break;
        }
        msg.inputs[count] = s.packed;
        ++count;
    }
    if (count == 0) {
        return;
    }
    msg.count = count;

    std::array<uint8_t, net::kMaxPacketBytes> buf{};
    const size_t len = net::encode_input(msg, buf);
    if (len > 0 && transport_.send(std::span<const uint8_t>(buf.data(), len))) {
        ++stats_.packets_sent;
        last_input_send_ms_ = now_ms;
    }
}

void LockstepSession::seed_initial_delay_frames() {
    // 固定输入延迟 D > 0 时，双方约定开局前 D 帧（0..D-1）默认全 0 输入，立刻形成发包流水线
    for (uint32_t f = 0; f < input_delay_; ++f) {
        local_ring_[f % kInputRingSize] = InputSlot{.frame_id = f, .packed = 0, .valid = true};
        remote_ring_[f % kInputRingSize] = InputSlot{.frame_id = f, .packed = 0, .valid = true};
    }
}

void LockstepSession::handle_incoming_packet(std::span<const uint8_t> pkt) {
    if (pkt.empty()) {
        return;
    }
    const auto type = static_cast<net::MsgType>(pkt[0]);
    if (type == net::MsgType::kJoinWaiting) {
        if (const auto msg = net::decode_room_state(pkt); msg && msg->room_id == room_id_) {
            if (!waiting_ && !started_) {
                waiting_ = true;
                local_slot_ = msg->player_slot;
                std::cout << "[net] Joined room " << room_id_ << " as P"
                          << (local_slot_ + 1) << ", waiting for opponent...\n";
            }
        }
        return;
    }

    if (type == net::MsgType::kGameStart) {
        if (const auto msg = net::decode_room_state(pkt); msg && msg->room_id == room_id_) {
            if (!started_) {
                started_ = true;
                waiting_ = false;
                local_slot_ = msg->player_slot;
                seed_initial_delay_frames();
                std::cout << "[net] GAME_START! room=" << room_id_
                          << " you=P" << (local_slot_ + 1)
                          << " input_delay=" << input_delay_ << " frames\n";
            }
        }
        return;
    }

    if (type == net::MsgType::kInput) {
        const auto msg = net::decode_input(pkt);
        if (!msg || msg->room_id != room_id_ || msg->player_slot == local_slot_) {
            return;
        }
        // 解出携带的最近 count 帧输入，全部填入远端环形缓冲表（不丢乱序/超前帧）
        for (uint32_t i = 0; i < msg->count; ++i) {
            if (i > msg->latest_frame) {
                break;
            }
            const uint32_t f = msg->latest_frame - i;
            InputSlot& slot = remote_ring_[f % kInputRingSize];
            if (!slot.valid || slot.frame_id < f) {
                slot = InputSlot{.frame_id = f, .packed = msg->inputs[i], .valid = true};
            }
        }
        return;
    }

    if (type == net::MsgType::kHashCheck) {
        const auto msg = net::decode_hash_check(pkt);
        if (!msg || msg->room_id != room_id_ || msg->player_slot == local_slot_) {
            return;
        }
        HashSlot& slot = hash_ring_[(msg->frame_id / 60) % kHashRingSize];
        if (slot.frame_id != msg->frame_id) {
            slot = HashSlot{.frame_id = msg->frame_id};
        }
        slot.remote_hash = msg->state_hash;
        slot.has_remote = true;
        check_hash_slot(slot);
    }
}

void LockstepSession::check_hash_slot(HashSlot& slot) {
    if (!slot.has_local || !slot.has_remote || slot.checked) {
        return;
    }
    slot.checked = true;
    stats_.last_checked_frame = slot.frame_id;
    stats_.last_local_hash = slot.local_hash;
    stats_.last_remote_hash = slot.remote_hash;
    if (slot.local_hash == slot.remote_hash) {
        ++stats_.hash_ok;
        stats_.last_check_ok = true;
    } else {
        ++stats_.desync_count;
        stats_.last_check_ok = false;
        std::cerr << "[DESYNC] frame=" << slot.frame_id
                  << " local=" << hex32(slot.local_hash)
                  << " remote=" << hex32(slot.remote_hash) << "\n";
    }
}
