#include "transport.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <pwd.h>
#include <poll.h>
#include <sys/event.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <random>
#include <thread>
#include <unordered_map>

extern "C" void proxy_resolver_bypass(int);
extern "C" ssize_t proxy_system_sendto_nc(int, const void *, size_t, int, const sockaddr *, socklen_t) __asm("_sendto$NOCANCEL");
extern "C" ssize_t proxy_system_recvfrom_nc(int, void *, size_t, int, sockaddr *, socklen_t *) __asm("_recvfrom$NOCANCEL");

namespace proxy {
namespace {
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
struct System {
  // dyld excludes bindings in the interposer's own image. dlsym, in contrast,
  // returns the interposed address and would recurse back into the shim.
  decltype(&::socket) socket = &::socket;
  decltype(&::bind) bind = &::bind;
  decltype(&::listen) listen = &::listen;
  decltype(&::accept) accept = &::accept;
  decltype(&::connect) connect = &::connect;
  decltype(&::close) close = &::close;
  decltype(&::fcntl) fcntl = &::fcntl;
  decltype(&::open) open = &::open;
  decltype(&::read) read = &::read;
  decltype(&::write) write = &::write;
  // libc send/recv delegate to another image's sendto/recvfrom bindings,
  // which would re-enter the hook. These are direct kernel syscall imports.
  decltype(&::send) send = [](int fd, const void *bytes, size_t count, int flags) {
    return proxy_system_sendto_nc(fd, bytes, count, flags, nullptr, 0);
  };
  decltype(&::recv) recv = [](int fd, void *bytes, size_t count, int flags) {
    return proxy_system_recvfrom_nc(fd, bytes, count, flags, nullptr, nullptr);
  };
  decltype(&::sendto) sendto = &proxy_system_sendto_nc;
  decltype(&::recvmsg) recvmsg = &::recvmsg;
  decltype(&::getaddrinfo) getaddrinfo = &::getaddrinfo;
  decltype(&::freeaddrinfo) freeaddrinfo = &::freeaddrinfo;
  decltype(&::getsockname) getsockname = &::getsockname;
  decltype(&::getpeername) getpeername = &::getpeername;
};
System &sys() { static auto *s = new System; return *s; }
struct Config {
  std::string host;
  uint16_t port = 0;
  bool valid = false;
  bool operator==(const Config &other) const {
    return host == other.host && port == other.port && valid == other.valid;
  }
};
struct Flow {
  std::atomic<bool> cancelled{false};
  int local = -1, client = -1, upstream = -1, control = -1;
  ~Flow() {
    for (int fd : {local, client, upstream, control}) if (fd >= 0) sys().close(fd);
  }
};
struct Engine {
  std::mutex lock;
  Config config;
  std::atomic<uint64_t> epoch{1};
  std::atomic<bool> stopped{false};
  std::atomic<unsigned> count{0};
  std::atomic<unsigned> broker_connections{0};
  std::vector<std::weak_ptr<Flow>> flows;
  std::unordered_map<std::string, std::shared_ptr<Flow>> udp;
  std::once_flag once;
  std::string file;
  bool probe = false;
  int listener = -1;
  uint16_t port = 0;
};
Engine &engine() { static auto *e = new Engine; return *e; }
Config snapshot() { auto &e = engine(); std::lock_guard<std::mutex> hold(e.lock); return e.config; }
void diagnostic(const char *message) {
  const char *enabled = std::getenv("ROBLOX_PROXY_DEBUG");
  if (enabled && !strcmp(enabled, "1")) sys().write(STDERR_FILENO, message, strlen(message));
}
std::string endpoint(const sockaddr_storage &address) {
  char ip[INET6_ADDRSTRLEN]{}; uint16_t port = 0;
  if (address.ss_family == AF_INET) {
    const auto &a = reinterpret_cast<const sockaddr_in &>(address);
    inet_ntop(AF_INET, &a.sin_addr, ip, sizeof(ip)); port = ntohs(a.sin_port);
  } else if (address.ss_family == AF_INET6) {
    const auto &a = reinterpret_cast<const sockaddr_in6 &>(address);
    inet_ntop(AF_INET6, &a.sin6_addr, ip, sizeof(ip)); port = ntohs(a.sin6_port);
  }
  return std::to_string(address.ss_family) + ":" + ip + ":" + std::to_string(port);
}
Config read_config() {
  Config result;
  if (engine().probe) return result;
  int fd = sys().open(engine().file.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return result;
  struct stat info{}; std::string value;
  if (fstat(fd, &info) || !S_ISREG(info.st_mode) || info.st_size < 1 || info.st_size > 4096) { sys().close(fd); return result; }
  char buffer[4097]; ssize_t n;
  while (value.size() < sizeof(buffer) && (n = sys().read(fd, buffer, sizeof(buffer) - value.size())) > 0) value.append(buffer, n);
  sys().close(fd);
  if (n < 0 || value.empty() || value.size() > 4096) return result;
  auto first = value.find_first_not_of(" \t\r\n"), last = value.find_last_not_of(" \t\r\n");
  if (first == std::string::npos) return result;
  value = value.substr(first, last - first + 1);
  std::string host, service;
  if (value[0] == '[') {
    auto end = value.find(']');
    if (end == std::string::npos || end + 1 >= value.size() || value[end + 1] != ':') return result;
    host = value.substr(1, end - 1); service = value.substr(end + 2);
    in6_addr ip{}; if (inet_pton(AF_INET6, host.c_str(), &ip) != 1) return result;
  } else {
    auto split = value.rfind(':');
    if (split == std::string::npos || value.find(':') != split) return result;
    host = value.substr(0, split); service = value.substr(split + 1);
    if (host.empty() || host.size() > 253) return result;
    for (unsigned char c : host) if (!std::isalnum(c) && c != '.' && c != '-') return result;
  }
  if (service.empty() || service.size() > 5) return result;
  unsigned port = 0;
  for (char c : service) { if (c < '0' || c > '9') return result; port = port * 10 + c - '0'; }
  if (!port || port > 65535) return result;
  result.host = host; result.port = port; result.valid = true; return result;
}
void nonblocking(int fd) { sys().fcntl(fd, F_SETFL, sys().fcntl(fd, F_GETFL) | O_NONBLOCK); }
int new_socket(int family, int type) {
  int fd = sys().socket(family, type, 0);
  if (fd >= 0) {
    sys().fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (type == SOCK_STREAM) { int one = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)); }
    nonblocking(fd);
  }
  return fd;
}
int local_socket(int family, int type, sockaddr_storage *address, socklen_t *length) {
  int fd = new_socket(family, type); if (fd < 0) return -1;
  sockaddr_storage local{}; socklen_t size = 0;
  if (family == AF_INET6) {
    auto &a = reinterpret_cast<sockaddr_in6 &>(local); a.sin6_len = sizeof(a); a.sin6_family = AF_INET6;
    a.sin6_addr = in6addr_loopback; size = sizeof(a);
  } else {
    auto &a = reinterpret_cast<sockaddr_in &>(local); a.sin_len = sizeof(a); a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); size = sizeof(a);
  }
  if (sys().bind(fd, reinterpret_cast<sockaddr *>(&local), size) ||
      (type == SOCK_STREAM && sys().listen(fd, 8))) { sys().close(fd); return -1; }
  size = sizeof(local);
  if (sys().getsockname(fd, reinterpret_cast<sockaddr *>(&local), &size)) { sys().close(fd); return -1; }
  if (address) *address = local; if (length) *length = size;
  return fd;
}
bool alive(const std::shared_ptr<Flow> &flow, uint64_t epoch) {
  return !flow->cancelled && !engine().stopped && engine().epoch == epoch;
}
bool wait_fd(int fd, short events, Time deadline, const std::shared_ptr<Flow> &flow, uint64_t epoch) {
  while (alive(flow, epoch) && Clock::now() < deadline) {
    pollfd event{fd, events, 0};
    int result = poll(&event, 1, std::max(0, std::min(100, (int)std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count())));
    if (result > 0) return event.revents & (events | POLLERR | POLLHUP);
    if (result < 0 && errno != EINTR) return false;
  }
  return false;
}
bool transfer(int fd, void *bytes, size_t size, bool writing, Time deadline, const std::shared_ptr<Flow> &flow, uint64_t epoch) {
  size_t offset = 0;
  while (offset < size && alive(flow, epoch)) {
    ssize_t n = writing ? sys().send(fd, (char *)bytes + offset, size - offset, 0)
                        : sys().recv(fd, (char *)bytes + offset, size - offset, 0);
    if (n > 0) offset += n;
    else if (!n) return false;
    else if (errno == EINTR) continue;
    else if (errno != EAGAIN && errno != EWOULDBLOCK) return false;
    else if (!wait_fd(fd, writing ? POLLOUT : POLLIN, deadline, flow, epoch)) return false;
  }
  return offset == size && alive(flow, epoch);
}
bool address_bytes(const Address &address, std::vector<uint8_t> &bytes) {
  if (!address.host.empty()) {
    if (address.host.size() > 255) return false;
    bytes.push_back(3); bytes.push_back(address.host.size());
    bytes.insert(bytes.end(), address.host.begin(), address.host.end());
  } else if (address.addr.ss_family == AF_INET) {
    bytes.push_back(1); const auto &a = reinterpret_cast<const sockaddr_in &>(address.addr);
    const auto *p = reinterpret_cast<const uint8_t *>(&a.sin_addr); bytes.insert(bytes.end(), p, p + 4);
  } else if (address.addr.ss_family == AF_INET6) {
    bytes.push_back(4); const auto &a = reinterpret_cast<const sockaddr_in6 &>(address.addr);
    const auto *p = reinterpret_cast<const uint8_t *>(&a.sin6_addr); bytes.insert(bytes.end(), p, p + 16);
  } else return false;
  bytes.push_back(address.port >> 8); bytes.push_back(address.port & 255); return true;
}
bool parse_address(const uint8_t *bytes, size_t size, Address &address, size_t &used) {
  if (!size) return false; address = Address{}; used = 0;
  size_t n = bytes[0] == 1 ? 4 : bytes[0] == 4 ? 16 : bytes[0] == 3 && size >= 2 ? bytes[1] : 0;
  size_t start = bytes[0] == 3 ? 2 : 1;
  if (!n || start + n + 2 > size) return false;
  address.port = (bytes[start + n] << 8) | bytes[start + n + 1];
  if (bytes[0] == 3) {
    address.host.assign(reinterpret_cast<const char *>(bytes + start), n);
    if (address.host.find('\0') != std::string::npos) return false;
  } else if (bytes[0] == 1) {
    auto &a = reinterpret_cast<sockaddr_in &>(address.addr); a.sin_len = sizeof(a); a.sin_family = AF_INET;
    a.sin_port = htons(address.port); memcpy(&a.sin_addr, bytes + start, 4); address.len = sizeof(a);
  } else {
    auto &a = reinterpret_cast<sockaddr_in6 &>(address.addr); a.sin6_len = sizeof(a); a.sin6_family = AF_INET6;
    a.sin6_port = htons(address.port); memcpy(&a.sin6_addr, bytes + start, 16); address.len = sizeof(a);
  }
  used = start + n + 2; return true;
}
bool read_address(int fd, Address &address, Time deadline, const std::shared_ptr<Flow> &flow, uint64_t epoch) {
  uint8_t type;
  if (!transfer(fd, &type, 1, false, deadline, flow, epoch)) return false;
  std::vector<uint8_t> bytes{type}; size_t n;
  if (type == 3) {
    uint8_t length; if (!transfer(fd, &length, 1, false, deadline, flow, epoch) || !length) return false;
    bytes.push_back(length); n = length;
  } else if (type == 1 || type == 4) n = type == 1 ? 4 : 16;
  else return false;
  size_t offset = bytes.size(); bytes.resize(offset + n + 2);
  if (!transfer(fd, bytes.data() + offset, n + 2, false, deadline, flow, epoch)) return false;
  size_t used; return parse_address(bytes.data(), bytes.size(), address, used);
}
struct ResolverScope {
  ResolverScope() { proxy_resolver_bypass(1); }
  ~ResolverScope() { proxy_resolver_bypass(0); }
};
int proxy_connection(const Config &config, Time deadline, const std::shared_ptr<Flow> &flow, uint64_t epoch) {
  if (!config.valid || !alive(flow, epoch)) return -1;
  addrinfo hints{}; hints.ai_socktype = SOCK_STREAM; hints.ai_family = AF_UNSPEC;
  addrinfo *addresses = nullptr;
  {
    ResolverScope scope;
    if (sys().getaddrinfo(config.host.c_str(), std::to_string(config.port).c_str(), &hints, &addresses)) {
      diagnostic("[RobloxProxy] Proxy DNS lookup failed.\n"); return -1;
    }
  }
  int connected = -1;
  for (auto *a = addresses; a && alive(flow, epoch) && Clock::now() < deadline; a = a->ai_next) {
    int fd = new_socket(a->ai_family, SOCK_STREAM); if (fd < 0) continue;
    int result = sys().connect(fd, a->ai_addr, a->ai_addrlen);
    if (result && errno == EINPROGRESS && wait_fd(fd, POLLOUT, deadline, flow, epoch)) {
      int error = 0; socklen_t length = sizeof(error);
      result = getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) || error;
    }
    if (!result && alive(flow, epoch)) {
      diagnostic(a->ai_family == AF_INET6 ? "[RobloxProxy] Proxy TCP connected over IPv6.\n" : "[RobloxProxy] Proxy TCP connected over IPv4.\n");
      connected = fd; break;
    }
    sys().close(fd);
  }
  sys().freeaddrinfo(addresses);
  if (connected < 0) { diagnostic("[RobloxProxy] Proxy TCP connection failed.\n"); return -1; }
  uint8_t greeting[]{5, 1, 0}, reply[2];
  if (!transfer(connected, greeting, sizeof(greeting), true, deadline, flow, epoch) ||
      !transfer(connected, reply, sizeof(reply), false, deadline, flow, epoch) || reply[0] != 5 || reply[1] != 0) {
    diagnostic("[RobloxProxy] SOCKS authentication negotiation failed.\n"); sys().close(connected); return -1;
  }
  return connected;
}
bool request(int fd, uint8_t command, const Address &target, Address &bound, Time deadline,
             const std::shared_ptr<Flow> &flow, uint64_t epoch) {
  std::vector<uint8_t> bytes{5, command, 0};
  if (!address_bytes(target, bytes) || !transfer(fd, bytes.data(), bytes.size(), true, deadline, flow, epoch)) return false;
  uint8_t reply[3];
  return transfer(fd, reply, sizeof(reply), false, deadline, flow, epoch) &&
         reply[0] == 5 && reply[1] == 0 && reply[2] == 0 && read_address(fd, bound, deadline, flow, epoch);
}
std::shared_ptr<Flow> new_flow() {
  auto &e = engine();
  if (e.count.fetch_add(1) >= 256) { e.count--; errno = ENOBUFS; return {}; }
  auto flow = std::shared_ptr<Flow>(new Flow, [](Flow *value) { delete value; engine().count--; });
  std::lock_guard<std::mutex> hold(e.lock);
  e.flows.erase(std::remove_if(e.flows.begin(), e.flows.end(), [](const auto &item) { return item.expired(); }), e.flows.end());
  e.flows.emplace_back(flow); return flow;
}
} // namespace

bool encode(const Address &address, std::vector<uint8_t> &bytes) {
  bytes.insert(bytes.end(), {0, 0, 0}); return address_bytes(address, bytes);
}
bool decode(const uint8_t *bytes, size_t size, Address &address, size_t &header) {
  if (size < 4 || bytes[0] || bytes[1] || bytes[2]) return false;
  size_t used; if (!parse_address(bytes + 3, size - 3, address, used)) return false;
  header = used + 3; return true;
}
bool configured() { return snapshot().valid && !engine().stopped; }
uint64_t generation() { return engine().epoch; }

namespace {
void relay_tcp(const std::shared_ptr<Flow> &flow, uint64_t epoch) {
  int fds[2]{flow->client, flow->upstream};
  std::vector<uint8_t> buffers[2]; bool eof[2]{false, false}, half_closed[2]{false, false};
  for (auto &buffer : buffers) buffer.reserve(65536);
  while (alive(flow, epoch)) {
    if (eof[0] && eof[1] && buffers[0].empty() && buffers[1].empty()) break;
    pollfd events[2]{{fds[0], 0, 0}, {fds[1], 0, 0}};
    for (int i = 0; i < 2; ++i) {
      if (!eof[i] && buffers[i].size() < 65536) events[i].events |= POLLIN;
      if (!buffers[1 - i].empty()) events[i].events |= POLLOUT;
      if (eof[1 - i] && buffers[1 - i].empty() && !half_closed[i]) {
        shutdown(fds[i], SHUT_WR); half_closed[i] = true;
      }
    }
    if (poll(events, 2, 100) < 0) { if (errno == EINTR) continue; break; }
    bool error = false;
    for (int i = 0; i < 2; ++i) {
      if (events[i].revents & POLLNVAL) { error = true; break; }
      auto &out = buffers[1 - i];
      if ((events[i].revents & POLLOUT) && !out.empty()) {
        ssize_t n = sys().send(fds[i], out.data(), out.size(), 0);
        if (n > 0) out.erase(out.begin(), out.begin() + n);
        else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) { error = true; break; }
      }
      if (!eof[i] && (events[i].revents & (POLLIN | POLLHUP | POLLERR)) && buffers[i].size() < 65536) {
        uint8_t bytes[8192];
        ssize_t n = sys().recv(fds[i], bytes, std::min(sizeof(bytes), 65536 - buffers[i].size()), 0);
        if (n > 0) buffers[i].insert(buffers[i].end(), bytes, bytes + n);
        else if (!n) eof[i] = true;
        else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) { error = true; break; }
      }
    }
    if (error) break;
  }
}
void tcp_worker(const std::shared_ptr<Flow> &flow, Address target, bool socks, uint64_t epoch) {
  Time deadline = Clock::now() + std::chrono::seconds(5);
  if (flow->local >= 0) {
    if (!wait_fd(flow->local, POLLIN, deadline, flow, epoch)) return;
    flow->client = sys().accept(flow->local, nullptr, nullptr);
    sys().close(flow->local); flow->local = -1;
    if (flow->client < 0) return;
  }
  int one = 1; setsockopt(flow->client, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)); nonblocking(flow->client);
  if (socks) {
    uint8_t hello[2];
    if (!transfer(flow->client, hello, sizeof(hello), false, deadline, flow, epoch) || hello[0] != 5 || !hello[1]) return;
    std::vector<uint8_t> methods(hello[1]);
    if (!transfer(flow->client, methods.data(), methods.size(), false, deadline, flow, epoch)) return;
    bool supported = std::find(methods.begin(), methods.end(), 0) != methods.end();
    uint8_t reply[]{5, static_cast<uint8_t>(supported ? 0 : 255)};
    if (!transfer(flow->client, reply, sizeof(reply), true, deadline, flow, epoch) || !supported) return;
    uint8_t command[3];
    if (!transfer(flow->client, command, sizeof(command), false, deadline, flow, epoch) ||
        command[0] != 5 || command[1] != 1 || command[2] != 0 ||
        !read_address(flow->client, target, deadline, flow, epoch)) return;
  }
  auto config = snapshot();
  flow->upstream = proxy_connection(config, deadline, flow, epoch);
  Address bound;
  bool success = flow->upstream >= 0 && request(flow->upstream, 1, target, bound, deadline, flow, epoch);
  diagnostic(success ? "[RobloxProxy] SOCKS5 CONNECT ready.\n" : "[RobloxProxy] SOCKS5 CONNECT failed.\n");
  if (socks) {
    std::vector<uint8_t> reply{5, static_cast<uint8_t>(success ? 0 : 1), 0};
    if (success) address_bytes(bound, reply);
    else reply.insert(reply.end(), {1, 0, 0, 0, 0, 0, 0});
    if (!transfer(flow->client, reply.data(), reply.size(), true, deadline, flow, epoch)) return;
  }
  if (success) relay_tcp(flow, epoch);
}
void close_upstream(const std::shared_ptr<Flow> &flow) {
  for (int *fd : {&flow->upstream, &flow->control}) {
    if (*fd >= 0) { sys().close(*fd); *fd = -1; }
  }
}
bool private_ipv4(uint32_t ip) {
  return (ip >> 24) == 10 || (ip >> 20) == 0xac1 || (ip >> 16) == 0xc0a8;
}
bool public_ipv4(uint32_t ip) {
  return !private_ipv4(ip) && (ip >> 24) != 0 && (ip >> 24) != 127 &&
      (ip >> 16) != 0xa9fe && (ip >> 22) != 0x191 && (ip >> 24) < 224 &&
      (ip >> 8) != 0xc00000 && (ip >> 8) != 0xc00002 &&
      (ip >> 8) != 0xc05863 && (ip >> 17) != 0x6309 &&
      (ip >> 8) != 0xc63364 && (ip >> 8) != 0xcb0071;
}
bool normalize_nat_relay(Address &bound, const sockaddr_storage &peer, socklen_t length) {
  if (!bound.port || !bound.host.empty() || bound.addr.ss_family != AF_INET || peer.ss_family != AF_INET ||
      !private_ipv4(ntohl(reinterpret_cast<sockaddr_in &>(bound.addr).sin_addr.s_addr)) ||
      !public_ipv4(ntohl(reinterpret_cast<const sockaddr_in &>(peer).sin_addr.s_addr))) return false;
  // Some NATed servers advertise their private bind address. The relay
  // remains on the configured proxy, at its advertised UDP port.
  bound.addr = peer; bound.len = length;
  reinterpret_cast<sockaddr_in &>(bound.addr).sin_port = htons(bound.port);
  diagnostic("[RobloxProxy] Using the proxy's public UDP relay address.\n");
  return true;
}
bool relay_address(Address &bound, int control, const Config &config) {
  if (!bound.port) return false;
  if (!bound.host.empty()) {
    std::string a = bound.host, b = config.host;
    std::transform(a.begin(), a.end(), a.begin(), [](unsigned char c) { return std::tolower(c); });
    std::transform(b.begin(), b.end(), b.begin(), [](unsigned char c) { return std::tolower(c); });
    if (a != b) return false;
    // A relay named exactly like the proxy uses the already-connected proxy IP.
    bound.len = sizeof(bound.addr);
    if (sys().getpeername(control, reinterpret_cast<sockaddr *>(&bound.addr), &bound.len)) return false;
    bound.host.clear();
  } else {
    bool unspecified = false;
    if (bound.addr.ss_family == AF_INET) unspecified = reinterpret_cast<sockaddr_in &>(bound.addr).sin_addr.s_addr == 0;
    if (bound.addr.ss_family == AF_INET6) unspecified = IN6_IS_ADDR_UNSPECIFIED(&reinterpret_cast<sockaddr_in6 &>(bound.addr).sin6_addr);
    if (unspecified) {
      bound.len = sizeof(bound.addr);
      if (sys().getpeername(control, reinterpret_cast<sockaddr *>(&bound.addr), &bound.len)) return false;
    } else if (bound.addr.ss_family == AF_INET &&
               private_ipv4(ntohl(reinterpret_cast<sockaddr_in &>(bound.addr).sin_addr.s_addr))) {
      sockaddr_storage peer{}; socklen_t length = sizeof(peer);
      if (sys().getpeername(control, reinterpret_cast<sockaddr *>(&peer), &length)) return false;
      normalize_nat_relay(bound, peer, length);
    }
  }
  if (bound.addr.ss_family == AF_INET) reinterpret_cast<sockaddr_in &>(bound.addr).sin_port = htons(bound.port);
  else if (bound.addr.ss_family == AF_INET6) reinterpret_cast<sockaddr_in6 &>(bound.addr).sin6_port = htons(bound.port);
  else return false;
  return true;
}
struct Packet {
  std::vector<uint8_t> bytes;
  double arrival = 0;
};
double wall_time() {
  timeval time{}; gettimeofday(&time, nullptr);
  return time.tv_sec + time.tv_usec / 1000000.0;
}
bool udp_packet(int fd, std::vector<uint8_t> &bytes, sockaddr_storage &source, socklen_t &source_len, double &arrival) {
  bytes.resize(65535);
  iovec vector{bytes.data(), bytes.size()};
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(timeval))]{};
  msghdr message{}; message.msg_name = &source; message.msg_namelen = sizeof(source);
  message.msg_iov = &vector; message.msg_iovlen = 1;
  message.msg_control = control; message.msg_controllen = sizeof(control);
  ssize_t count = sys().recvmsg(fd, &message, MSG_DONTWAIT);
  if (count < 0) return false;
  bytes.resize(count); source_len = message.msg_namelen; arrival = 0;
  for (auto *header = CMSG_FIRSTHDR(&message); header; header = CMSG_NXTHDR(&message, header)) {
    if (header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_TIMESTAMP && header->cmsg_len >= CMSG_LEN(sizeof(timeval))) {
      timeval time{}; memcpy(&time, CMSG_DATA(header), sizeof(time)); arrival = time.tv_sec + time.tv_usec / 1000000.0;
    }
  }
  // A bridge with timestamping enabled must never make an old packet look new.
  if (!arrival) arrival = -1;
  return !(message.msg_flags & MSG_TRUNC);
}
void udp_worker(const std::shared_ptr<Flow> &flow) {
  uint64_t epoch = generation();
  sockaddr_storage client{}; socklen_t client_len = 0;
  std::deque<Packet> pending; size_t queued = 0;
  Address relay;
  Time retry = Clock::now(); unsigned backoff = 250;
  std::minstd_rand random(static_cast<unsigned>(flow->local ^ getpid()));
  while (!flow->cancelled && !engine().stopped) {
    if (generation() != epoch) {
      epoch = generation(); close_upstream(flow); pending.clear(); queued = 0; retry = Clock::now(); backoff = 250;
    }
    auto config = snapshot();
    for (int i = 0; i < 64; ++i) {
      std::vector<uint8_t> bytes; sockaddr_storage source{}; socklen_t source_len = 0; double arrival;
      if (!udp_packet(flow->local, bytes, source, source_len, arrival)) break;
      Address logical; size_t header = 0;
      auto age = wall_time() - arrival;
      if (!config.valid || age < 0 || age > 0.2 || !decode(bytes.data(), bytes.size(), logical, header)) continue;
      if (!client_len) { client = source; client_len = source_len; }
      if (endpoint(client) != endpoint(source)) continue;
      if (pending.size() >= 64 || queued + bytes.size() > 262144) continue;
      queued += bytes.size(); pending.push_back({std::move(bytes), arrival});
    }
    if (config.valid && flow->control < 0 && Clock::now() >= retry) {
      Time deadline = Clock::now() + std::chrono::seconds(5);
      flow->control = proxy_connection(config, deadline, flow, epoch);
      Address zero; sockaddr_storage peer{}; socklen_t peer_len = sizeof(peer);
      bool ipv6 = flow->control >= 0 && !sys().getpeername(flow->control, reinterpret_cast<sockaddr *>(&peer), &peer_len) && peer.ss_family == AF_INET6;
      if (ipv6) { auto &a = reinterpret_cast<sockaddr_in6 &>(zero.addr); a.sin6_len = sizeof(a); a.sin6_family = AF_INET6; zero.len = sizeof(a); }
      else { auto &a = reinterpret_cast<sockaddr_in &>(zero.addr); a.sin_len = sizeof(a); a.sin_family = AF_INET; zero.len = sizeof(a); }
      if (flow->control < 0 || !request(flow->control, 3, zero, relay, deadline, flow, epoch) || !relay_address(relay, flow->control, config)) {
        diagnostic("[RobloxProxy] UDP association failed; retrying.\n");
        close_upstream(flow); pending.clear(); queued = 0;
        retry = Clock::now() + std::chrono::milliseconds(std::min(5000U, backoff + random() % (backoff / 5 + 1)));
        backoff = std::min(5000U, backoff * 2);
      } else {
        flow->upstream = new_socket(relay.addr.ss_family, SOCK_DGRAM);
        if (flow->upstream < 0 || sys().connect(flow->upstream, reinterpret_cast<sockaddr *>(&relay.addr), relay.len)) {
          close_upstream(flow); pending.clear(); queued = 0; retry = Clock::now() + std::chrono::milliseconds(backoff);
        } else { diagnostic("[RobloxProxy] UDP association ready.\n"); backoff = 250; }
      }
    }
    while (!pending.empty()) {
      auto &packet = pending.front(); double age = wall_time() - packet.arrival;
      if (age < 0 || age > 0.2 || !config.valid || generation() != epoch) {
        queued -= packet.bytes.size(); pending.pop_front(); continue;
      }
      if (flow->upstream < 0) break;
      ssize_t sent = sys().send(flow->upstream, packet.bytes.data(), packet.bytes.size(), 0);
      if (sent >= 0) diagnostic("[RobloxProxy] UDP packet forwarded to relay.\n");
      if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
      queued -= packet.bytes.size(); pending.pop_front();
      if (sent < 0) { close_upstream(flow); retry = Clock::now(); break; }
    }
    pollfd events[3]{{flow->local, POLLIN, 0}, {flow->control, POLLIN, 0}, {flow->upstream, POLLIN, 0}};
    if (poll(events, 3, 50) < 0) { if (errno == EINTR) continue; break; }
    if (events[0].revents & (POLLERR | POLLHUP | POLLNVAL)) break;
    if (flow->upstream >= 0 && (events[2].revents & (POLLERR | POLLHUP | POLLNVAL))) {
      close_upstream(flow); pending.clear(); queued = 0;
      retry = Clock::now() + std::chrono::milliseconds(backoff); backoff = std::min(5000U, backoff * 2);
    }
    if (flow->control >= 0 && (events[1].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
      uint8_t byte; ssize_t count = sys().recv(flow->control, &byte, 1, MSG_PEEK);
      if (count == 0 || count > 0 || (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        close_upstream(flow); pending.clear(); queued = 0; retry = Clock::now();
      }
    }
    if (flow->upstream >= 0 && client_len && (events[2].revents & POLLIN)) {
      for (int i = 0; i < 64; ++i) {
        uint8_t bytes[65535]; ssize_t count = sys().recv(flow->upstream, bytes, sizeof(bytes), MSG_DONTWAIT);
        if (count >= 0) diagnostic("[RobloxProxy] UDP packet received from relay.\n");
        if (count < 0) break;
        Address source; size_t header;
        if (!decode(bytes, count, source, header) || generation() != epoch || !configured()) continue;
        sys().sendto(flow->local, bytes, count, 0, reinterpret_cast<sockaddr *>(&client), client_len);
      }
    }
  }
  close_upstream(flow);
}
} // namespace

int tcp_bridge(const Address &target, sockaddr_storage *local, socklen_t *length) {
  if (!local || !length) { errno = EFAULT; return -1; }
  *local = {}; *length = 0;
  if (!configured()) { errno = ENETUNREACH; return -1; }
  auto flow = new_flow(); if (!flow) return -1;
  int family = target.addr.ss_family == AF_INET6 ? AF_INET6 : AF_INET;
  sockaddr_storage address{}; socklen_t size = 0;
  flow->local = local_socket(family, SOCK_STREAM, &address, &size);
  if (flow->local < 0) return -1;
  auto epoch = generation();
  try { std::thread([flow, target, epoch] { tcp_worker(flow, target, false, epoch); }).detach(); }
  catch (...) { errno = ENOBUFS; return -1; }
  *local = address; *length = size;
  return 0;
}
int udp_bridge(int family, sockaddr_storage *local, socklen_t *length) {
  if (!local || !length) { errno = EFAULT; return -1; }
  *local = {}; *length = 0;
  if (!configured()) { errno = ENETUNREACH; return -1; }
  auto flow = new_flow(); if (!flow) return -1;
  sockaddr_storage address{}; socklen_t size = 0;
  flow->local = local_socket(family, SOCK_DGRAM, &address, &size);
  if (flow->local < 0) return -1;
  int one = 1;
  if (setsockopt(flow->local, SOL_SOCKET, SO_TIMESTAMP, &one, sizeof(one))) return -1;
  auto key = endpoint(address);
  { auto &e = engine(); std::lock_guard<std::mutex> hold(e.lock); e.udp.emplace(key, flow); }
  try { std::thread([flow] { udp_worker(flow); }).detach(); }
  catch (...) { auto &e = engine(); std::lock_guard<std::mutex> hold(e.lock); e.udp.erase(key); errno = ENOBUFS; return -1; }
  *local = address; *length = size;
  return 0;
}
void release_udp(const sockaddr_storage &local, socklen_t) {
  auto &e = engine(); std::shared_ptr<Flow> flow;
  { std::lock_guard<std::mutex> hold(e.lock); auto found = e.udp.find(endpoint(local));
    if (found != e.udp.end()) { flow = std::move(found->second); e.udp.erase(found); } }
  if (flow) flow->cancelled = true;
}

namespace {
std::string network_state() {
  ifaddrs *interfaces = nullptr; std::vector<std::string> addresses;
  if (getifaddrs(&interfaces)) return {};
  for (auto *p = interfaces; p; p = p->ifa_next) {
    if (!p->ifa_addr || !p->ifa_name) continue;
    char ip[INET6_ADDRSTRLEN]{};
    if (p->ifa_addr->sa_family == AF_INET) inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in *>(p->ifa_addr)->sin_addr, ip, sizeof(ip));
    else if (p->ifa_addr->sa_family == AF_INET6) inet_ntop(AF_INET6, &reinterpret_cast<sockaddr_in6 *>(p->ifa_addr)->sin6_addr, ip, sizeof(ip));
    else continue;
    addresses.push_back(std::string(p->ifa_name) + ":" + ip + ":" + std::to_string(p->ifa_flags));
  }
  freeifaddrs(interfaces); std::sort(addresses.begin(), addresses.end());
  std::string result; for (const auto &a : addresses) result += a + ";"; return result;
}
void monitor_config() {
  auto &e = engine();
  auto slash = e.file.rfind('/'); std::string parent = e.file.substr(0, slash);
  int directory = sys().open(parent.c_str(), O_EVTONLY | O_CLOEXEC), queue = kqueue();
  if (queue >= 0) {
    sys().fcntl(queue, F_SETFD, FD_CLOEXEC);
    if (directory >= 0) {
      struct kevent event; EV_SET(&event, directory, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE | NOTE_ATTRIB | NOTE_DELETE | NOTE_RENAME, 0, nullptr);
      if (kevent(queue, &event, 1, nullptr, 0, nullptr) < 0) { sys().close(queue); queue = -1; }
    }
  }
  auto network = network_state(); Time previous = Clock::now(); double previous_wall = wall_time();
  while (!e.stopped) {
    if (queue >= 0) { struct kevent event; timespec timeout{1, 0}; kevent(queue, nullptr, 0, &event, 1, &timeout); }
    else poll(nullptr, 0, 1000);
    auto config = read_config(); auto next_network = network_state();
    Time now = Clock::now(); double current_wall = wall_time();
    double elapsed = std::chrono::duration<double>(now - previous).count();
    bool wake = elapsed > 5 || std::abs(current_wall - previous_wall - elapsed) > 3;
    previous = now; previous_wall = current_wall;
    bool changed;
    {
      std::lock_guard<std::mutex> hold(e.lock);
      changed = !(config == e.config) || next_network != network || wake;
      if (changed) { e.config = config; e.epoch++; }
    }
    network = next_network;
    if (changed) {
      const char message[] = "[RobloxProxy] Network or configuration changed; reconnecting.\n";
      sys().write(STDERR_FILENO, message, sizeof(message) - 1);
    }
  }
  if (queue >= 0) sys().close(queue); if (directory >= 0) sys().close(directory);
}
void socks_listener() {
  auto &e = engine();
  while (!e.stopped) {
    pollfd event{e.listener, POLLIN, 0};
    if (poll(&event, 1, 100) <= 0) continue;
    if (event.revents & (POLLERR | POLLNVAL | POLLHUP)) break;
    int client = sys().accept(e.listener, nullptr, nullptr); if (client < 0) continue;
    e.broker_connections++;
    auto flow = new_flow(); if (!flow) { sys().close(client); continue; }
    flow->client = client; auto epoch = generation();
    try { std::thread([flow, epoch] { tcp_worker(flow, Address{}, true, epoch); }).detach(); }
    catch (...) {}
  }
  sys().close(e.listener);
}
} // namespace

extern "C" unsigned proxy_probe_broker_connections() { return engine().broker_connections.load(); }
extern "C" unsigned proxy_native_port() { return start(); }

#ifdef PROXY_TESTING
extern "C" bool proxy_test_normalize_nat(Address *bound, const sockaddr_storage *peer, socklen_t length) {
  return bound && peer && normalize_nat_relay(*bound, *peer, length);
}
#endif

uint16_t start() {
  auto &e = engine();
  std::call_once(e.once, [&e] {
    const char *probe = std::getenv("ROBLOX_PROXY_PROBE");
    e.probe = probe && !strcmp(probe, "1");
    const char *test_file = nullptr;
#ifdef PROXY_TESTING
    test_file = std::getenv("ROBLOX_PROXY_FILE");
#endif
    if (test_file && *test_file) e.file = test_file;
    else {
      passwd record{}, *user = nullptr; char buffer[16384];
      if (getpwuid_r(getuid(), &record, buffer, sizeof(buffer), &user) || !user || !user->pw_dir) return;
      e.file = std::string(user->pw_dir) + "/.proxy";
    }
    e.config = read_config();
    sockaddr_storage address{}; socklen_t length = 0;
    e.listener = local_socket(AF_INET, SOCK_STREAM, &address, &length);
    if (e.listener < 0) return;
    e.port = ntohs(reinterpret_cast<sockaddr_in &>(address).sin_port);
    char value[16]; snprintf(value, sizeof(value), "%u", e.port); setenv("ROBLOX_PROXY_PORT", value, 1);
    try {
      std::thread(monitor_config).detach(); std::thread(socks_listener).detach();
    } catch (...) { e.stopped = true; sys().close(e.listener); e.listener = -1; e.port = 0; unsetenv("ROBLOX_PROXY_PORT"); }
  });
  return e.port;
}
void stop() {
  auto &e = engine(); e.stopped = true; e.epoch++;
  std::lock_guard<std::mutex> hold(e.lock);
  for (auto &item : e.flows) if (auto flow = item.lock()) flow->cancelled = true;
  e.udp.clear();
}

} // namespace proxy
