#include "rollback_session.hpp"

#include <algorithm>
#include <iomanip>
#include <iostream>
#include <random>
#include <sstream>

namespace {

uint32_t generate_client_id() {
    std::random_device rd;
    const uint32_t id = rd();
    return (id == 0) ? 1u : id;
}

std::string hex32(uint32_t v) {
    std::ostringstream oss;
    oss << "0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0') << v;
    return oss.str();
}

} // namespace

RollbackSession::RollbackSession(const Config& cfg)
    : transport_(cfg.server_ip, cfg.server_port),
      room_id_(cfg.room_id),
      client_id_(cfg.client_id != 0 ? cfg.client_id : generate_client_id()),
      input_delay_(cfg.input_delay),
      max_rollback_(std::max<uint32_t>(1, cfg.max_rollback)) {
    rollback_depths_.reserve(1024);
}

void RollbackSession::poll_network(uint64_t now_ms) {
    if (!started_ && (last_join_send_ms_ == 0 || now_ms - last_join_send_ms_ >= kJoinRetryMs)) {
        send_join(now_ms);
    }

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

std::optional<uint32_t> RollbackSession::consume_rollback_target(uint32_t current_frame) {
    if (!started_) {
        return std::nullopt;
    }

    std::optional<uint32_t> earliest_mispredict;
    while (true) {
        const uint32_t next_f = static_cast<uint32_t>(confirmed_frame_ + 1);
        if (next_f >= current_frame) {
            break;
        }
        const LocalSlot& loc = local_ring_[next_f % kInputRingSize];
        const RemoteSlot& rem = remote_ring_[next_f % kInputRingSize];
        if (!loc.valid || loc.frame_id != next_f) {
            break;
        }
        if (rem.frame_id != next_f || !rem.has_actual) {
            break;
        }

        // next_f 双方真实输入已到齐，推进已确认边界
        last_confirmed_remote_packed_ = rem.actual_packed;
        if (rem.was_predicted) {
            ++stats_.predictions_checked;
            if (rem.predicted_packed != rem.actual_packed) {
                ++stats_.mispredictions;
                if (!earliest_mispredict) {
                    earliest_mispredict = next_f;
                }
            }
        }
        confirmed_frame_ = static_cast<int64_t>(next_f);
    }

    if (earliest_mispredict) {
        const uint32_t depth = current_frame - *earliest_mispredict;
        ++stats_.rollbacks;
        stats_.max_rollback_depth = std::max(stats_.max_rollback_depth, depth);
        rollback_depths_.push_back(depth);
    }
    return earliest_mispredict;
}

RollbackSession::FrameInputs RollbackSession::inputs_for_replay(uint32_t frame_id) {
    const LocalSlot& loc = local_ring_[frame_id % kInputRingSize];
    const uint8_t local_packed = (loc.valid && loc.frame_id == frame_id) ? loc.packed : 0;

    RemoteSlot& rem = remote_ring_[frame_id % kInputRingSize];
    if (rem.frame_id == frame_id && rem.has_actual) {
        // 用真实输入重演：本帧此刻已被真实输入烘焙进模拟器状态，避免后续 confirmed 扫过时重复回滚
        rem.was_predicted = false;
        last_confirmed_remote_packed_ = rem.actual_packed;
        return combine_inputs(local_packed, rem.actual_packed, false);
    }

    // 该帧尚无真实输入：按最新已知真实输入重新预测，并覆写 predicted_packed 保持与模拟状态一致
    const uint8_t pred = last_confirmed_remote_packed_;
    if (rem.frame_id != frame_id) {
        rem = RemoteSlot{.frame_id = frame_id};
    }
    rem.predicted_packed = pred;
    rem.was_predicted = true;
    return combine_inputs(local_packed, pred, true);
}

std::optional<uint32_t> RollbackSession::pop_confirmed_hash_frame(uint32_t current_frame) {
    if (!started_) {
        return std::nullopt;
    }
    // 槽位 f 存的是“进入第 f 帧之前（即 0..f-1 全部执行完）”的状态：
    // 只有当 confirmed_frame_ >= f - 1（即 f <= confirmed_frame_ + 1）且 f < current_frame 时才绝对盖棺定论
    if (static_cast<int64_t>(next_hash_frame_) <= confirmed_frame_ + 1 &&
        next_hash_frame_ < current_frame) {
        const uint32_t ready = next_hash_frame_;
        next_hash_frame_ += kHashCheckInterval;
        return ready;
    }
    return std::nullopt;
}

void RollbackSession::submit_local_input(uint32_t current_frame,
                                         uint16_t local_retro_mask,
                                         uint64_t now_ms) {
    if (!started_) {
        return;
    }
    const uint32_t target_frame = current_frame + input_delay_;
    LocalSlot& slot = local_ring_[target_frame % kInputRingSize];
    if (slot.valid && slot.frame_id == target_frame) {
        return;
    }

    slot = LocalSlot{
        .frame_id = target_frame,
        .packed = net::pack_nes_input(local_retro_mask),
        .valid = true,
    };
    latest_local_frame_ = target_frame;
    has_sent_any_input_ = true;
    send_input_packet(target_frame, now_ms);
}

std::optional<RollbackSession::FrameInputs> RollbackSession::try_acquire_frame(
    uint32_t current_frame, uint64_t now_ms) {
    if (!started_) {
        return std::nullopt;
    }

    const LocalSlot& loc = local_ring_[current_frame % kInputRingSize];
    if (!loc.valid || loc.frame_id != current_frame) {
        return std::nullopt;
    }

    RemoteSlot& rem = remote_ring_[current_frame % kInputRingSize];
    // 1) 真实远端输入已提前到达：零预测，直接使用
    if (rem.frame_id == current_frame && rem.has_actual) {
        last_confirmed_remote_packed_ = rem.actual_packed;
        if (static_cast<int64_t>(current_frame) == confirmed_frame_ + 1) {
            confirmed_frame_ = static_cast<int64_t>(current_frame);
        }
        return combine_inputs(loc.packed, rem.actual_packed, false);
    }

    // 2) 检查是否触顶最大回滚深度（默认 12 帧 = 200ms）：触顶则熔断等待并按 50ms 重发破僵局
    const int64_t unconfirmed = static_cast<int64_t>(current_frame) - (confirmed_frame_ + 1);
    if (unconfirmed >= static_cast<int64_t>(max_rollback_)) {
        ++stats_.stall_ticks;
        if (has_sent_any_input_ && now_ms - last_input_send_ms_ >= kStallResendMs) {
            send_input_packet(latest_local_frame_, now_ms);
            ++stats_.resends;
        }
        return std::nullopt;
    }

    // 3) 毫秒不等待：立刻用最近已确认的远端按键做 Last-Input 预测，并记下预测值供后续校验
    const uint8_t pred = last_confirmed_remote_packed_;
    rem = RemoteSlot{
        .frame_id = current_frame,
        .actual_packed = 0,
        .has_actual = false,
        .predicted_packed = pred,
        .was_predicted = true,
    };
    return combine_inputs(loc.packed, pred, true);
}

void RollbackSession::report_state_hash(uint32_t frame_id, uint32_t state_hash) {
    if (!started_) {
        return;
    }

    HashSlot& slot = hash_ring_[(frame_id / kHashCheckInterval) % kHashRingSize];
    if (slot.frame_id != frame_id) {
        slot = HashSlot{.frame_id = frame_id};
    }
    slot.local_hash = state_hash;
    slot.has_local = true;
    check_hash_slot(slot);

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

RollbackSession::Stats RollbackSession::stats() const {
    Stats out = stats_;
    if (!rollback_depths_.empty()) {
        std::vector<uint32_t> sorted = rollback_depths_;
        std::sort(sorted.begin(), sorted.end());
        const size_t idx = (sorted.size() * 99) / 100;
        out.p99_rollback_depth = sorted[std::min(idx, sorted.size() - 1)];
    }
    return out;
}

RollbackSession::FrameInputs RollbackSession::combine_inputs(
    uint8_t local_packed, uint8_t remote_packed, bool predicted) const noexcept {
    const uint16_t loc_mask = net::unpack_nes_input(local_packed);
    const uint16_t rem_mask = net::unpack_nes_input(remote_packed);
    if (local_slot_ == 0) {
        return FrameInputs{.p1_mask = loc_mask, .p2_mask = rem_mask, .predicted = predicted};
    }
    return FrameInputs{.p1_mask = rem_mask, .p2_mask = loc_mask, .predicted = predicted};
}

void RollbackSession::send_join(uint64_t now_ms) {
    std::array<uint8_t, net::kMaxPacketBytes> buf{};
    const size_t len = net::encode_join(
        net::JoinMsg{.room_id = room_id_, .client_id = client_id_},
        buf);
    if (len > 0 && transport_.send(std::span<const uint8_t>(buf.data(), len))) {
        ++stats_.packets_sent;
        last_join_send_ms_ = now_ms;
    }
}

void RollbackSession::send_input_packet(uint32_t latest_frame, uint64_t now_ms) {
    net::InputMsg msg{};
    msg.room_id = room_id_;
    msg.player_slot = local_slot_;
    msg.latest_frame = latest_frame;

    uint8_t count = 0;
    for (uint32_t i = 0; i < net::kMaxRedundantInputs; ++i) {
        if (i > latest_frame) {
            break;
        }
        const uint32_t f = latest_frame - i;
        const LocalSlot& s = local_ring_[f % kInputRingSize];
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

void RollbackSession::seed_initial_delay_frames() {
    for (uint32_t f = 0; f < input_delay_; ++f) {
        local_ring_[f % kInputRingSize] = LocalSlot{.frame_id = f, .packed = 0, .valid = true};
        remote_ring_[f % kInputRingSize] = RemoteSlot{
            .frame_id = f,
            .actual_packed = 0,
            .has_actual = true,
            .predicted_packed = 0,
            .was_predicted = false,
        };
    }
    confirmed_frame_ = static_cast<int64_t>(input_delay_) - 1;
}

void RollbackSession::handle_incoming_packet(std::span<const uint8_t> pkt) {
    if (pkt.empty()) {
        return;
    }
    const auto type = static_cast<net::MsgType>(pkt[0]);
    if (type == net::MsgType::kJoinWaiting) {
        if (const auto msg = net::decode_room_state(pkt); msg && msg->room_id == room_id_) {
            if (!waiting_ && !started_) {
                waiting_ = true;
                local_slot_ = msg->player_slot;
                std::cout << "[rollback] Joined room " << room_id_ << " as P"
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
                std::cout << "[rollback] GAME_START! room=" << room_id_
                          << " you=P" << (local_slot_ + 1)
                          << " delay=" << input_delay_
                          << " max_rollback=" << max_rollback_ << "\n";
            }
        }
        return;
    }

    if (type == net::MsgType::kInput) {
        const auto msg = net::decode_input(pkt);
        if (!msg || msg->room_id != room_id_ || msg->player_slot == local_slot_) {
            return;
        }
        for (uint32_t i = 0; i < msg->count; ++i) {
            if (i > msg->latest_frame) {
                break;
            }
            const uint32_t f = msg->latest_frame - i;
            if (static_cast<int64_t>(f) <= confirmed_frame_) {
                continue; // 已经确认盖棺定论的旧帧直接忽略
            }
            RemoteSlot& slot = remote_ring_[f % kInputRingSize];
            if (slot.frame_id != f) {
                slot = RemoteSlot{
                    .frame_id = f,
                    .actual_packed = msg->inputs[i],
                    .has_actual = true,
                    .predicted_packed = 0,
                    .was_predicted = false,
                };
            } else if (!slot.has_actual) {
                // 保留 was_predicted 与 predicted_packed，待 consume_rollback_target 核对！
                slot.actual_packed = msg->inputs[i];
                slot.has_actual = true;
            }
        }
        return;
    }

    if (type == net::MsgType::kHashCheck) {
        const auto msg = net::decode_hash_check(pkt);
        if (!msg || msg->room_id != room_id_ || msg->player_slot == local_slot_) {
            return;
        }
        HashSlot& slot = hash_ring_[(msg->frame_id / kHashCheckInterval) % kHashRingSize];
        if (slot.frame_id != msg->frame_id) {
            slot = HashSlot{.frame_id = msg->frame_id};
        }
        slot.remote_hash = msg->state_hash;
        slot.has_remote = true;
        check_hash_slot(slot);
    }
}

void RollbackSession::check_hash_slot(HashSlot& slot) {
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
