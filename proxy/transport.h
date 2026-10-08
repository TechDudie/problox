#pragma once

#include <sys/socket.h>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace proxy {

struct Address {
  sockaddr_storage addr{};
  socklen_t len = 0;
  std::string host;
  uint16_t port = 0;
};

// All returned endpoints are loopback sockets owned by the transport workers.
uint16_t start();
bool configured();
uint64_t generation();
int tcp_bridge(const Address& destination, sockaddr_storage* local, socklen_t* len);
int udp_bridge(int family, sockaddr_storage* local, socklen_t* len);
void release_udp(const sockaddr_storage& local, socklen_t len);
void stop();

// Append/parse a complete, unfragmented RFC 1928 UDP header.
bool encode(const Address& address, std::vector<uint8_t>& output);
bool decode(const uint8_t* data, size_t size, Address& address, size_t& header_len);

}  // namespace proxy
