#include "udp_transport.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>

UdpTransport::UdpTransport(const std::string& server_ip, uint16_t server_port) {
    fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd_ < 0) {
        throw std::runtime_error(std::string("socket() failed: ") + std::strerror(errno));
    }

    const int flags = ::fcntl(fd_, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd_, F_SETFL, flags | O_NONBLOCK) < 0) {
        const int err = errno;
        ::close(fd_);
        fd_ = -1;
        throw std::runtime_error(std::string("fcntl(O_NONBLOCK) failed: ") + std::strerror(err));
    }

    server_addr_.sin_family = AF_INET;
    server_addr_.sin_port = htons(server_port);
    if (::inet_pton(AF_INET, server_ip.c_str(), &server_addr_.sin_addr) != 1) {
        ::close(fd_);
        fd_ = -1;
        throw std::runtime_error("Invalid IPv4 address: " + server_ip);
    }
}

UdpTransport::~UdpTransport() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

UdpTransport::UdpTransport(UdpTransport&& other) noexcept
    : fd_(other.fd_), server_addr_(other.server_addr_) {
    other.fd_ = -1;
}

UdpTransport& UdpTransport::operator=(UdpTransport&& other) noexcept {
    if (this != &other) {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = other.fd_;
        server_addr_ = other.server_addr_;
        other.fd_ = -1;
    }
    return *this;
}

bool UdpTransport::send(std::span<const uint8_t> data) noexcept {
    if (fd_ < 0 || data.empty()) {
        return false;
    }
    const ssize_t sent = ::sendto(fd_,
                                  data.data(),
                                  data.size(),
                                  0,
                                  reinterpret_cast<const sockaddr*>(&server_addr_),
                                  sizeof(server_addr_));
    return sent == static_cast<ssize_t>(data.size());
}

size_t UdpTransport::recv(std::span<uint8_t> buf) noexcept {
    if (fd_ < 0 || buf.empty()) {
        return 0;
    }
    while (true) {
        const ssize_t n = ::recvfrom(fd_, buf.data(), buf.size(), 0, nullptr, nullptr);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return 0;
            }
            if (errno == EINTR) {
                continue;
            }
            return 0;
        }
        return static_cast<size_t>(n);
    }
}
