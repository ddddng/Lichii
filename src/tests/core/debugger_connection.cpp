// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <thread>

#include <boost/asio.hpp>
#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/debugger/debugger.h"
#include "tests/core/system_test_context.h"

using boost::asio::ip::tcp;
using namespace std::chrono_literals;

namespace {

tcp::endpoint FreePort() {
    boost::asio::io_context io;
    tcp::acceptor acceptor{io, {boost::asio::ip::address_v4::loopback(), 0}};
    return acceptor.local_endpoint();
}

/// Connects, and returns how the connection ended within 10 s.
boost::system::error_code ConnectAndWait(const tcp::endpoint& server) {
    boost::asio::io_context io;
    tcp::socket client{io};
    boost::system::error_code error;
    // The server's thread may not listen yet.
    for (int tries = 0; tries < 200; ++tries) {
        client.close();
        client.connect(server, error);
        if (!error) {
            break;
        }
        std::this_thread::sleep_for(50ms);
    }
    if (error) {
        return error;
    }
    std::array<char, 16> data;
    error = boost::asio::error::timed_out;
    client.async_read_some(boost::asio::buffer(data),
                           [&error](const boost::system::error_code& result, std::size_t) {
                               error = result;
                           });
    io.run_for(10s);
    return error;
}

} // namespace

// The server listens until the shutdown has ended, and the game's process goes earlier: a client
// that connects again as soon as it is disconnected comes in between.
TEST_CASE("The GDB stub turns a client away when no process is left", "[core][debugger]") {
    ScopedSystemTestContext environment;
    Core::System system;
    const auto server = FreePort();
    Core::Debugger debugger{system, server.port()};

    CHECK(ConnectAndWait(server) == boost::asio::error::eof);
    // It still answers the next one.
    CHECK(ConnectAndWait(server) == boost::asio::error::eof);
}
