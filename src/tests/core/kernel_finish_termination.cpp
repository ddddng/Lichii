// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <optional>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_scoped_resource_reservation.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/k_worker_task_manager.h"
#include "core/hle/kernel/kernel.h"
#include "tests/core/system_test_context.h"

namespace {

bool InThreadList(Kernel::KernelCore& kernel, Kernel::KProcess& process,
                  const Kernel::KThread* thread) {
    Kernel::KScopedLightLock lk{process.GetListLock()};
    for (const auto& listed : process.GetThreadList()) {
        if (&listed == thread) {
            return true;
        }
    }
    return false;
}

/// A game's kernel with one process. The cores never start, so all that runs is the worker thread
/// that finishes the termination of threads that exited.
class KernelSession {
public:
    explicit KernelSession(Core::System& system_) : system{system_}, kernel{system.Kernel()} {
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, &host, nullptr).IsSuccess());
        kernel.SetCurrentEmuThread(&host);
        REQUIRE(kernel.Initialize().IsSuccess());
        process = Kernel::KProcess::Create(kernel);
        REQUIRE(process->Initialize(kernel, Kernel::Svc::CreateProcessParameter{},
                                    kernel.GetSystemResourceLimit(), false)
                    .IsSuccess());
        Kernel::KProcess::Register(kernel, process);
    }

    Kernel::KThread* CreateThread() {
        Kernel::KScopedResourceReservation reservation(kernel, process,
                                                       Kernel::LimitableResource::ThreadCountMax);
        REQUIRE(reservation.Succeeded());
        auto* const thread = Kernel::KThread::Create(kernel);
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, thread, process).IsSuccess());
        reservation.Commit();
        Kernel::KThread::Register(kernel, thread);
        return thread;
    }

    /// Has the worker finish the thread's termination, as KThread::Exit does. That takes the
    /// process's list lock.
    void ExitThread(Kernel::KThread* thread) {
        Kernel::KWorkerTaskManager::AddTask(kernel, Kernel::KWorkerTaskManager::WorkerType::Exit,
                                            thread);
    }

    /// Returns how long the kernel took to shut down.
    std::chrono::steady_clock::duration Shutdown() {
        process->Close(kernel);
        system.CoreTiming().ClearPendingEvents();
        const auto start = std::chrono::steady_clock::now();
        kernel.Shutdown();
        const auto duration = std::chrono::steady_clock::now() - start;
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&host);
        return duration;
    }

    Core::System& system;
    Kernel::KernelCore& kernel;
    Kernel::KThread host{kernel};
    Kernel::KProcess* process{};
};

} // Anonymous namespace

// #1950: at shutdown KProcess::Terminate closes an exited thread's handle before the worker task
// finishes its termination, so the worker's Close destroyed the thread with the scheduler lock
// held. KThread::Finalize then took its process's light locks (thread list, page table for the
// TLS page) without blocking: on contention it went on without the lock, still registered as a
// waiter, and the owner's unlock ended a wait whose queue was gone (SIGSEGV in KThread::EndWait).
TEST_CASE("A thread destroyed by its termination waits for its process's locks",
          "[core][kernel]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();

    auto* process = Kernel::KProcess::Create(kernel);
    REQUIRE(process->Initialize(kernel, Kernel::Svc::CreateProcessParameter{},
                                kernel.GetSystemResourceLimit(), false)
                .IsSuccess());
    Kernel::KProcess::Register(kernel, process);

    const u32 process_references = process->GetReferenceCount();

    // Its only reference is the one termination closes, as once the process closed its handle.
    Kernel::KScopedResourceReservation reservation(kernel, process,
                                                   Kernel::LimitableResource::ThreadCountMax);
    REQUIRE(reservation.Succeeded());
    auto* thread = Kernel::KThread::Create(kernel);
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, thread, process).IsSuccess());
    reservation.Commit();
    Kernel::KThread::Register(kernel, thread);

    {
        // TerminateChildren and RequestSuspendEmulation hold this lock too.
        Kernel::KScopedLightLock lk{process->GetListLock()};
        Kernel::KWorkerTaskManager::AddTask(kernel, Kernel::KWorkerTaskManager::WorkerType::Exit,
                                            thread);

        // The worker waits for the lock before it unregisters the thread.
        std::this_thread::sleep_for(std::chrono::milliseconds{200});
        bool listed = false;
        for (const auto& t : process->GetThreadList()) {
            listed |= &t == thread;
        }
        CHECK(listed);
    }

    // The thread's destruction ends with KThread::PostDestroy closing its process reference.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (process->GetReferenceCount() != process_references &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    REQUIRE(process->GetReferenceCount() == process_references);
    CHECK_FALSE(InThreadList(kernel, *process, thread));

    process->Close(kernel);
    system.CoreTiming().ClearPendingEvents();
    kernel.Shutdown();
    kernel.SetCurrentEmuThread(nullptr);
    kernel.UnregisterKernelObject(&bootstrap);
}

// The worker went on with a thread of the closed game while shutdown freed the kernel under it, or
// while the next game's kernel took its place.
TEST_CASE("Kernel shutdown waits for threads that exited to finish", "[core][kernel]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    KernelSession session{system};
    auto* const thread = session.CreateThread();

    std::atomic_bool locked{};
    std::atomic_bool released{};
    std::jthread holder{[&] {
        Kernel::KScopedLightLock lk{session.process->GetListLock()};
        locked = true;
        locked.notify_one();
        std::this_thread::sleep_for(std::chrono::milliseconds{300});
        released = true;
    }};
    locked.wait(false);
    session.ExitThread(thread);
    session.Shutdown();
    CHECK(released);
}

TEST_CASE("A thread that never finishes exiting doesn't hang shutdown or the next game",
          "[core][kernel]") {
    using namespace std::chrono_literals;
    ScopedSystemTestContext environment;
    std::optional<Core::System> system{std::in_place};
    system->Initialize();
    {
        KernelSession session{*system};
        const std::array threads{session.CreateThread(), session.CreateThread()};
        // Never unlocked, by a thread that is never destroyed, as the worker waits for it forever.
        auto* const owner = new Kernel::KThread{session.kernel};
        REQUIRE(Kernel::KThread::InitializeDummyThread(*system, owner, nullptr).IsSuccess());
        session.kernel.SetCurrentEmuThread(owner);
        session.process->GetListLock().Lock();
        session.kernel.SetCurrentEmuThread(&session.host);

        for (auto* const thread : threads) {
            session.ExitThread(thread);
        }
        CHECK(session.Shutdown() < 30s);
    }
    {
        KernelSession session{*system};
        const u32 references = session.process->GetReferenceCount();
        session.ExitThread(session.CreateThread());
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (session.process->GetReferenceCount() != references &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        CHECK(session.process->GetReferenceCount() == references);
        CHECK(session.Shutdown() < 4s);
    }
    // Joins the kernel's worker thread, which must not be the stuck one.
    system.reset();
}
