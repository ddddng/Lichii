// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/cpu_manager.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/sm/sm.h"
#include "core/hle/service/sockets/bsd.h"
#include "core/internal_network/network.h"
#include "core/internal_network/sockets.h"
#include "tests/core/system_test_context.h"
#include "video_core/gpu.h"

namespace {

class HeadlessWindow final : public Core::Frontend::EmuWindow {
public:
    HeadlessWindow() {
        UpdateCurrentFramebufferLayout(1280, 720);
    }
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return true;
    }
};

/// An NRO that binds a UDP socket to the port on 127.0.0.1 through bsd:u, then sleeps in a loop
/// without ever closing it.
std::vector<u8> BindingNro(u16 port) {
    std::vector<u8> nro(0x3000);
    const auto put = [&nro](size_t offset, u32 value) {
        std::memcpy(nro.data() + offset, &value, sizeof(value));
    };
    put(0x00, 0x14000020); // b #0x80
    std::memcpy(nro.data() + 0x10, "NRO0", 4);
    put(0x18, 0x3000);
    for (u32 segment = 0; segment < 3; ++segment) {
        put(0x20 + segment * 8, segment * 0x1000);
        put(0x24 + segment * 8, 0x1000);
    }
    constexpr std::array<u32, 35> code{
        0x1000fc13, // adr x19, #0x2000
        0xd53bd074, // mrs x20, tpidrro_el0
        0xaa1303e1, // mov x1, x19
        0xd40003e1, // svc #0x1f (ConnectToNamedPort)
        0x2a0103f5, // mov w21, w1
        0x91040269, // add x9, x19, #0x100
        0x94000014, // bl send
        0x91080269, // add x9, x19, #0x200
        0x94000012, // bl send
        0xb9400e95, // ldr w21, [x20, #0xc] (the bsd:u session)
        0x910c0269, // add x9, x19, #0x300
        0x9400000f, // bl send
        0xb940228a, // ldr w10, [x20, #0x20] (the new socket)
        0x91100269, // add x9, x19, #0x400
        0xb900312a, // str w10, [x9, #0x30]
        0x9100426a, // add x10, x19, #0x10 (the address to bind)
        0xb9000d2a, // str w10, [x9, #0xc]
        0xd360fd4b, // lsr x11, x10, #32
        0x53040d6c, // lsl w12, w11, #28
        0x5304196b, // ubfx w11, w11, #4, #3
        0x2a0b098c, // orr w12, w12, w11, lsl #2
        0xb900112c, // str w12, [x9, #0x10]
        0x94000004, // bl send
        0xd2807d00, // mov x0, #1000
        0xd4000161, // svc #0xb (SleepThread)
        0x17fffffe, // b #-8
        // send: copies the message at x9 to the command buffer and sends it to session w21
        0xaa1403ea, // mov x10, x20
        0x5280040b, // mov w11, #32
        0xf840852c, // ldr x12, [x9], #8
        0xf800854c, // str x12, [x10], #8
        0x7100056b, // subs w11, w11, #1
        0x54ffffa1, // b.ne #-12
        0x2a1503e0, // mov w0, w21
        0xd4000421, // svc #0x21 (SendSyncRequest)
        0xd65f03c0, // ret
    };
    std::memcpy(nro.data() + 0x80, code.data(), sizeof(code));

    constexpr u32 Request = 4;
    constexpr u32 Sfci = 0x49434653;
    const auto message = [&put](size_t offset, std::initializer_list<u32> words) {
        for (const u32 word : words) {
            put(offset, word);
            offset += sizeof(u32);
        }
    };
    std::memcpy(nro.data() + 0x2000, "sm:", 4);
    // sockaddr_in: length, family, port and address in network order.
    const std::array<u8, 16> address{
        16, 2, static_cast<u8>(port >> 8), static_cast<u8>(port), 127, 0, 0, 1};
    std::ranges::copy(address, nro.begin() + 0x2010);
    // sm: RegisterClient, which sends the process id
    message(0x2100, {Request, 0x8000000a, 1, 0, 0, 0, 0, 0, Sfci, 0, 0, 0});
    // sm: GetService "bsd:u"
    message(0x2200, {Request, 10, 0, 0, Sfci, 0, 1, 0, 0x3a647362, 0x75});
    // bsd:u Socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)
    message(0x2300, {Request, 11, 0, 0, Sfci, 0, 2, 0, 2, 2, 17});
    // bsd:u Bind(fd, address), whose fd and buffer address the code fills in
    message(0x2400, {Request | 1 << 20, 9, 16, 0, 0, 0, 0, 0, Sfci, 0, 13, 0, 0});
    return nro;
}

/// The port the game bound its first socket to, or 0 if it did not in time.
u16 WaitForBoundPort(Core::System& system) {
    for (int i = 0; i < 1000; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
        const auto bsd = system.ServiceManager().GetService<Service::Sockets::BSD_USA>("bsd:u");
        const auto socket = bsd ? bsd->GetSocket(0) : std::nullopt;
        if (!socket) {
            continue;
        }
        if (const auto [address, error] = (*socket)->GetSockName();
            error == Network::Errno::SUCCESS && address.portno != 0) {
            return address.portno;
        }
    }
    return 0;
}

bool HostCanBind(u16 port) {
    Network::Socket socket;
    return socket.Initialize(Network::Domain::INET, Network::Type::DGRAM, Network::Protocol::UDP) ==
               Network::Errno::SUCCESS &&
           socket.Bind({Network::Domain::INET, {127, 0, 0, 1}, port}) == Network::Errno::SUCCESS;
}

} // namespace

TEST_CASE("Stopping a game closes the sockets it left open", "[core][sockets]") {
    ScopedSystemTestContext environment;
    const bool airplane_mode = Settings::values.airplane_mode.GetValue();
    SCOPE_EXIT {
        Settings::values.airplane_mode.SetValue(airplane_mode);
    };
    Settings::values.airplane_mode.SetValue(false);
    Settings::values.use_multi_core.SetValue(true);
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    Settings::values.sink_id.SetValue(Settings::AudioEngine::Null);

    Core::System system;
    REQUIRE(system.Initialize());
    HeadlessWindow window;
    Service::AM::FrontendAppletParameters params{
        .applet_id = Service::AM::AppletId::Application,
        .applet_type = Service::AM::AppletType::Application,
    };
    const auto play = [&](u16 port) {
        const auto path = environment.Directory() / "bind.nro";
        const auto nro = BindingNro(port);
        std::ofstream{path, std::ios::binary}.write(reinterpret_cast<const char*>(nro.data()),
                                                    static_cast<std::streamsize>(nro.size()));
        REQUIRE(system.Load(window, Common::FS::PathToUTF8String(path), params) ==
                Core::SystemResultStatus::Success);
        system.GPU().Start();
        system.GetCpuManager().OnGpuReady();
        system.Run();
        const u16 bound = WaitForBoundPort(system);
        const bool taken = bound != 0 && !HostCanBind(bound);
        system.ShutdownMainProcess();
        REQUIRE(bound != 0);
        CHECK(taken);
        return bound;
    };

    const u16 port = play(0);
    CHECK(HostCanBind(port));
    // The same game again, in the same process.
    CHECK(play(port) == port);
    CHECK(HostCanBind(port));
}
