// Logos project — https://github.com/victor-smirnov/logos
//
// Ports for the network exercisers (src/reactor, src/hrpc): the kernel's, not fixed ones.
//
// A fixed port such as 54321 or 57000 lies in Linux's ephemeral range (32768–60999),
// so any other program on the machine may hold it as the local port of an outgoing
// connection, and then bind() fails. The whole suite's run 248 lost two exercisers
// that way, while another project's tests ran beside it. Instead, a test names its
// listener with an id of its own (any number, unique within the program); listen_at(id)
// binds port 0 and remembers the port the kernel gave under that id, and connect_at(id)
// or port_of(id) finds it. The listener must exist before the side that connects asks
// for it, which the tests already need, since nothing listens otherwise.

#pragma once

#include <logos/reactor/tcp_socket.hpp>
#include <logos/reactor/udp_socket.hpp>
#include <logos/verification/assert.hpp>

#include <cstdint>
#include <map>
#include <mutex>

namespace logos::reactor::exerciser_ports {

inline std::mutex& table_mutex() { static std::mutex m; return m; }
inline std::map<int, uint16_t>& table() { static std::map<int, uint16_t> t; return t; }

inline void remember(int id, uint16_t port) {
    std::lock_guard g(table_mutex());
    table()[id] = port;
}

// The port the listener named id was given.
inline uint16_t port_of(int id) {
    std::lock_guard g(table_mutex());
    auto it = table().find(id);
    LOGOS_ASSERT(it != table().end(), "EXERCISER-PORTS-001",
                 "no listener named {} yet: listen_at / bind_at it first", id);
    return it->second;
}

inline logos::expected<TcpSocket> listen_at(int id) {
    LOGOS_TRY(auto s, TcpSocket::listen_on("127.0.0.1", 0));
    remember(id, s.local_port());
    return s;
}

inline logos::expected<TcpSocket> connect_at(int id) {
    return TcpSocket::connect_to("127.0.0.1", port_of(id));
}

inline logos::expected<UdpSocket> bind_at(const char* host, int id) {
    LOGOS_TRY(auto s, UdpSocket::bind_to(host, 0));
    remember(id, s.local_port());
    return s;
}

inline logos::expected<UdpSocket> udp_connect_at(int id) {
    return UdpSocket::connect_to("127.0.0.1", port_of(id));
}

} // namespace logos::reactor::exerciser_ports
