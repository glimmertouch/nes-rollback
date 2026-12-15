// Lesson 03: 单线程 Linux epoll 非阻塞 UDP 匹配与中继服务端（零 SDL / 零 Libretro 依赖）
// 职责：
//   1) 按 room_id 匹配 P1 / P2（幂等处理 JOIN 重试，天然抗握手丢包）；
//   2) 原样低延迟转发 INPUT / HASH_CHECK 报文；
//   3) 单线程 epoll 超时定期清理长时间无心跳的死房间（零锁、零竞态）；
//   4) 可选内置软件弱网模拟（--delay-ms / --jitter-ms / --loss-pct），方便对比锁步与回滚。

#include "protocol.hpp"

#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <netinet/in.h>
#include <queue>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace {

volatile sig_atomic_t g_stop = 0;

void handle_signal(int /*sig*/) {
    g_stop = 1;
}

uint64_t steady_now_ms() noexcept {
    using Clock = std::chrono::steady_clock;
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count());
}

std::string format_addr(const sockaddr_in& addr) {
    char ip_buf[INET_ADDRSTRLEN]{};
    inet_ntop(AF_INET, &addr.sin_addr, ip_buf, sizeof(ip_buf));
    return std::string(ip_buf) + ":" + std::to_string(ntohs(addr.sin_port));
}

// 轻量 RAII 文件描述符封装，确保 socket / epoll fd 在任意路径自动 close
class UniqueFd {
public:
    UniqueFd() = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    ~UniqueFd() { reset(); }

    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    UniqueFd(UniqueFd&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = other.fd_;
            other.fd_ = -1;
        }
        return *this;
    }

    int get() const noexcept { return fd_; }
    void reset(int new_fd = -1) noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = new_fd;
    }

private:
    int fd_ = -1;
};

struct ServerConfig {
    uint16_t port = 9000;
    uint32_t delay_ms = 0;
    uint32_t jitter_ms = 0;
    double loss_pct = 0.0;
    uint64_t room_idle_timeout_ms = 30'000;
};

struct Peer {
    bool occupied = false;
    uint32_t client_id = 0;
    sockaddr_in addr{};
    uint64_t last_seen_ms = 0;
};

struct Room {
    std::array<Peer, 2> peers{};
    bool started = false;
};

struct DelayedPacket {
    uint64_t deliver_at_ms = 0;
    uint64_t seq = 0; // 同毫秒下保持 FIFO 顺序
    sockaddr_in dst{};
    std::array<uint8_t, net::kMaxPacketBytes> data{};
    size_t len = 0;

    // 最小堆比较：deliver_at_ms 越早优先级越高
    bool operator>(const DelayedPacket& rhs) const noexcept {
        if (deliver_at_ms != rhs.deliver_at_ms) {
            return deliver_at_ms > rhs.deliver_at_ms;
        }
        return seq > rhs.seq;
    }
};

class RelayServer {
public:
    explicit RelayServer(const ServerConfig& cfg)
        : cfg_(cfg), rng_(std::random_device{}()) {
        // 1) 创建非阻塞 UDP socket 并绑定监听端口
        const int raw_sock = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (raw_sock < 0) {
            throw std::runtime_error(std::string("socket() failed: ") + std::strerror(errno));
        }
        sock_.reset(raw_sock);

        const int reuse = 1;
        ::setsockopt(sock_.get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

        const int flags = ::fcntl(sock_.get(), F_GETFL, 0);
        if (flags < 0 || ::fcntl(sock_.get(), F_SETFL, flags | O_NONBLOCK) < 0) {
            throw std::runtime_error(std::string("fcntl(O_NONBLOCK) failed: ") + std::strerror(errno));
        }

        sockaddr_in bind_addr{};
        bind_addr.sin_family = AF_INET;
        bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
        bind_addr.sin_port = htons(cfg_.port);
        if (::bind(sock_.get(), reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr)) < 0) {
            throw std::runtime_error(std::string("bind() failed: ") + std::strerror(errno));
        }

        // 2) 创建 epoll 实例并注册 UDP socket 的可读事件
        const int raw_ep = ::epoll_create1(EPOLL_CLOEXEC);
        if (raw_ep < 0) {
            throw std::runtime_error(std::string("epoll_create1() failed: ") + std::strerror(errno));
        }
        epoll_.reset(raw_ep);

        epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.fd = sock_.get();
        if (::epoll_ctl(epoll_.get(), EPOLL_CTL_ADD, sock_.get(), &ev) < 0) {
            throw std::runtime_error(std::string("epoll_ctl(ADD) failed: ") + std::strerror(errno));
        }
    }

    void run() {
        std::cout << "=== Lesson 03: epoll UDP Relay Server ===\n"
                  << "Listen     : 0.0.0.0:" << cfg_.port << " (UDP non-blocking)\n"
                  << "NetEm Sim  : delay=" << cfg_.delay_ms << "ms  jitter=" << cfg_.jitter_ms
                  << "ms  loss=" << cfg_.loss_pct << "%\n"
                  << "Room TTL   : " << (cfg_.room_idle_timeout_ms / 1000) << "s idle sweep\n"
                  << "Press Ctrl+C to stop.\n";

        std::array<epoll_event, 16> events{};
        uint64_t last_sweep_ms = steady_now_ms();

        while (g_stop == 0) {
            const uint64_t now_ms = steady_now_ms();
            const int timeout_ms = compute_epoll_timeout_ms(now_ms);

            const int n = ::epoll_wait(epoll_.get(),
                                       events.data(),
                                       static_cast<int>(events.size()),
                                       timeout_ms);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                throw std::runtime_error(std::string("epoll_wait() failed: ") + std::strerror(errno));
            }

            const uint64_t wake_ms = steady_now_ms();
            if (n > 0) {
                drain_udp_socket(wake_ms);
            }

            flush_delayed_packets(wake_ms);

            if (wake_ms - last_sweep_ms >= 5'000) {
                sweep_idle_rooms(wake_ms);
                last_sweep_ms = wake_ms;
            }
        }

        std::cout << "\n[server] Shutdown cleanly. stats: relayed=" << packets_relayed_
                  << " dropped_by_sim=" << packets_dropped_
                  << " active_rooms=" << rooms_.size() << "\n";
    }

private:
    int compute_epoll_timeout_ms(uint64_t now_ms) const noexcept {
        constexpr int kDefaultTimeoutMs = 500;
        if (delayed_queue_.empty()) {
            return kDefaultTimeoutMs;
        }
        const uint64_t next_due = delayed_queue_.top().deliver_at_ms;
        if (next_due <= now_ms) {
            return 0;
        }
        const uint64_t diff = next_due - now_ms;
        return (diff > static_cast<uint64_t>(kDefaultTimeoutMs))
                   ? kDefaultTimeoutMs
                   : static_cast<int>(diff);
    }

    // 非阻塞循环读空内核 UDP 接收缓冲，直到返回 EAGAIN / EWOULDBLOCK
    void drain_udp_socket(uint64_t now_ms) {
        std::array<uint8_t, net::kMaxPacketBytes> buf{};
        while (true) {
            sockaddr_in src{};
            socklen_t src_len = sizeof(src);
            const ssize_t bytes = ::recvfrom(sock_.get(),
                                             buf.data(),
                                             buf.size(),
                                             0,
                                             reinterpret_cast<sockaddr*>(&src),
                                             &src_len);
            if (bytes < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                if (errno == EINTR) {
                    continue;
                }
                std::cerr << "[WARN] recvfrom error: " << std::strerror(errno) << "\n";
                break;
            }
            if (bytes == 0) {
                continue;
            }
            handle_packet(std::span<const uint8_t>(buf.data(), static_cast<size_t>(bytes)),
                          src,
                          now_ms);
        }
    }

    void handle_packet(std::span<const uint8_t> pkt, const sockaddr_in& src, uint64_t now_ms) {
        const auto type = static_cast<net::MsgType>(pkt[0]);
        switch (type) {
            case net::MsgType::kJoin:
                handle_join(pkt, src, now_ms);
                break;
            case net::MsgType::kInput:
            case net::MsgType::kHashCheck:
                handle_relay(pkt, src, now_ms);
                break;
            default:
                break;
        }
    }

    void handle_join(std::span<const uint8_t> pkt, const sockaddr_in& src, uint64_t now_ms) {
        const auto join = net::decode_join(pkt);
        if (!join) {
            return;
        }

        Room& room = rooms_[join->room_id];

        // 1) 幂等检查：若是已知 client_id 重发 JOIN，刷新地址与心跳并重发当前房间状态
        for (uint8_t slot = 0; slot < 2; ++slot) {
            Peer& p = room.peers[slot];
            if (p.occupied && p.client_id == join->client_id) {
                p.addr = src;
                p.last_seen_ms = now_ms;
                send_room_state(room.started ? net::MsgType::kGameStart : net::MsgType::kJoinWaiting,
                                join->room_id,
                                slot,
                                p.addr);
                return;
            }
        }

        // 2) 新玩家入座（先到 P1，后到 P2）
        for (uint8_t slot = 0; slot < 2; ++slot) {
            Peer& p = room.peers[slot];
            if (!p.occupied) {
                p.occupied = true;
                p.client_id = join->client_id;
                p.addr = src;
                p.last_seen_ms = now_ms;
                std::cout << "[room " << join->room_id << "] P" << (slot + 1)
                          << " joined (client_id=" << join->client_id
                          << ", addr=" << format_addr(src) << ")\n";

                if (slot == 0) {
                    send_room_state(net::MsgType::kJoinWaiting, join->room_id, 0, p.addr);
                } else {
                    room.started = true;
                    std::cout << "[room " << join->room_id << "] Both players ready -> GAME_START!\n";
                    send_room_state(net::MsgType::kGameStart, join->room_id, 0, room.peers[0].addr);
                    send_room_state(net::MsgType::kGameStart, join->room_id, 1, room.peers[1].addr);
                }
                return;
            }
        }

        // 3) 房间已满（2 个不同的 client_id 均在线）
        std::cout << "[room " << join->room_id << "] Full, ignoring client_id=" << join->client_id << "\n";
    }

    void handle_relay(std::span<const uint8_t> pkt, const sockaddr_in& src, uint64_t now_ms) {
        if (pkt.size() < 6) {
            return;
        }
        const uint32_t room_id = net::read_u32_le(pkt.data() + 1);
        const uint8_t slot = pkt[5];
        if (slot >= 2) {
            return;
        }

        const auto it = rooms_.find(room_id);
        if (it == rooms_.end() || !it->second.started) {
            return;
        }

        Room& room = it->second;
        if (!room.peers[slot].occupied) {
            return;
        }
        room.peers[slot].addr = src;
        room.peers[slot].last_seen_ms = now_ms;

        const uint8_t other = static_cast<uint8_t>(1u - slot);
        if (!room.peers[other].occupied) {
            return;
        }

        // 软件弱网模拟：仅作用于对局内转发包
        if (cfg_.loss_pct > 0.0) {
            std::uniform_real_distribution<double> dist(0.0, 100.0);
            if (dist(rng_) < cfg_.loss_pct) {
                ++packets_dropped_;
                return;
            }
        }

        if (cfg_.delay_ms == 0 && cfg_.jitter_ms == 0) {
            send_raw(pkt, room.peers[other].addr);
            ++packets_relayed_;
            return;
        }

        uint64_t delay = cfg_.delay_ms;
        if (cfg_.jitter_ms > 0) {
            std::uniform_int_distribution<uint32_t> jdist(0, cfg_.jitter_ms);
            delay += jdist(rng_);
        }

        DelayedPacket dp{};
        dp.deliver_at_ms = now_ms + delay;
        dp.seq = ++delay_seq_;
        dp.dst = room.peers[other].addr;
        dp.len = pkt.size();
        std::memcpy(dp.data.data(), pkt.data(), pkt.size());
        delayed_queue_.push(dp);
    }

    void flush_delayed_packets(uint64_t now_ms) {
        while (!delayed_queue_.empty() && delayed_queue_.top().deliver_at_ms <= now_ms) {
            const DelayedPacket dp = delayed_queue_.top();
            delayed_queue_.pop();
            send_raw(std::span<const uint8_t>(dp.data.data(), dp.len), dp.dst);
            ++packets_relayed_;
        }
    }

    void sweep_idle_rooms(uint64_t now_ms) {
        for (auto it = rooms_.begin(); it != rooms_.end();) {
            bool any_alive = false;
            for (const Peer& p : it->second.peers) {
                if (p.occupied && (now_ms - p.last_seen_ms) < cfg_.room_idle_timeout_ms) {
                    any_alive = true;
                    break;
                }
            }
            if (!any_alive) {
                std::cout << "[room " << it->first << "] Idle timeout -> recycled\n";
                it = rooms_.erase(it);
            } else {
                ++it;
            }
        }
    }

    void send_room_state(net::MsgType type, uint32_t room_id, uint8_t slot, const sockaddr_in& dst) {
        std::array<uint8_t, net::kMaxPacketBytes> buf{};
        const size_t len = net::encode_room_state(
            net::RoomStateMsg{.type = type, .room_id = room_id, .player_slot = slot},
            buf);
        if (len > 0) {
            send_raw(std::span<const uint8_t>(buf.data(), len), dst);
        }
    }

    void send_raw(std::span<const uint8_t> data, const sockaddr_in& dst) {
        const ssize_t sent = ::sendto(sock_.get(),
                                      data.data(),
                                      data.size(),
                                      0,
                                      reinterpret_cast<const sockaddr*>(&dst),
                                      sizeof(dst));
        if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            std::cerr << "[WARN] sendto failed: " << std::strerror(errno) << "\n";
        }
    }

    ServerConfig cfg_;
    UniqueFd sock_;
    UniqueFd epoll_;
    std::unordered_map<uint32_t, Room> rooms_;
    std::priority_queue<DelayedPacket, std::vector<DelayedPacket>, std::greater<>> delayed_queue_;
    std::mt19937 rng_;
    uint64_t delay_seq_ = 0;
    uint64_t packets_relayed_ = 0;
    uint64_t packets_dropped_ = 0;
};

} // namespace

int main(int argc, char** argv) {
    ServerConfig cfg{};
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--port" && i + 1 < argc) {
            cfg.port = static_cast<uint16_t>(std::stoul(argv[++i]));
        } else if (arg == "--delay-ms" && i + 1 < argc) {
            cfg.delay_ms = static_cast<uint32_t>(std::stoul(argv[++i]));
        } else if (arg == "--jitter-ms" && i + 1 < argc) {
            cfg.jitter_ms = static_cast<uint32_t>(std::stoul(argv[++i]));
        } else if (arg == "--loss-pct" && i + 1 < argc) {
            cfg.loss_pct = std::stod(argv[++i]);
        } else if (arg == "--idle-sec" && i + 1 < argc) {
            cfg.room_idle_timeout_ms = static_cast<uint64_t>(std::stoull(argv[++i])) * 1000;
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: relay_server [--port 9000] [--delay-ms 0] [--jitter-ms 0] "
                         "[--loss-pct 0] [--idle-sec 30]\n";
            return 0;
        }
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    try {
        RelayServer server(cfg);
        server.run();
    } catch (const std::exception& ex) {
        std::cerr << "[ERROR] " << ex.what() << "\n";
        return 1;
    }
    return 0;
}
