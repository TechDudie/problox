// App-local Darwin socket interposition. Internet sockets remain real kernel
// sockets, attached to loopback bridges; only the bridge may contact the proxy.
#include "transport.h"
#include <arpa/inet.h>
#include <dispatch/dispatch.h>
#include <dns_sd.h>
#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cctype>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Own-image imported bindings bypass dyld's interposition. On Darwin dlsym,
// including RTLD_NEXT, can return the replacement again and recurse forever.
extern "C" int system_close_nc(int) __asm("_close$NOCANCEL");
extern "C" int system_connect_nc(int,const sockaddr*,socklen_t) __asm("_connect$NOCANCEL");
extern "C" int system_fcntl_nc(int,int,...) __asm("_fcntl$NOCANCEL");
extern "C" ssize_t system_read_nc(int,void*,size_t) __asm("_read$NOCANCEL");
extern "C" ssize_t system_write_nc(int,const void*,size_t) __asm("_write$NOCANCEL");
extern "C" ssize_t system_recvfrom_nc(int,void*,size_t,int,sockaddr*,socklen_t*) __asm("_recvfrom$NOCANCEL");
extern "C" ssize_t system_sendto_nc(int,const void*,size_t,int,const sockaddr*,socklen_t) __asm("_sendto$NOCANCEL");
extern "C" ssize_t system_recvmsg_nc(int,msghdr*,int) __asm("_recvmsg$NOCANCEL");
extern "C" ssize_t system_sendmsg_nc(int,const msghdr*,int) __asm("_sendmsg$NOCANCEL");

namespace {
#define RAW(name) static constexpr auto real_##name = &::name

using proxy::Address;
// dyld installs interposition before libSystem's own malloc initializer. No
// registry, C++ allocation, or transport state may be touched by those calls.
std::atomic<bool> shim_ready{false};
std::atomic<unsigned> probe_observations{0};
thread_local unsigned resolver_bypass=0;
bool ready(){return shim_ready.load(std::memory_order_acquire);}
bool local_name(const char *node) {
    if(!node)return false;
    const char name[]="localhost";
    for(size_t i=0;i<sizeof(name)-1;++i) {
        if(!node[i] || ((static_cast<unsigned char>(node[i])|0x20)!=name[i]))return false;
    }
    return node[9]==0 || (node[9]=='.' && node[10]==0);
}
bool numeric_name(const char *node) {
    if(!node)return false;
    in_addr v4{};in6_addr v6{};
    return inet_pton(AF_INET,node,&v4)==1 || inet_pton(AF_INET6,node,&v6)==1;
}

struct SocketState {
    int family = AF_UNSPEC, type = 0;
    std::mutex lock;
    bool proxied = false, connected = false, has_local = false;
    Address peer;
    sockaddr_storage relay{}, local{};
    socklen_t relay_len = 0, local_len = 0;
    uint64_t udp_generation = 0;
    ~SocketState() {
        if (type == SOCK_DGRAM && relay_len) proxy::release_udp(relay, relay_len);
    }
};
struct Registry {
    std::mutex lock;
    std::unordered_map<int,std::shared_ptr<SocketState>> sockets;
};
Registry &registry() { static auto *r = new Registry; return *r; }

std::shared_ptr<SocketState> state(int fd) {
    if(!ready())return {};
    // Roblox's mimalloc initializes thread-local heaps by reading /dev/urandom.
    // Reject files and IPC before allocating or locking socket metadata: the
    // app's operator new can otherwise re-enter this function during allocation.
    RAW(getsockopt); RAW(getsockname);
    int type = 0; socklen_t len = sizeof(type);
    if (real_getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len)) return {};
    sockaddr_storage local{}; len = sizeof(local);
    if (real_getsockname(fd, reinterpret_cast<sockaddr*>(&local), &len)) return {};
    if (local.ss_family != AF_INET && local.ss_family != AF_INET6) return {};
    auto &r = registry();
    std::lock_guard<std::mutex> guard(r.lock);
    auto it = r.sockets.find(fd);
    if (it != r.sockets.end()) return it->second;
    auto s = std::make_shared<SocketState>(); s->family = local.ss_family; s->type = type;
    r.sockets.emplace(fd, s); return s;
}

bool ipv4_loopback(uint32_t address) {
    uint32_t host = ntohl(address);
#ifdef PROXY_TESTING
    if (host == 0x7f000002) return false;
#endif
    return (host >> 24) == 127;
}
bool ip_address(const sockaddr *a, socklen_t len);
bool local_address(const sockaddr *address, socklen_t len) {
    if (!address || len < offsetof(sockaddr,sa_family)+sizeof(sa_family_t)) return false;
    if (address->sa_family == AF_UNIX || address->sa_family == AF_UNSPEC) return true;
#ifdef PROXY_TESTING
    // Test-only ports let unprivileged fixtures run entirely on normal
    // loopback addresses while leaving broker and bridge sockets untouched.
    if (ip_address(address,len)) {
        auto port=ntohs(address->sa_family==AF_INET?reinterpret_cast<const sockaddr_in*>(address)->sin_port:reinterpret_cast<const sockaddr_in6*>(address)->sin6_port);
        for(const char *name:{"ROBLOX_PROXY_TEST_TCP_PORT","ROBLOX_PROXY_TEST_UDP_PORT","ROBLOX_PROXY_TEST_PROXY_PORT"}) {
            const char *value=std::getenv(name);
            if(value && std::strtoul(value,nullptr,10)==port)return false;
        }
    }
#endif
    if (address->sa_family == AF_INET && len >= sizeof(sockaddr_in))
        return ipv4_loopback(reinterpret_cast<const sockaddr_in*>(address)->sin_addr.s_addr);
    if (address->sa_family == AF_INET6 && len >= sizeof(sockaddr_in6)) {
        auto &v = reinterpret_cast<const sockaddr_in6*>(address)->sin6_addr;
        if (IN6_IS_ADDR_LOOPBACK(&v)) return true;
        if (IN6_IS_ADDR_V4MAPPED(&v)) { uint32_t ip; std::memcpy(&ip, v.s6_addr+12, 4); return ipv4_loopback(ip); }
    }
    return false;
}
bool ip_address(const sockaddr *a, socklen_t len) {
    return a && len >= offsetof(sockaddr,sa_family)+sizeof(sa_family_t) && ((a->sa_family == AF_INET && len >= sizeof(sockaddr_in)) ||
                 (a->sa_family == AF_INET6 && len >= sizeof(sockaddr_in6)));
}
bool unsafe_peer_address(const sockaddr *address,socklen_t len) {
    return ip_address(address,len) && !local_address(address,len);
}

struct Names {
    std::mutex lock;
    std::unordered_map<std::string,uint32_t> ids;
    std::unordered_map<uint32_t,std::string> hosts;
    std::unordered_set<addrinfo*> allocations;
    uint32_t next = 1;
};
Names &names() { static auto *n = new Names; return *n; }
std::string canonical(std::string host) {
    std::transform(host.begin(), host.end(), host.begin(), [](unsigned char c){return static_cast<char>(std::tolower(c));});
    if (!host.empty() && host.back() == '.') host.pop_back();
    return host;
}
uint32_t hostname_id(const std::string &host) {
    auto &n=names(); std::lock_guard<std::mutex> guard(n.lock);
    auto it=n.ids.find(host); if(it!=n.ids.end()) return it->second;
    if(n.next >= 131071) return 0; // Never recycle an address while the app can retain it.
    auto id=n.next++; n.ids.emplace(host,id); n.hosts.emplace(id,host); return id;
}
Address synthetic(const std::string &host, int family, uint16_t port) {
    Address out; out.host=host; out.port=port;
    uint32_t id=hostname_id(host); if(!id) return out;
    if(family==AF_INET6) {
        auto *a=reinterpret_cast<sockaddr_in6*>(&out.addr);
        a->sin6_len=sizeof(*a); a->sin6_family=AF_INET6; a->sin6_port=htons(port);
        a->sin6_addr.s6_addr[0]=0xfd; a->sin6_addr.s6_addr[1]=0x7d;
        a->sin6_addr.s6_addr[2]=0x50; a->sin6_addr.s6_addr[3]=0x58;
        uint32_t net=htonl(id); std::memcpy(a->sin6_addr.s6_addr+12,&net,4); out.len=sizeof(*a);
    } else {
        auto *a=reinterpret_cast<sockaddr_in*>(&out.addr);
        a->sin_len=sizeof(*a); a->sin_family=AF_INET; a->sin_port=htons(port);
        a->sin_addr.s_addr=htonl(0xc6120000+id); out.len=sizeof(*a);
    }
    return out;
}
std::string hostname_for(const sockaddr *a) {
    if(!ready())return {};
    uint32_t id=0;
    if(a->sa_family==AF_INET) {
        auto ip=ntohl(reinterpret_cast<const sockaddr_in*>(a)->sin_addr.s_addr);
        if((ip&0xfffe0000)==0xc6120000) id=ip-0xc6120000;
    } else if(a->sa_family==AF_INET6) {
        auto &ip=reinterpret_cast<const sockaddr_in6*>(a)->sin6_addr;
        const unsigned char prefix[12]={0xfd,0x7d,0x50,0x58,0,0,0,0,0,0,0,0};
        if(!std::memcmp(ip.s6_addr,prefix,12)) { std::memcpy(&id,ip.s6_addr+12,4); id=ntohl(id); }
        else if(IN6_IS_ADDR_V4MAPPED(&ip)) { sockaddr_in v4{};v4.sin_family=AF_INET;std::memcpy(&v4.sin_addr,ip.s6_addr+12,4);return hostname_for(reinterpret_cast<sockaddr*>(&v4)); }
    }
    if(!id) return {};
    auto &n=names(); std::lock_guard<std::mutex> guard(n.lock);
    auto it=n.hosts.find(id); return it==n.hosts.end()?std::string():it->second;
}
Address destination(const sockaddr *a, socklen_t len) {
    Address out; if(!ip_address(a,len)) return out;
    out.len=a->sa_family==AF_INET?sizeof(sockaddr_in):sizeof(sockaddr_in6);
    std::memcpy(&out.addr,a,out.len); out.host=hostname_for(a);
    out.port=ntohs(a->sa_family==AF_INET?reinterpret_cast<const sockaddr_in*>(a)->sin_port:reinterpret_cast<const sockaddr_in6*>(a)->sin6_port);
    return out;
}
void copy_address(const sockaddr_storage &address, socklen_t len, sockaddr *out, socklen_t *out_len) {
    if(!out_len) return;
    if(out && *out_len) std::memcpy(out,&address,std::min(*out_len,len));
    *out_len=len;
}
bool same_address(const sockaddr_storage &a, const sockaddr_storage &b) {
    if(a.ss_family!=b.ss_family) return false;
    if(a.ss_family==AF_INET) {
        auto &aa=*reinterpret_cast<const sockaddr_in*>(&a), &bb=*reinterpret_cast<const sockaddr_in*>(&b);
        return aa.sin_port==bb.sin_port && aa.sin_addr.s_addr==bb.sin_addr.s_addr;
    }
    if(a.ss_family==AF_INET6) {
        auto &aa=*reinterpret_cast<const sockaddr_in6*>(&a), &bb=*reinterpret_cast<const sockaddr_in6*>(&b);
        return aa.sin6_port==bb.sin6_port && !std::memcmp(&aa.sin6_addr,&bb.sin6_addr,16);
    }
    return false;
}
void save_local(int fd, SocketState &s) {
    RAW(getsockname); s.local_len=sizeof(s.local);
    s.has_local=!real_getsockname(fd,reinterpret_cast<sockaddr*>(&s.local),&s.local_len);
}
void save_assigned_port(int fd, SocketState &s) {
    RAW(getsockname);sockaddr_storage actual{};socklen_t len=sizeof(actual);
    if(!s.has_local || real_getsockname(fd,reinterpret_cast<sockaddr*>(&actual),&len))return;
    if(s.family==AF_INET)reinterpret_cast<sockaddr_in*>(&s.local)->sin_port=reinterpret_cast<sockaddr_in*>(&actual)->sin_port;
    if(s.family==AF_INET6)reinterpret_cast<sockaddr_in6*>(&s.local)->sin6_port=reinterpret_cast<sockaddr_in6*>(&actual)->sin6_port;
}
int ensure_udp(SocketState &s) {
    if(s.relay_len) return 0;
    if(proxy::udp_bridge(s.family,&s.relay,&s.relay_len)) return -1;
    s.proxied=true;s.udp_generation=proxy::generation(); return 0;
}
int flush_udp_generation(int fd,SocketState &s) {
    uint64_t current=proxy::generation();if(s.udp_generation==current)return 0;
    using Receive=ssize_t(*)(int,void*,size_t,int,sockaddr*,socklen_t*);
    static constexpr Receive real=&system_recvfrom_nc;
    unsigned char packet[65535];int saved=errno;
    // Bound work per call; retrying callers finish draining unusually large
    // socket buffers before any packet can be accepted in the new epoch.
    for(unsigned n=0;n<1024;++n) {
        if(real(fd,packet,sizeof(packet),MSG_DONTWAIT,nullptr,nullptr)>=0)continue;
        if(errno==EAGAIN || errno==EWOULDBLOCK || errno==EINVAL || errno==ENOTCONN) {
            s.udp_generation=current;errno=saved;return 0;
        }
        if(errno==EINTR)continue;
        return -1;
    }
    errno=EAGAIN;return -1;
}

using Connect = int(*)(int,const sockaddr*,socklen_t);
int connect_socket(int fd,const sockaddr *a,socklen_t len,Connect real) {
    if(ip_address(a,len) && !local_address(a,len))probe_observations.fetch_or(1,std::memory_order_relaxed);
    auto s=state(fd);
    if(!a)return real(fd,a,len);
    if(!s) {
        if(ip_address(a,len) && !local_address(a,len)){errno=ENETUNREACH;return -1;}
        return real(fd,a,len);
    }
    std::lock_guard<std::mutex> guard(s->lock);
    if(a->sa_family==AF_UNSPEC && s->type==SOCK_DGRAM) {
        int result=real(fd,a,len); if(!result) {s->connected=false;s->peer=Address{};} return result;
    }
    if(local_address(a,len)) {
        int result=real(fd,a,len); if(!result) {s->connected=true;s->peer=destination(a,len);s->proxied=false;} return result;
    }
    if(!ip_address(a,len)) {errno=EAFNOSUPPORT;return -1;}
    if(s->type!=SOCK_STREAM && s->type!=SOCK_DGRAM) {errno=EPROTONOSUPPORT;return -1;}
    if(s->type==SOCK_STREAM && s->proxied) {errno=EISCONN;return -1;}
    Address target=destination(a,len);
    if(s->type==SOCK_DGRAM) {
        if(ensure_udp(*s)) return -1;
        if(flush_udp_generation(fd,*s))return -1;
        if(!s->has_local) save_local(fd,*s);
        int result=real(fd,reinterpret_cast<sockaddr*>(&s->relay),s->relay_len);
        if(!result || errno==EINPROGRESS) {s->connected=true;s->peer=target; s->proxied=true;save_assigned_port(fd,*s);}
        return result;
    }
    sockaddr_storage relay{}; socklen_t relay_len=0;
    if(proxy::tcp_bridge(target,&relay,&relay_len)) return -1;
    save_local(fd,*s);
    int result=real(fd,reinterpret_cast<sockaddr*>(&relay),relay_len);
    if(!result || errno==EINPROGRESS || errno==EALREADY) {
        s->relay=relay;s->relay_len=relay_len;s->peer=target;s->connected=true;s->proxied=true;
        // Keep the real assigned port, but don't disclose the local bridge as an
        // Internet endpoint to native modules.
        save_assigned_port(fd,*s);
    }
    return result;
}

bool unsafe_unbridged_peer(int fd,const std::shared_ptr<SocketState> &s) {
    (void)s;
    RAW(getpeername); sockaddr_storage peer{};socklen_t len=sizeof(peer);
    if(real_getpeername(fd,reinterpret_cast<sockaddr*>(&peer),&len)) return false;
    // AF_SYSTEM kernel control sockets and other local system protocols are
    // IPC. Only IP peers can constitute an unbridged TCP/UDP destination.
    return unsafe_peer_address(reinterpret_cast<sockaddr*>(&peer),len);
}
bool checked_iov(const iovec *iov,int count,size_t &total) {
    total=0;
    if(count<0 || count>1024) {errno=EMSGSIZE;return false;}
    if(count && !iov) {errno=EFAULT;return false;}
    for(int i=0;i<count;++i) {
        if(iov[i].iov_len && !iov[i].iov_base) {errno=EFAULT;return false;}
        if(iov[i].iov_len>std::numeric_limits<ssize_t>::max()-total) {errno=EINVAL;return false;}
        total+=iov[i].iov_len;
    }
    return true;
}
using SendMsg=ssize_t(*)(int,const msghdr*,int);
ssize_t send_message(int fd,const msghdr *msg,int flags,SendMsg real) {
    auto s=state(fd);if(!msg)return real(fd,msg,flags);
    if(!s) {
        if((msg->msg_name && ip_address(reinterpret_cast<const sockaddr*>(msg->msg_name),msg->msg_namelen) &&
            !local_address(reinterpret_cast<const sockaddr*>(msg->msg_name),msg->msg_namelen)) || unsafe_unbridged_peer(fd,s)) {
            probe_observations.fetch_or(2,std::memory_order_relaxed);errno=ENETUNREACH;return -1;
        }
        return real(fd,msg,flags);
    }
    std::lock_guard<std::mutex> guard(s->lock);
    if(s->type!=SOCK_DGRAM) {
        if(unsafe_unbridged_peer(fd,s) || (msg->msg_name && !local_address(reinterpret_cast<const sockaddr*>(msg->msg_name),msg->msg_namelen) && !s->proxied)) {errno=ENETUNREACH;return -1;}
        return real(fd,msg,flags);
    }
    const sockaddr *to=reinterpret_cast<const sockaddr*>(msg->msg_name);
    if(to && local_address(to,msg->msg_namelen)) return real(fd,msg,flags);
    Address target;
    if(to) {
        if(!ip_address(to,msg->msg_namelen)) {errno=EAFNOSUPPORT;return -1;}
        probe_observations.fetch_or(2,std::memory_order_relaxed);
        // Darwin rejects app-supplied destinations on connected UDP sockets.
        if(s->connected){errno=EISCONN;return -1;}
        target=destination(to,msg->msg_namelen);
    } else {
        if(!s->connected) {
            RAW(getpeername);sockaddr_storage peer{};socklen_t len=sizeof(peer);
            if(real_getpeername(fd,reinterpret_cast<sockaddr*>(&peer),&len)) return real(fd,msg,flags);
            if(local_address(reinterpret_cast<sockaddr*>(&peer),len)) return real(fd,msg,flags);
            target=destination(reinterpret_cast<sockaddr*>(&peer),len);
        } else {
            if(!s->proxied) return real(fd,msg,flags);
            target=s->peer;
        }
    }
    probe_observations.fetch_or(2,std::memory_order_relaxed);
    if(ensure_udp(*s)) return -1;
    if(flush_udp_generation(fd,*s))return -1;
    if(!proxy::configured()) {errno=ENETUNREACH;return -1;}
    size_t total=0;if(!checked_iov(msg->msg_iov,msg->msg_iovlen,total))return -1;
    std::vector<uint8_t> packet;
    if(!proxy::encode(target,packet) || packet.size()>65507 || total>65507-packet.size()) {errno=EMSGSIZE;return -1;}
    packet.reserve(packet.size()+total);
    for(int i=0;i<msg->msg_iovlen;++i) {
        auto *data=reinterpret_cast<const uint8_t*>(msg->msg_iov[i].iov_base);
        if(msg->msg_iov[i].iov_len)packet.insert(packet.end(),data,data+msg->msg_iov[i].iov_len);
    }
    iovec v{packet.data(),packet.size()};msghdr relay{};relay.msg_iov=&v;relay.msg_iovlen=1;
    // Darwin forbids addressed sends on connected UDP sockets, including an
    // address identical to the kernel peer. The logical destination is already
    // in the SOCKS header; only unconnected fds need the loopback endpoint here.
    if(!s->connected) {relay.msg_name=&s->relay;relay.msg_namelen=s->relay_len;}
    auto result=real(fd,&relay,flags);
    if(result<0)return result;
    if(static_cast<size_t>(result)!=packet.size()) {errno=EIO;return -1;}
    return static_cast<ssize_t>(total);
}
using RecvMsg=ssize_t(*)(int,msghdr*,int);
ssize_t receive_message(int fd,msghdr *msg,int flags,RecvMsg real) {
    auto s=state(fd);if(!s || !msg || s->type!=SOCK_DGRAM)return real(fd,msg,flags);
    // Never hold socket metadata locks across blocking reads: another thread
    // must be able to send, connect, or close the same UDP socket.
    sockaddr_storage relay{};socklen_t relay_len=0;uint64_t receive_generation=0;
    {
        std::lock_guard<std::mutex> guard(s->lock);
        relay=s->relay;relay_len=s->relay_len;
        if(relay_len && flush_udp_generation(fd,*s))return -1;
        receive_generation=s->udp_generation;
    }
    if(!relay_len)return real(fd,msg,flags);
    size_t capacity=0;if(!checked_iov(msg->msg_iov,msg->msg_iovlen,capacity))return -1;
    if(msg->msg_controllen && !msg->msg_control){errno=EFAULT;return -1;}
    std::vector<uint8_t> packet(65535);
    const socklen_t control_capacity=msg->msg_controllen;
    std::vector<uint8_t> controls(std::min<socklen_t>(control_capacity,65536));
    for(unsigned attempt=0;attempt<32;++attempt) {
        sockaddr_storage from{}; iovec v{packet.data(),packet.size()};msghdr input{};
        input.msg_name=&from;input.msg_namelen=sizeof(from);input.msg_iov=&v;input.msg_iovlen=1;
        input.msg_control=controls.empty()?nullptr:controls.data();input.msg_controllen=controls.size();
        auto result=real(fd,&input,flags & ~MSG_TRUNC);
        if(result<0)return result;
        if(receive_generation!=proxy::generation()) {
            if(flags&MSG_PEEK)real(fd,&input,(flags&~(MSG_PEEK|MSG_TRUNC))|MSG_DONTWAIT);
            std::lock_guard<std::mutex> guard(s->lock);
            if(flush_udp_generation(fd,*s))return -1;
            receive_generation=s->udp_generation;
            continue;
        }
        size_t header=0;Address logical;
        bool through_relay=relay_len && same_address(from,relay);
        bool valid=through_relay?proxy::decode(packet.data(),result,logical,header):local_address(reinterpret_cast<sockaddr*>(&from),input.msg_namelen);
        if(valid && through_relay && !logical.host.empty()) {
            logical=synthetic(canonical(logical.host),s->family,logical.port);
            valid=logical.len!=0;
        }
        if(valid && through_relay) {
            std::lock_guard<std::mutex> guard(s->lock);
            if(s->proxied && s->connected) {
                if(!s->peer.host.empty()) {
                    // The relay resolves domain destinations; the app retains
                    // our synthetic resolver answer as its connected peer.
                    valid=logical.port==s->peer.port;
                    if(valid)logical=s->peer;
                } else {
                    // Connected UDP normally admits packets only from its peer.
                    // Normalize IPv4-mapped IPv6 before comparing addresses.
                    Address compare=logical,peer=s->peer;
                    auto normalize=[](Address &address) {
                        if(address.addr.ss_family!=AF_INET6)return;
                        auto *a=reinterpret_cast<sockaddr_in6*>(&address.addr);
                        if(!IN6_IS_ADDR_V4MAPPED(&a->sin6_addr))return;
                        sockaddr_in v4{};v4.sin_len=sizeof(v4);v4.sin_family=AF_INET;v4.sin_port=a->sin6_port;
                        std::memcpy(&v4.sin_addr,a->sin6_addr.s6_addr+12,4);address.addr={};std::memcpy(&address.addr,&v4,sizeof(v4));address.len=sizeof(v4);
                    };
                    normalize(compare);normalize(peer);valid=same_address(compare.addr,peer.addr);
                    if(valid)logical=s->peer;
                }
            } else if(s->family==AF_INET6 && logical.addr.ss_family==AF_INET) {
                auto v4=*reinterpret_cast<sockaddr_in*>(&logical.addr);
                logical.addr={};auto *v6=reinterpret_cast<sockaddr_in6*>(&logical.addr);
                v6->sin6_len=sizeof(*v6);v6->sin6_family=AF_INET6;v6->sin6_port=v4.sin_port;
                v6->sin6_addr.s6_addr[10]=0xff;v6->sin6_addr.s6_addr[11]=0xff;std::memcpy(v6->sin6_addr.s6_addr+12,&v4.sin_addr,4);logical.len=sizeof(*v6);
            }
        }
        if(!valid) {
            // A peek must not pin a malformed datagram forever.
            if(flags & MSG_PEEK) real(fd,&input,(flags & ~(MSG_PEEK|MSG_TRUNC))|MSG_DONTWAIT);
            continue;
        }
        size_t payload=static_cast<size_t>(result)-header, copied=std::min(capacity,payload),offset=0;
        for(int i=0;i<msg->msg_iovlen && offset<copied;++i) {
            auto n=std::min(msg->msg_iov[i].iov_len,copied-offset);
            if(n)std::memcpy(msg->msg_iov[i].iov_base,packet.data()+header+offset,n);offset+=n;
        }
        if(msg->msg_name) {
            if(through_relay)copy_address(logical.addr,logical.len,reinterpret_cast<sockaddr*>(msg->msg_name),&msg->msg_namelen);
            else copy_address(from,input.msg_namelen,reinterpret_cast<sockaddr*>(msg->msg_name),&msg->msg_namelen);
        } else msg->msg_namelen=0;
        msg->msg_controllen=0;msg->msg_flags=input.msg_flags & ~MSG_TRUNC;
        if(!through_relay) {
            if(input.msg_controllen)std::memcpy(msg->msg_control,controls.data(),input.msg_controllen);
            msg->msg_controllen=input.msg_controllen;
        } else {
            // Routing/ECN metadata belongs to the loopback transport. Socket
            // receive timestamps still describe delivery to the app correctly.
            size_t used=0;
            for(auto *c=CMSG_FIRSTHDR(&input);c;c=CMSG_NXTHDR(&input,c)) {
                if(c->cmsg_level!=SOL_SOCKET || (c->cmsg_type!=SCM_TIMESTAMP && c->cmsg_type!=SCM_TIMESTAMP_MONOTONIC))continue;
                size_t space=CMSG_SPACE(c->cmsg_len-CMSG_LEN(0));
                if(used+space>control_capacity){msg->msg_flags|=MSG_CTRUNC;continue;}
                std::memcpy(static_cast<uint8_t*>(msg->msg_control)+used,c,c->cmsg_len);
                if(space>c->cmsg_len)std::memset(static_cast<uint8_t*>(msg->msg_control)+used+c->cmsg_len,0,space-c->cmsg_len);
                used+=space;
            }
            msg->msg_controllen=used;
        }
        if(payload>capacity)msg->msg_flags|=MSG_TRUNC;
        return static_cast<ssize_t>(copied);
    }
    errno=EAGAIN;return -1;
}

bool external_hostname(const char *node) {
    if(resolver_bypass)return false;
    if(!node || !*node)return false;
    in_addr v4{};in6_addr v6{};
    if(inet_pton(AF_INET,node,&v4)==1 || inet_pton(AF_INET6,node,&v6)==1)return false;
    auto h=canonical(node);
    // Only machine-local names can invoke the platform resolver. .local could
    // make mDNSResponder send multicast outside this process, so it is proxied.
    return h!="localhost";
}
int synthetic_lookup(const char *node,const char *service,const addrinfo *hints,addrinfo **result) {
    if(!result)return EAI_FAIL;*result=nullptr;
    if(!proxy::configured())return EAI_AGAIN;
    std::string host=canonical(node);if(host.empty() || host.size()>255)return EAI_NONAME;
    int family=hints?hints->ai_family:AF_UNSPEC;
    if(family!=AF_UNSPEC && family!=AF_INET && family!=AF_INET6)return EAI_FAMILY;
    if(hints && (hints->ai_flags&AI_NUMERICHOST))return EAI_NONAME;
    RAW(getaddrinfo); RAW(freeaddrinfo);
    addrinfo local_hints{};if(hints)local_hints=*hints;
    local_hints.ai_family=AF_INET;local_hints.ai_flags=AI_NUMERICHOST | (local_hints.ai_flags&AI_NUMERICSERV);
    addrinfo *templates=nullptr;int code=real_getaddrinfo("127.0.0.1",service,&local_hints,&templates);
    if(code)return code;
    addrinfo *head=nullptr,**tail=&head;
    for(auto *t=templates;t;t=t->ai_next) {
        for(int f:{AF_INET,AF_INET6}) {
            if(family!=AF_UNSPEC && family!=f)continue;
            auto port=ntohs(reinterpret_cast<sockaddr_in*>(t->ai_addr)->sin_port);
            auto address=synthetic(host,f,port);if(!address.len){code=EAI_MEMORY;break;}
            auto *a=static_cast<addrinfo*>(std::calloc(1,sizeof(addrinfo)));
            if(!a){code=EAI_MEMORY;break;}
            a->ai_addr=static_cast<sockaddr*>(std::malloc(address.len));
            if(!a->ai_addr){std::free(a);code=EAI_MEMORY;break;}
            std::memcpy(a->ai_addr,&address.addr,address.len);
            a->ai_addrlen=address.len;a->ai_family=f;a->ai_socktype=t->ai_socktype;a->ai_protocol=t->ai_protocol;
            a->ai_flags=hints?hints->ai_flags:0;
            if(!head && hints && (hints->ai_flags&AI_CANONNAME))a->ai_canonname=strdup(host.c_str());
            *tail=a;tail=&a->ai_next;
        }
        if(code)break;
    }
    real_freeaddrinfo(templates);
    if(code) {
        while(head){auto *next=head->ai_next;std::free(head->ai_addr);std::free(head->ai_canonname);std::free(head);head=next;}
        return code;
    }
    auto &n=names();{std::lock_guard<std::mutex> guard(n.lock);for(auto *p=head;p;p=p->ai_next)n.allocations.insert(p);}
    *result=head;return 0;
}
} // namespace

extern "C" int rproxy_socket(int family,int type,int protocol) {
    RAW(socket);
    if((family==AF_INET || family==AF_INET6) && type!=SOCK_STREAM && type!=SOCK_DGRAM) {errno=EPROTONOSUPPORT;return -1;}
    if(!ready())return real_socket(family,type,protocol);
    auto &r=registry();std::lock_guard<std::mutex> guard(r.lock);
    int fd=real_socket(family,type,protocol);
    if(fd>=0 && (family==AF_INET || family==AF_INET6)) {
        auto s=std::make_shared<SocketState>();s->family=family;s->type=type;r.sockets[fd]=s;
    }
    return fd;
}
extern "C" int rproxy_connect(int fd,const sockaddr *a,socklen_t len) {RAW(connect);return connect_socket(fd,a,len,real_connect);}
extern "C" int rproxy_connect_nc(int fd,const sockaddr *a,socklen_t len) {
    static constexpr Connect real=&system_connect_nc;return connect_socket(fd,a,len,real);
}
extern "C" int rproxy_connectx(int fd,const sa_endpoints_t *endpoints,sae_associd_t association,unsigned flags,
                              const iovec *iov,unsigned count,size_t *written,sae_connid_t *connection) {
    RAW(connectx);
    if(!endpoints || !endpoints->sae_dstaddr || local_address(endpoints->sae_dstaddr,endpoints->sae_dstaddrlen))
        return real_connectx(fd,endpoints,association,flags,iov,count,written,connection);
    if(written)*written=0;
    if(endpoints->sae_srcaddr) {
        RAW(bind);if(real_bind(fd,endpoints->sae_srcaddr,endpoints->sae_srcaddrlen))return -1;
    }
    // Fast-open's Internet data never goes to connectx's destination directly.
    int result=rproxy_connect(fd,endpoints->sae_dstaddr,endpoints->sae_dstaddrlen);
    if(connection)*connection=SAE_CONNID_ANY;
    if(result<0)return result;
    if(count) {
        msghdr msg{};msg.msg_iov=const_cast<iovec*>(iov);msg.msg_iovlen=count;
        RAW(sendmsg);auto sent=send_message(fd,&msg,0,real_sendmsg);
        if(sent<0)return -1;if(written)*written=sent;
    }
    return 0;
}
extern "C" int rproxy_getpeername(int fd,sockaddr *address,socklen_t *len) {
    RAW(getpeername);auto s=state(fd);if(!s)return real_getpeername(fd,address,len);
    std::lock_guard<std::mutex> guard(s->lock);
    if(s->proxied && s->connected) {
        if(!address || !len){errno=EFAULT;return -1;}
        sockaddr_storage actual{};socklen_t actual_len=sizeof(actual);
        if(real_getpeername(fd,reinterpret_cast<sockaddr*>(&actual),&actual_len))return -1;
        copy_address(s->peer.addr,s->peer.len,address,len);return 0;
    }
    return real_getpeername(fd,address,len);
}
extern "C" int rproxy_getsockname(int fd,sockaddr *address,socklen_t *len) {
    RAW(getsockname);auto s=state(fd);if(!s)return real_getsockname(fd,address,len);
    std::lock_guard<std::mutex> guard(s->lock);
    if(s->proxied && s->has_local) {if(!address || !len){errno=EFAULT;return -1;}copy_address(s->local,s->local_len,address,len);return 0;}
    return real_getsockname(fd,address,len);
}
extern "C" ssize_t rproxy_sendmsg(int fd,const msghdr *msg,int flags) {RAW(sendmsg);return send_message(fd,msg,flags,real_sendmsg);}
extern "C" ssize_t rproxy_recvmsg(int fd,msghdr *msg,int flags) {RAW(recvmsg);return receive_message(fd,msg,flags,real_recvmsg);}
extern "C" ssize_t rproxy_sendmsg_nc(int fd,const msghdr *msg,int flags) {
    static constexpr SendMsg real=&system_sendmsg_nc;return send_message(fd,msg,flags,real);
}
extern "C" ssize_t rproxy_recvmsg_nc(int fd,msghdr *msg,int flags) {
    static constexpr RecvMsg real=&system_recvmsg_nc;return receive_message(fd,msg,flags,real);
}
extern "C" ssize_t rproxy_sendto(int fd,const void *data,size_t size,int flags,const sockaddr *to,socklen_t len) {
    iovec v{const_cast<void*>(data),size};msghdr msg{};msg.msg_name=const_cast<sockaddr*>(to);msg.msg_namelen=len;msg.msg_iov=&v;msg.msg_iovlen=1;
    return rproxy_sendmsg(fd,&msg,flags);
}
extern "C" ssize_t rproxy_sendto_nc(int fd,const void *data,size_t size,int flags,const sockaddr *to,socklen_t len) {
    iovec v{const_cast<void*>(data),size};msghdr msg{};msg.msg_name=const_cast<sockaddr*>(to);msg.msg_namelen=len;msg.msg_iov=&v;msg.msg_iovlen=1;
    return rproxy_sendmsg_nc(fd,&msg,flags);
}
extern "C" ssize_t rproxy_recvfrom(int fd,void *data,size_t size,int flags,sockaddr *from,socklen_t *len) {
    iovec v{data,size};msghdr msg{};msg.msg_name=from;msg.msg_namelen=len?*len:0;msg.msg_iov=&v;msg.msg_iovlen=1;
    if(from && !len){errno=EFAULT;return -1;}auto n=rproxy_recvmsg(fd,&msg,flags);if(n>=0 && len)*len=msg.msg_namelen;return n;
}
extern "C" ssize_t rproxy_recvfrom_nc(int fd,void *data,size_t size,int flags,sockaddr *from,socklen_t *len) {
    iovec v{data,size};msghdr msg{};msg.msg_name=from;msg.msg_namelen=len?*len:0;msg.msg_iov=&v;msg.msg_iovlen=1;
    if(from && !len){errno=EFAULT;return -1;}auto n=rproxy_recvmsg_nc(fd,&msg,flags);if(n>=0 && len)*len=msg.msg_namelen;return n;
}
extern "C" ssize_t rproxy_send(int fd,const void *data,size_t size,int flags) {return rproxy_sendto(fd,data,size,flags,nullptr,0);}
extern "C" ssize_t rproxy_recv(int fd,void *data,size_t size,int flags) {return rproxy_recvfrom(fd,data,size,flags,nullptr,nullptr);}
extern "C" ssize_t rproxy_read(int fd,void *data,size_t size) {
    RAW(read);auto s=state(fd);if(s && s->type==SOCK_DGRAM)return rproxy_recv(fd,data,size,0);return real_read(fd,data,size);
}
extern "C" ssize_t rproxy_read_nc(int fd,void *data,size_t size) {
    static constexpr auto real=&system_read_nc;auto s=state(fd);
    if(s && s->type==SOCK_DGRAM)return rproxy_recvfrom_nc(fd,data,size,0,nullptr,nullptr);return real(fd,data,size);
}
extern "C" ssize_t rproxy_write(int fd,const void *data,size_t size) {
    RAW(write);auto s=state(fd);if(s && s->type==SOCK_DGRAM)return rproxy_send(fd,data,size,0);
    if(unsafe_unbridged_peer(fd,s)){errno=ENETUNREACH;return -1;}return real_write(fd,data,size);
}
extern "C" ssize_t rproxy_write_nc(int fd,const void *data,size_t size) {
    static constexpr auto real=&system_write_nc;auto s=state(fd);
    if(s && s->type==SOCK_DGRAM)return rproxy_sendto_nc(fd,data,size,0,nullptr,0);
    if(unsafe_unbridged_peer(fd,s)){errno=ENETUNREACH;return -1;}return real(fd,data,size);
}
extern "C" ssize_t rproxy_readv(int fd,const iovec *iov,int count) {
    RAW(readv);auto s=state(fd);if(s && s->type==SOCK_DGRAM){msghdr msg{};msg.msg_iov=const_cast<iovec*>(iov);msg.msg_iovlen=count;return rproxy_recvmsg(fd,&msg,0);}return real_readv(fd,iov,count);
}
extern "C" ssize_t rproxy_writev(int fd,const iovec *iov,int count) {
    RAW(writev);auto s=state(fd);if(s && s->type==SOCK_DGRAM){msghdr msg{};msg.msg_iov=const_cast<iovec*>(iov);msg.msg_iovlen=count;return rproxy_sendmsg(fd,&msg,0);}
    if(unsafe_unbridged_peer(fd,s)){errno=ENETUNREACH;return -1;}return real_writev(fd,iov,count);
}

// Public SDKs omit these Darwin batch-message APIs.
// Layout/semantics: apple-oss-distributions/xnu/bsd/sys/socket_private.h.
struct ProxyMsgHdrX {
    void *msg_name;socklen_t msg_namelen;iovec *msg_iov;int msg_iovlen;
    void *msg_control;socklen_t msg_controllen;int msg_flags;size_t msg_datalen;
};
extern "C" ssize_t system_sendmsg_x(int,const ProxyMsgHdrX*,unsigned,int) __asm("_sendmsg_x");
extern "C" ssize_t system_recvmsg_x(int,const ProxyMsgHdrX*,unsigned,int) __asm("_recvmsg_x");
extern "C" ssize_t rproxy_sendmsg_x(int fd,const ProxyMsgHdrX *messages,unsigned count,int flags) {
    static constexpr auto real=&system_sendmsg_x;auto s=state(fd);
    if(!s || s->type!=SOCK_DGRAM) {
        if(unsafe_unbridged_peer(fd,s)){errno=ENETUNREACH;return -1;}
        return real(fd,messages,count,flags);
    }
    if(!messages || !count || (flags&~MSG_DONTWAIT)){errno=EINVAL;return -1;}
    unsigned done=0;
    for(;done<count;++done) {
        const auto &m=messages[done];msghdr msg{};msg.msg_name=m.msg_name;msg.msg_namelen=m.msg_namelen;msg.msg_iov=m.msg_iov;msg.msg_iovlen=m.msg_iovlen;
        msg.msg_control=m.msg_control;msg.msg_controllen=m.msg_controllen;
        if(rproxy_sendmsg(fd,&msg,flags)<0)break;
    }
    return done?static_cast<ssize_t>(done):-1;
}
extern "C" ssize_t rproxy_recvmsg_x(int fd,const ProxyMsgHdrX *messages,unsigned count,int flags) {
    static constexpr auto real=&system_recvmsg_x;auto s=state(fd);
    if(!s || s->type!=SOCK_DGRAM)return real(fd,messages,count,flags);
    if(!messages || !count || (flags&~MSG_DONTWAIT)){errno=EINVAL;return -1;}
    unsigned done=0;
    for(;done<count;++done) {
        auto &m=const_cast<ProxyMsgHdrX&>(messages[done]);msghdr msg{};msg.msg_name=m.msg_name;msg.msg_namelen=m.msg_namelen;msg.msg_iov=m.msg_iov;msg.msg_iovlen=m.msg_iovlen;
        msg.msg_control=m.msg_control;msg.msg_controllen=m.msg_controllen;
        auto bytes=rproxy_recvmsg(fd,&msg,flags|(done?MSG_DONTWAIT:0));if(bytes<0)break;
        m.msg_namelen=msg.msg_namelen;m.msg_controllen=msg.msg_controllen;m.msg_flags=msg.msg_flags;m.msg_datalen=bytes;
        if(msg.msg_flags&MSG_TRUNC){++done;break;}
    }
    return done?static_cast<ssize_t>(done):-1;
}

using Close=int(*)(int);
int close_socket(int fd,Close real) {
    if(!ready() || !state(fd))return real(fd);
    auto &r=registry();std::shared_ptr<SocketState> old;
    int result;
    {
        std::lock_guard<std::mutex> guard(r.lock);
        result=real(fd);
        if(!result || errno==EINTR) {auto it=r.sockets.find(fd);if(it!=r.sockets.end()){old=std::move(it->second);r.sockets.erase(it);}}
    }
    return result;
}
extern "C" int rproxy_close(int fd){RAW(close);return close_socket(fd,real_close);}
extern "C" int rproxy_close_nc(int fd){static constexpr Close real=&system_close_nc;return close_socket(fd,real);}
extern "C" int system_guarded_close(int,const uint64_t*) __asm("_guarded_close_np");
extern "C" int rproxy_guarded_close(int fd,const uint64_t *guard) {
    static constexpr auto real=&system_guarded_close;
    if(!ready() || !state(fd))return real(fd,guard);
    auto &r=registry();std::shared_ptr<SocketState> old;int result;
    {std::lock_guard<std::mutex> hold(r.lock);result=real(fd,guard);if(!result){auto it=r.sockets.find(fd);if(it!=r.sockets.end()){old=std::move(it->second);r.sockets.erase(it);}}}
    return result;
}
extern "C" int rproxy_dup(int fd) {
    RAW(dup);if(!ready())return real_dup(fd);
    state(fd);auto &r=registry();std::lock_guard<std::mutex> guard(r.lock);
    auto found=r.sockets.find(fd);auto s=found==r.sockets.end()?nullptr:found->second;
    int result=real_dup(fd);if(result>=0 && s)r.sockets[result]=s;return result;
}
extern "C" int rproxy_dup2(int fd,int target) {
    RAW(dup2);if(!ready())return real_dup2(fd,target);
    state(fd);auto &r=registry();std::shared_ptr<SocketState> old;int result;
    {std::lock_guard<std::mutex> guard(r.lock);auto found=r.sockets.find(fd);auto s=found==r.sockets.end()?nullptr:found->second;result=real_dup2(fd,target);
        if(result>=0 && fd!=target){auto it=r.sockets.find(target);if(it!=r.sockets.end()){old=std::move(it->second);r.sockets.erase(it);}if(s)r.sockets[target]=s;}}
    return result;
}
bool fcntl_no_arg(int command) {
    switch(command) {
        case F_GETFD:case F_GETFL:case F_GETOWN:case F_GETNOSIGPIPE:
        case F_FULLFSYNC:case F_BARRIERFSYNC:case F_CHKCLEAN:case F_FLUSH_DATA:
        case F_FREEZE_FS:case F_THAW_FS:case F_GETPROTECTIONCLASS:case F_GETPROTECTIONLEVEL:case F_GETLEASE:return true;
        default:return false;
    }
}
using Fcntl=int(*)(int,int,...);
int fcntl_socket(int fd,int command,uintptr_t argument,Fcntl real) {
    if(!ready() || (command!=F_DUPFD && command!=F_DUPFD_CLOEXEC))return fcntl_no_arg(command)?real(fd,command):real(fd,command,argument);
    state(fd);auto &r=registry();std::lock_guard<std::mutex> guard(r.lock);
    auto found=r.sockets.find(fd);auto s=found==r.sockets.end()?nullptr:found->second;
    int result=real(fd,command,argument);if(result>=0 && s)r.sockets[result]=s;return result;
}
extern "C" int rproxy_fcntl(int fd,int command,...) {
    RAW(fcntl);uintptr_t argument=0;if(!fcntl_no_arg(command)){va_list args;va_start(args,command);argument=va_arg(args,uintptr_t);va_end(args);}return fcntl_socket(fd,command,argument,real_fcntl);
}
extern "C" int rproxy_fcntl_nc(int fd,int command,...) {
    static constexpr Fcntl real=&system_fcntl_nc;uintptr_t argument=0;if(!fcntl_no_arg(command)){va_list args;va_start(args,command);argument=va_arg(args,uintptr_t);va_end(args);}return fcntl_socket(fd,command,argument,real);
}
extern "C" int rproxy_getaddrinfo(const char *node,const char *service,const addrinfo *hints,addrinfo **result) {
    RAW(getaddrinfo);
    if(!ready()) {
        if(!node || local_name(node) || numeric_name(node))return real_getaddrinfo(node,service,hints,result);
        if(result)*result=nullptr;return EAI_AGAIN;
    }
    if(!external_hostname(node))return real_getaddrinfo(node,service,hints,result);
    return synthetic_lookup(node,service,hints,result);
}
extern "C" void rproxy_freeaddrinfo(addrinfo *address) {
    RAW(freeaddrinfo);if(!ready()){real_freeaddrinfo(address);return;}auto &n=names();
    {std::lock_guard<std::mutex> guard(n.lock);
        if(n.allocations.count(address)) {
            while(address){auto *next=address->ai_next;n.allocations.erase(address);std::free(address->ai_addr);std::free(address->ai_canonname);std::free(address);address=next;}return;
        }}
    real_freeaddrinfo(address);
}
extern "C" int rproxy_getnameinfo(const sockaddr *a,socklen_t len,char *host,socklen_t host_len,char *service,socklen_t service_len,int flags) {
    RAW(getnameinfo);if(!ip_address(a,len))return real_getnameinfo(a,len,host,host_len,service,service_len,flags);
    if(!ready())return real_getnameinfo(a,len,host,host_len,service,service_len,flags|NI_NUMERICHOST);
    std::string name=hostname_for(a);
    int numeric_flags=flags|NI_NUMERICHOST;
    if(name.empty() || !host || (flags&NI_NUMERICHOST)) {
        if(name.empty() && host && (flags&NI_NAMEREQD) && !(flags&NI_NUMERICHOST))return EAI_NONAME;
        return real_getnameinfo(a,len,host,host_len,service,service_len,numeric_flags);
    }
    int result=service?real_getnameinfo(a,len,nullptr,0,service,service_len,numeric_flags):0;
    if(result)return result;
    if(name.size()+1>host_len)return EAI_OVERFLOW;std::memcpy(host,name.c_str(),name.size()+1);return 0;
}

namespace {
struct HostStorage {hostent record{};std::string name;char *aliases[1]={nullptr};char *addresses[2]={nullptr,nullptr};unsigned char bytes[16]{};};
hostent *legacy_lookup(const char *host,int family) {
    if(!proxy::configured()){h_errno=TRY_AGAIN;return nullptr;}
    if(family!=AF_INET && family!=AF_INET6){h_errno=NO_RECOVERY;return nullptr;}
    if(!host || std::strlen(host)>255){h_errno=HOST_NOT_FOUND;return nullptr;}
    thread_local HostStorage storage;
    storage.name=canonical(host);auto addr=synthetic(storage.name,family,0);
    if(!addr.len){h_errno=NO_RECOVERY;return nullptr;}
    if(family==AF_INET)std::memcpy(storage.bytes,&reinterpret_cast<sockaddr_in*>(&addr.addr)->sin_addr,4);
    else std::memcpy(storage.bytes,&reinterpret_cast<sockaddr_in6*>(&addr.addr)->sin6_addr,16);
    storage.addresses[0]=reinterpret_cast<char*>(storage.bytes);storage.record.h_name=const_cast<char*>(storage.name.c_str());
    storage.record.h_aliases=storage.aliases;storage.record.h_addrtype=family;storage.record.h_length=family==AF_INET?4:16;storage.record.h_addr_list=storage.addresses;
    return &storage.record;
}
}
extern "C" hostent *rproxy_gethostbyname(const char *host){RAW(gethostbyname);if(!ready()){if(host && !local_name(host) && !numeric_name(host)){h_errno=TRY_AGAIN;return nullptr;}return real_gethostbyname(host);}return external_hostname(host)?legacy_lookup(host,AF_INET):real_gethostbyname(host);}
extern "C" hostent *rproxy_gethostbyname2(const char *host,int family){RAW(gethostbyname2);if(!ready()){if(host && !local_name(host) && !numeric_name(host)){h_errno=TRY_AGAIN;return nullptr;}return real_gethostbyname2(host,family);}return external_hostname(host)?legacy_lookup(host,family):real_gethostbyname2(host,family);}
extern "C" hostent *rproxy_gethostbyaddr(const void *bytes,socklen_t len,int family) {
    RAW(gethostbyaddr);sockaddr_storage addr{};socklen_t length=0;
    if(!bytes)return real_gethostbyaddr(bytes,len,family);
    if(family==AF_INET && len==4) {
        auto *a=reinterpret_cast<sockaddr_in*>(&addr);a->sin_family=AF_INET;a->sin_len=sizeof(*a);std::memcpy(&a->sin_addr,bytes,4);length=sizeof(*a);
    } else if(family==AF_INET6 && len==16) {
        auto *a=reinterpret_cast<sockaddr_in6*>(&addr);a->sin6_family=AF_INET6;a->sin6_len=sizeof(*a);std::memcpy(&a->sin6_addr,bytes,16);length=sizeof(*a);
    } else return real_gethostbyaddr(bytes,len,family);
    if(resolver_bypass || local_address(reinterpret_cast<sockaddr*>(&addr),length))return real_gethostbyaddr(bytes,len,family);
    if(!ready()){h_errno=TRY_AGAIN;return nullptr;}
    auto host=hostname_for(reinterpret_cast<sockaddr*>(&addr));
    if(!host.empty())return legacy_lookup(host.c_str(),family);
    h_errno=HOST_NOT_FOUND;return nullptr;
}
extern "C" int rproxy_sendfile(int source,int socket,off_t offset,off_t *length,sf_hdtr *headers,int flags) {
    RAW(sendfile);auto s=state(socket);
    if(s && s->type==SOCK_DGRAM){errno=EOPNOTSUPP;return -1;}
    if(unsafe_unbridged_peer(socket,s)){errno=ENETUNREACH;return -1;}
    return real_sendfile(source,socket,offset,length,headers,flags);
}

// mDNSResponder owns its network sockets, so forwarding external requests to it
// would escape socket interposition. Provide synthetic asynchronous A/AAAA
// answers, retaining the DNS-SD polling and dispatch callback interfaces.
namespace {
struct DNSAnswer {
    std::atomic<bool> active{true},delivered{false},queued{false};
    DNSServiceGetAddrInfoReply callback=nullptr;void *context=nullptr;
    std::string hostname;DNSServiceProtocol protocol=0;uint32_t interface_index=0;
    Address numeric;
    int read_fd=-1,write_fd=-1;
    ~DNSAnswer(){RAW(close);if(read_fd>=0)real_close(read_fd);if(write_fd>=0)real_close(write_fd);}
};
struct DNSRegistry {std::mutex lock;std::unordered_map<DNSServiceRef,std::shared_ptr<DNSAnswer>> refs;};
DNSRegistry &dns_registry(){static auto *r=new DNSRegistry;return *r;}
std::shared_ptr<DNSAnswer> dns_answer(DNSServiceRef ref){if(!ready())return {};auto &r=dns_registry();std::lock_guard<std::mutex> guard(r.lock);auto it=r.refs.find(ref);return it==r.refs.end()?nullptr:it->second;}
void deliver_dns(const std::shared_ptr<DNSAnswer> &answer) {
    if(!answer->active || answer->delivered.exchange(true))return;
    RAW(read);char token;real_read(answer->read_fd,&token,1);
    DNSServiceRef ref=reinterpret_cast<DNSServiceRef>(answer.get());
    if(answer->numeric.len) {
        bool selected=!answer->protocol || (answer->numeric.addr.ss_family==AF_INET?
            answer->protocol&kDNSServiceProtocol_IPv4:answer->protocol&kDNSServiceProtocol_IPv6);
        answer->callback(ref,kDNSServiceFlagsAdd,answer->interface_index,selected?kDNSServiceErr_NoError:kDNSServiceErr_NoSuchRecord,
            answer->hostname.c_str(),selected?reinterpret_cast<sockaddr*>(&answer->numeric.addr):nullptr,60,answer->context);
        return;
    }
    if(!proxy::configured()){answer->callback(ref,0,answer->interface_index,kDNSServiceErr_ServiceNotRunning,answer->hostname.c_str(),nullptr,0,answer->context);return;}
    bool v4=!answer->protocol || (answer->protocol&kDNSServiceProtocol_IPv4);
    bool v6=!answer->protocol || (answer->protocol&kDNSServiceProtocol_IPv6);
    for(int family:{AF_INET,AF_INET6}) {
        if(!answer->active || (family==AF_INET?!v4:!v6))continue;
        auto addr=synthetic(canonical(answer->hostname),family,0);
        DNSServiceFlags flags=kDNSServiceFlagsAdd;if(family==AF_INET && v6)flags|=kDNSServiceFlagsMoreComing;
        answer->callback(ref,flags,answer->interface_index,addr.len?kDNSServiceErr_NoError:kDNSServiceErr_NoMemory,
                         answer->hostname.c_str(),addr.len?reinterpret_cast<sockaddr*>(&addr.addr):nullptr,60,answer->context);
    }
}
}
extern "C" DNSServiceErrorType rproxy_DNSServiceGetAddrInfo(DNSServiceRef *ref,DNSServiceFlags flags,uint32_t interface_index,DNSServiceProtocol protocol,const char *hostname,DNSServiceGetAddrInfoReply callback,void *context) {
    RAW(DNSServiceGetAddrInfo);
    if(resolver_bypass || local_name(hostname))return real_DNSServiceGetAddrInfo(ref,flags,interface_index,protocol,hostname,callback,context);
    if(!ready())return kDNSServiceErr_ServiceNotRunning;
    if(!ref || !callback || !hostname || std::strlen(hostname)>255)return kDNSServiceErr_BadParam;
    if(flags&kDNSServiceFlagsShareConnection)return kDNSServiceErr_Unsupported;
    if(protocol&~(kDNSServiceProtocol_IPv4|kDNSServiceProtocol_IPv6))return kDNSServiceErr_BadParam;
    RAW(socketpair);RAW(fcntl);RAW(write);
    int pair[2];if(real_socketpair(AF_UNIX,SOCK_STREAM,0,pair))return kDNSServiceErr_NoMemory;
    real_fcntl(pair[0],F_SETFD,FD_CLOEXEC);real_fcntl(pair[1],F_SETFD,FD_CLOEXEC);
    auto answer=std::make_shared<DNSAnswer>();answer->read_fd=pair[0];answer->write_fd=pair[1];answer->hostname=hostname;
    sockaddr_in v4{};sockaddr_in6 v6{};
    if(inet_pton(AF_INET,hostname,&v4.sin_addr)==1) {
        v4.sin_len=sizeof(v4);v4.sin_family=AF_INET;std::memcpy(&answer->numeric.addr,&v4,sizeof(v4));answer->numeric.len=sizeof(v4);
    } else if(inet_pton(AF_INET6,hostname,&v6.sin6_addr)==1) {
        v6.sin6_len=sizeof(v6);v6.sin6_family=AF_INET6;std::memcpy(&answer->numeric.addr,&v6,sizeof(v6));answer->numeric.len=sizeof(v6);
    }
    answer->protocol=protocol;answer->interface_index=interface_index;answer->callback=callback;answer->context=context;
    *ref=reinterpret_cast<DNSServiceRef>(answer.get());auto &r=dns_registry();
    {std::lock_guard<std::mutex> guard(r.lock);r.refs.emplace(*ref,answer);}
    const char token=1;real_write(pair[1],&token,1);return kDNSServiceErr_NoError;
}
extern "C" dnssd_sock_t rproxy_DNSServiceRefSockFD(DNSServiceRef ref){RAW(DNSServiceRefSockFD);auto answer=dns_answer(ref);return answer?answer->read_fd:real_DNSServiceRefSockFD(ref);}
extern "C" DNSServiceErrorType rproxy_DNSServiceProcessResult(DNSServiceRef ref){RAW(DNSServiceProcessResult);auto answer=dns_answer(ref);if(!answer)return real_DNSServiceProcessResult(ref);if(answer->queued)return kDNSServiceErr_BadState;deliver_dns(answer);return kDNSServiceErr_NoError;}
extern "C" void rproxy_DNSServiceRefDeallocate(DNSServiceRef ref) {
    RAW(DNSServiceRefDeallocate);if(!ready()){real_DNSServiceRefDeallocate(ref);return;}std::shared_ptr<DNSAnswer> answer;auto &r=dns_registry();
    {std::lock_guard<std::mutex> guard(r.lock);auto it=r.refs.find(ref);if(it!=r.refs.end()){answer=std::move(it->second);r.refs.erase(it);}}
    if(answer)answer->active=false;else real_DNSServiceRefDeallocate(ref);
}
extern "C" DNSServiceErrorType rproxy_DNSServiceSetDispatchQueue(DNSServiceRef ref,dispatch_queue_t queue) {
    RAW(DNSServiceSetDispatchQueue);auto answer=dns_answer(ref);if(!answer)return real_DNSServiceSetDispatchQueue(ref,queue);
    if(!queue || answer->queued.exchange(true))return kDNSServiceErr_BadState;
    auto *context=new std::shared_ptr<DNSAnswer>(answer);
    dispatch_async_f(queue,context,[](void *p){std::unique_ptr<std::shared_ptr<DNSAnswer>> answer(static_cast<std::shared_ptr<DNSAnswer>*>(p));deliver_dns(*answer);});
    return kDNSServiceErr_NoError;
}
extern "C" DNSServiceErrorType rproxy_DNSServiceQueryRecord(DNSServiceRef *ref,DNSServiceFlags flags,uint32_t interface_index,const char *name,uint16_t type,uint16_t klass,DNSServiceQueryRecordReply callback,void *context) {
    RAW(DNSServiceQueryRecord);
    // Unlike getaddrinfo, QueryRecord can issue a DNS query even when the
    // record name happens to look like a numeric IP address.
    if(!resolver_bypass && !local_name(name))return kDNSServiceErr_Unsupported;
    return real_DNSServiceQueryRecord(ref,flags,interface_index,name,type,klass,callback,context);
}

// Darwin cancellation variants have distinct imports in libc and Roblox.
#define INTERPOSE(replacement,target) \
    __attribute__((used)) static const struct {const void *replacement;const void *target;} ip_##replacement \
    __attribute__((section("__DATA,__interpose")))={reinterpret_cast<const void*>(&replacement),reinterpret_cast<const void*>(&target)}
INTERPOSE(rproxy_socket,socket);
INTERPOSE(rproxy_connect,connect);INTERPOSE(rproxy_connect_nc,system_connect_nc);INTERPOSE(rproxy_connectx,connectx);
INTERPOSE(rproxy_getpeername,getpeername);INTERPOSE(rproxy_getsockname,getsockname);
INTERPOSE(rproxy_send,send);INTERPOSE(rproxy_recv,recv);
INTERPOSE(rproxy_sendto,sendto);INTERPOSE(rproxy_recvfrom,recvfrom);
INTERPOSE(rproxy_sendmsg,sendmsg);INTERPOSE(rproxy_recvmsg,recvmsg);
INTERPOSE(rproxy_sendto_nc,system_sendto_nc);INTERPOSE(rproxy_recvfrom_nc,system_recvfrom_nc);
INTERPOSE(rproxy_sendmsg_nc,system_sendmsg_nc);INTERPOSE(rproxy_recvmsg_nc,system_recvmsg_nc);
INTERPOSE(rproxy_sendmsg_x,system_sendmsg_x);INTERPOSE(rproxy_recvmsg_x,system_recvmsg_x);
INTERPOSE(rproxy_read,read);INTERPOSE(rproxy_write,write);INTERPOSE(rproxy_readv,readv);INTERPOSE(rproxy_writev,writev);
INTERPOSE(rproxy_read_nc,system_read_nc);INTERPOSE(rproxy_write_nc,system_write_nc);
INTERPOSE(rproxy_close,close);INTERPOSE(rproxy_close_nc,system_close_nc);INTERPOSE(rproxy_guarded_close,system_guarded_close);
INTERPOSE(rproxy_dup,dup);INTERPOSE(rproxy_dup2,dup2);INTERPOSE(rproxy_fcntl,fcntl);INTERPOSE(rproxy_fcntl_nc,system_fcntl_nc);
INTERPOSE(rproxy_getaddrinfo,getaddrinfo);INTERPOSE(rproxy_freeaddrinfo,freeaddrinfo);INTERPOSE(rproxy_getnameinfo,getnameinfo);
INTERPOSE(rproxy_gethostbyname,gethostbyname);INTERPOSE(rproxy_gethostbyname2,gethostbyname2);
INTERPOSE(rproxy_gethostbyaddr,gethostbyaddr);INTERPOSE(rproxy_sendfile,sendfile);
INTERPOSE(rproxy_DNSServiceGetAddrInfo,DNSServiceGetAddrInfo);INTERPOSE(rproxy_DNSServiceRefSockFD,DNSServiceRefSockFD);
INTERPOSE(rproxy_DNSServiceProcessResult,DNSServiceProcessResult);INTERPOSE(rproxy_DNSServiceRefDeallocate,DNSServiceRefDeallocate);
INTERPOSE(rproxy_DNSServiceSetDispatchQueue,DNSServiceSetDispatchQueue);INTERPOSE(rproxy_DNSServiceQueryRecord,DNSServiceQueryRecord);

__attribute__((constructor)) static void initialize_proxy() {
    // Hooks and metadata are lazy; transport initialization uses original OS
    // functions and performs no upstream negotiation on the loading thread.
    shim_ready.store(true,std::memory_order_release);
    unsetenv("ROBLOX_PROXY_LOADED");unsetenv("ROBLOX_PROXY_PORT");unsetenv("ROBLOX_PROXY_PID");
    if(!proxy::start())return;
    setenv("ROBLOX_PROXY_LOADED","1",1);
    char pid[32];std::snprintf(pid,sizeof(pid),"%ld",static_cast<long>(getpid()));setenv("ROBLOX_PROXY_PID",pid,1);
    const char *debug=std::getenv("ROBLOX_PROXY_DEBUG");
    if(debug && !std::strcmp(debug,"1")) {
        char message[128];int n=std::snprintf(message,sizeof(message),"[RobloxProxy] Transport loaded in %s (PID %s).\n",getprogname(),pid);
        system_write_nc(STDERR_FILENO,message,std::min(n,static_cast<int>(sizeof(message)-1)));
    }
}
extern "C" int proxy_socket_interposed(){return 1;}
extern "C" void proxy_probe_reset(){probe_observations.store(0,std::memory_order_relaxed);}
extern "C" unsigned proxy_probe_observations(){return probe_observations.load(std::memory_order_relaxed);}
extern "C" void proxy_resolver_bypass(int enabled){if(enabled)++resolver_bypass;else if(resolver_bypass)--resolver_bypass;}
#ifdef PROXY_TESTING
extern "C" bool proxy_test_unsafe_peer_address(const sockaddr *address,socklen_t len){return unsafe_peer_address(address,len);}
#endif
