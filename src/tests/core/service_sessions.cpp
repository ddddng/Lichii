// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <cstring>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/hle/ipc.h"
#include "core/hle/kernel/k_resource_limit.h"
#include "core/hle/kernel/k_session.h"
#include "core/hle/kernel/svc_results.h"
#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/nx2_gsv.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/service.h"
#include "tests/audio_core/sysmix_test_context.h"

namespace {

constexpr Result TestError{ErrorModule::Kernel, 1};

class Child final : public Service::ServiceFramework<Child> {
public:
    explicit Child(Core::System& system_) : ServiceFramework{system_, "test:child"} {}
};

class Parent final : public Service::ServiceFramework<Parent> {
public:
    explicit Parent(Core::System& system_) : ServiceFramework{system_, "test:parent"} {
        static const FunctionInfo functions[] = {
            {0, D<&Parent::Open>, "Open"},
            {1, D<&Parent::Fail>, "Fail"},
        };
        RegisterHandlers(functions);
    }

private:
    Result Open(Service::Out<Service::SharedPointer<Child>> out) {
        *out = std::make_shared<Child>(system);
        R_SUCCEED();
    }
    Result Fail(Service::Out<Service::SharedPointer<Child>>) {
        R_THROW(TestError);
    }
};

struct Reply {
    Result result;
    Kernel::Handle handle;
};

/// A game process whose requests go to services run by `server`.
class Client {
public:
    Client() {
        auto& process = *context.process;
        process.GetPageTable().GetImpl().entries.GetAndFault(0).Store(
            false, Common::PageType::Memory, 1, reinterpret_cast<uintptr_t>(tls.data()));
        REQUIRE(process
                    .Initialize(kernel, Kernel::Svc::CreateProcessParameter{},
                                kernel.GetSystemResourceLimit(), false)
                    .IsSuccess());
        REQUIRE(process.GetHandleTable().Initialize(kernel, 32).IsSuccess());
        Kernel::KAutoObject::Create(&thread);
        REQUIRE(Kernel::KThread::InitializeDummyThread(context.system, &thread, &process)
                    .IsSuccess());
        previous_thread = Kernel::GetCurrentThreadPointer(kernel);
        kernel.SetCurrentEmuThread(&thread);
        server.emplace(context.system);
        server_thread =
            kernel.RunOnHostCoreProcess("sessions-test", [this] { server->LoopProcess(); });
        manager = std::make_shared<Service::SessionRequestManager>(kernel, *server);
        sessions_before = Sessions();
    }

    ~Client() {
        auto& process = *context.process;
        process.GetHandleTable().Finalize(kernel);
        server.reset();
        server_thread.join();
        process.UnregisterThread(kernel, &thread);
        process.Close(kernel);
        kernel.SetCurrentEmuThread(previous_thread);
        kernel.UnregisterKernelObject(&thread);
        process.GetResourceLimit()->Close(kernel);
    }

    Reply CallTipc(Service::ServiceFrameworkBase& service, u32 command) {
        IPC::CommandHeader header{};
        header.raw_low = static_cast<u32>(IPC::CommandType::TIPC_CommandRegion) + command;
        header.data_size.Assign(8);
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        std::memcpy(words.data(), &header, sizeof(header));
        Send(words, [&](auto& request) { service.InvokeRequestTipc(request); });
        return {Result{tls[4]}, tls[3]};
    }

    Reply CallCmif(Service::ServiceFrameworkBase& service, u32 command) {
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.data_size.Assign(8);
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        std::memcpy(words.data(), &header, sizeof(header));
        words[4] = 0x49434653; // "SFCI"
        words[6] = command;
        Send(words, [&](auto& request) { service.InvokeRequest(request); });
        REQUIRE(tls[4] == 0x4f434653); // "SFCO"
        return {Result{tls[6]}, tls[3]};
    }

    bool Close(Kernel::Handle handle) {
        return context.process->GetHandleTable().Remove(kernel, handle);
    }

    s64 Sessions() const {
        return kernel.GetSystemResourceLimit()->GetCurrentValue(
            Kernel::LimitableResource::SessionCountMax);
    }

    /// The server drops its end of a closed session on its own thread.
    bool SessionsReturn() const {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (Sessions() != sessions_before) {
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::yield();
        }
        return true;
    }

    SysmixTests::Context context;
    Kernel::KernelCore& kernel{context.system.Kernel()};

private:
    template <typename Func>
    void Send(std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH>& words, Func&& invoke) {
        tls.fill(0xa5a5a5a5);
        Service::HLERequestContext request{kernel, context.Memory(), nullptr, &thread};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        invoke(request);
        REQUIRE(request.WriteToOutgoingCommandBuffer().IsSuccess());
    }

    alignas(0x1000) std::array<u32, 0x400> tls{};
    Kernel::KThread thread{kernel};
    Kernel::KThread* previous_thread{};
    std::optional<Service::ServerManager> server;
    std::jthread server_thread;
    std::shared_ptr<Service::SessionRequestManager> manager;
    s64 sessions_before{};
};

constexpr u32 OpenVideoDecoderSession = 902;

} // Anonymous namespace

TEST_CASE("A closed Switch 2 graphics session returns to the kernel", "[core][service][sessions]") {
    Client client;
    Service::INx2GraphicsSystemSession gsv{client.context.system};
    // More than the kernel has.
    for (u32 i = 0; i < 1200; ++i) {
        const Reply reply = client.CallTipc(gsv, OpenVideoDecoderSession);
        REQUIRE(reply.result == ResultSuccess);
        REQUIRE(client.Close(reply.handle));
        REQUIRE(client.SessionsReturn());
    }
}

TEST_CASE("A failed service command leaves no session behind", "[core][service][sessions]") {
    Client client;
    Parent parent{client.context.system};
    const Reply failed = client.CallCmif(parent, 1);
    CHECK(failed.result == TestError);
    CHECK(failed.handle == 0);
    CHECK(client.SessionsReturn());

    const Reply opened = client.CallCmif(parent, 0);
    CHECK(opened.result == ResultSuccess);
    CHECK(client.Close(opened.handle));
    CHECK(client.SessionsReturn());
}

TEST_CASE("A service without a session left replies with the kernel's error",
          "[core][service][sessions]") {
    Client client;
    auto& kernel = client.kernel;
    Service::INx2GraphicsSystemSession gsv{client.context.system};
    Parent parent{client.context.system};
    const auto check = [&](Result expected) {
        for (const Reply& reply :
             {client.CallTipc(gsv, OpenVideoDecoderSession), client.CallCmif(parent, 0)}) {
            CHECK(reply.result == expected);
            CHECK(reply.handle == 0);
        }
        CHECK(client.SessionsReturn());
    };

    SECTION("no session object") {
        std::vector<Kernel::KSession*> sessions;
        while (auto* const session = Kernel::KSession::Create(kernel)) {
            sessions.push_back(session);
        }
        SCOPE_EXIT {
            for (auto* const session : sessions) {
                session->Close(kernel);
            }
        };
        check(Kernel::ResultOutOfResource);
    }
    SECTION("the process has reached its limit") {
        auto& limit = *kernel.GetSystemResourceLimit();
        const s64 left = limit.GetFreeValue(Kernel::LimitableResource::SessionCountMax);
        REQUIRE(limit.Reserve(kernel, Kernel::LimitableResource::SessionCountMax, left));
        const auto release = [&] {
            limit.Release(kernel, Kernel::LimitableResource::SessionCountMax, left);
        };
        const Reply raw = client.CallTipc(gsv, OpenVideoDecoderSession);
        const Reply child = client.CallCmif(parent, 0);
        release();
        CHECK(raw.result == Kernel::ResultLimitReached);
        CHECK(raw.handle == 0);
        CHECK(child.result == Kernel::ResultLimitReached);
        CHECK(child.handle == 0);
        CHECK(client.SessionsReturn());
    }
}
