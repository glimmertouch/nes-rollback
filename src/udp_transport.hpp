#pragma once

#include <cstddef>
#include <cstdint>
#include <netinet/in.h>
#include <span>
#include <string>

// 非阻塞 UDP 客户端 Socket 的极简 RAII 封装
class UdpTransport {
public:
    UdpTransport(const std::string& server_ip, uint16_t server_port);
    ~UdpTransport();

    UdpTransport(const UdpTransport&) = delete;
    UdpTransport& operator=(const UdpTransport&) = delete;
    UdpTransport(UdpTransport&& other) noexcept;
    UdpTransport& operator=(UdpTransport&& other) noexcept;

    bool send(std::span<const uint8_t> data) noexcept;

    // 非阻塞读取一个 UDP 报文；若内核缓冲为空（EAGAIN）返回 0
    size_t recv(std::span<uint8_t> buf) noexcept;

private:
    int fd_ = -1;
    sockaddr_in server_addr_{};
};
