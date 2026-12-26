// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Measurement only, never merged: how long StallWatch's look takes on Windows and how long it
// pauses each thread. The two sources are compiled in here, so Look is in reach and the calls that
// pause and resume a thread are timed.

#include "core/debugger/nx2_stall_watch.cpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/thread.h"
#include "core/debugger/nx2_bug_bundle.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/memory.h"
#include "tests/audio_core/sysmix_test_context.h"
#include "tests/common/temp_dir.h"

#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#include <dbghelp.h>

namespace StallBench {

s64 Now() {
    static const s64 frequency = [] {
        LARGE_INTEGER value;
        QueryPerformanceFrequency(&value);
        return value.QuadPart;
    }();
    LARGE_INTEGER value;
    QueryPerformanceCounter(&value);
    return value.QuadPart / frequency * 1'000'000'000 +
           value.QuadPart % frequency * 1'000'000'000 / frequency;
}

struct Pause {
    s64 begin;
    s64 ns;
    DWORD thread;
    bool look;
};
// Filled while threads are paused, so nothing here may allocate.
std::vector<Pause> pauses(4'000'000);
std::atomic<size_t> pause_count{};
thread_local bool is_look{};
thread_local s64 slept_ns{};
thread_local s64 paused_at{};
thread_local DWORD paused_thread{};

DWORD Suspend(HANDLE handle) {
    paused_thread = GetThreadId(handle);
    paused_at = Now();
    return SuspendThread(handle);
}

DWORD Resume(HANDLE handle) {
    const DWORD result = ResumeThread(handle);
    const s64 end = Now();
    const size_t at = pause_count.fetch_add(1, std::memory_order_relaxed);
    if (at < pauses.size()) {
        pauses[at] = {paused_at, end - paused_at, paused_thread, is_look};
    }
    return result;
}

/// 0: as before the change, 1: only the reading thread goes first, 2: as shipped.
std::atomic<int> mode{2};

BOOL SetPriority(HANDLE handle, int priority) {
    const bool self = handle == GetCurrentThread();
    if (mode == 0 || (mode == 1 && !self)) {
        return FALSE;
    }
    return SetThreadPriority(handle, priority);
}

/// What kind of thread each is, by its first letter.
std::array<std::atomic<char>, 1 << 16> kinds{};

void Sleep(DWORD ms) {
    const s64 begin = Now();
    ::Sleep(ms);
    slept_ns += Now() - begin;
}

} // namespace StallBench

#define SuspendThread StallBench::Suspend
#define ResumeThread StallBench::Resume
#define Sleep StallBench::Sleep
#define SetThreadPriority StallBench::SetPriority
#include "common/nx2_sampler.cpp"
#undef SuspendThread
#undef ResumeThread
#undef Sleep
#undef SetThreadPriority
#undef CreateEvent

namespace {

using namespace std::chrono_literals;
using StallBench::Now;

std::atomic<bool> quit{};
std::atomic<u64> sink{};

template <typename Bottom>
[[clang::noinline]] u64 Deep(int depth, Bottom& bottom) {
    volatile u64 local[8]{static_cast<u64>(depth)};
    const u64 below = depth == 0 ? bottom() : Deep(depth - 1, bottom);
    return below + local[0];
}

/// The longest time in a window that a thread that never waits did not run, as the GPU thread
/// would see it, and how late a thread that wakes every 5 ms came, as the sound thread would.
std::atomic<s64> gpu_gap{};
std::atomic<s64> sound_late{};

void Raise(std::atomic<s64>& longest, s64 ns) {
    s64 before = longest.load(std::memory_order_relaxed);
    while (ns > before && !longest.compare_exchange_weak(before, ns, std::memory_order_relaxed)) {
    }
}

class Threads {
public:
    Threads(int waiting, int busy, int urgent) {
        for (int i = 0; i < waiting; ++i) {
            Start(fmt::format("Waiting_{}", i), Common::ThreadPriority::Normal, 4 + i % 24, [this, i] {
                while (!quit) {
                    if (i % 3 == 0) {
                        std::this_thread::sleep_for(10ms + std::chrono::milliseconds{i % 7});
                    } else {
                        std::unique_lock lock{mutex};
                        condition.wait_for(lock, 1h, [] { return quit.load(); });
                    }
                }
                return u64{};
            });
        }
        for (int i = 0; i < busy; ++i) {
            // Low as the shader workers, and Critical as the emulated CPU cores.
            const bool low = i % 2 == 0;
            const auto priority = i < urgent ? Common::ThreadPriority::Critical
                                  : low      ? Common::ThreadPriority::Low
                                             : Common::ThreadPriority::Normal;
            Start(fmt::format("{}_{}", i < urgent ? "Core" : low ? "Low" : "Busy", i), priority,
                  6 + i % 20, [i] {
                std::vector<u64> data(1 << 18, i);
                u64 sum = 0;
                while (!quit) {
                    for (size_t at = 0; at < data.size(); at += 7) {
                        sum += data[at] ^= sum;
                    }
                    if (i % 3 == 0) {
                        void* const memory = VirtualAlloc(nullptr, 1 << 20, MEM_RESERVE | MEM_COMMIT,
                                                          PAGE_READWRITE);
                        if (memory != nullptr) {
                            std::memset(memory, 1, 1 << 20);
                            VirtualFree(memory, 0, MEM_RELEASE);
                        }
                    }
                }
                return sum;
            });
        }
        Start("GPU", Common::ThreadPriority::Critical, 12, [] {
            s64 last = Now();
            while (!quit) {
                const s64 now = Now();
                Raise(gpu_gap, now - last);
                last = now;
            }
            return u64{};
        });
        Start("Sound", Common::ThreadPriority::High, 12, [] {
            const HANDLE timer = CreateWaitableTimerExW(
                nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            while (!quit) {
                LARGE_INTEGER due{};
                due.QuadPart = -50'000;
                const s64 begin = Now();
                SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0);
                WaitForSingleObject(timer, INFINITE);
                Raise(sound_late, Now() - begin - 5'000'000);
            }
            CloseHandle(timer);
            return u64{};
        });
        while (started < threads.size()) {
            std::this_thread::sleep_for(10ms);
        }
        std::this_thread::sleep_for(500ms);
    }

    ~Threads() {
        {
            std::scoped_lock lock{mutex};
            quit = true;
        }
        condition.notify_all();
        for (std::thread& thread : threads) {
            thread.join();
        }
        quit = false;
    }

    std::vector<int> Priorities() const {
        std::vector<int> result;
        for (const HANDLE handle : handles) {
            result.push_back(GetThreadPriority(handle));
        }
        return result;
    }

private:
    template <typename Bottom>
    void Start(std::string name, Common::ThreadPriority priority, int depth, Bottom bottom) {
        names.push_back(name);
        threads.emplace_back([this, name = std::move(name), priority, depth, bottom]() mutable {
            Common::SetCurrentThreadName(name.c_str());
            Common::SetCurrentThreadPriority(priority);
            ++started;
            StallBench::kinds[GetCurrentThreadId() / 4 % StallBench::kinds.size()] = name[0];
            sink += Deep(depth, bottom);
        });
        handles.push_back(threads.back().native_handle());
    }

    std::mutex mutex;
    std::condition_variable condition;
    std::vector<std::thread> threads;
    std::vector<HANDLE> handles;
    std::atomic<size_t> started{};

public:
    std::vector<std::string> names;
};

/// As in nx2_report_parts.cpp: a guest thread in a process of its own.
class GuestThread {
public:
    GuestThread(Kernel::KernelCore& kernel_, Kernel::KEvent* event)
        : kernel{kernel_}, host{kernel.RunOnHostCoreProcess("bench", [this, event] {
              Kernel::KThread* const thread = Kernel::GetCurrentThreadPointer(kernel);
              Kernel::KProcess* const process = thread->GetOwnerProcess();
              process->GetPageTable().GetImpl().Resize(20, 12);
              process->GetMemory().SetCurrentPageTable(*process);
              kernel.AppendNewProcess(process);
              ready = true;
              Kernel::KSynchronizationObject* object = &event->GetReadableEvent();
              s32 index = -1;
              Kernel::KSynchronizationObject::Wait(kernel, &index, &object, 1, -1);
              kernel.RemoveProcess(process);
          })} {
        while (!ready) {
            std::this_thread::yield();
        }
    }

private:
    Kernel::KernelCore& kernel;
    std::atomic<bool> ready{};
    std::jthread host;
};

void Print(const char* what, std::vector<s64> ns) {
    if (ns.empty()) {
        std::printf("  %-46s none\n", what);
        return;
    }
    std::ranges::sort(ns);
    const auto at = [&](double part) {
        return static_cast<double>(ns[static_cast<size_t>(part * static_cast<double>(ns.size() - 1))]) /
               1e6;
    };
    std::printf("  %-46s n %7zu  median %9.4f  p99 %9.4f  longest %9.4f ms\n", what, ns.size(),
                at(0.5), at(0.99), at(1.0));
}

void Measure(Core::System& system, const char* name, int mode, int busy, int urgent, bool with_report,
             int looks) {
    StallBench::mode = mode;
    const Threads threads{140, busy, urgent};
    std::printf("\n%s: mode %d, 140 waiting, %d busy, %d of them urgent, GPU, sound\n", name, mode,
                busy, urgent);
    std::fflush(stdout);
    const auto before = threads.Priorities();

    std::vector<s64> quiet_gpu;
    std::vector<s64> quiet_sound;
    for (int i = 0; i < looks; ++i) {
        gpu_gap = 0;
        sound_late = 0;
        std::this_thread::sleep_for(550ms);
        quiet_gpu.push_back(gpu_gap);
        quiet_sound.push_back(sound_late);
    }

    std::atomic<bool> reports_end{};
    std::atomic<int> reports{};
    std::atomic<int> left_raised{};
    std::thread reporter;
    const Tests::TempDir directory{"stall-look-bench"};
    if (with_report) {
        reporter = std::thread{[&] {
            Common::SetCurrentThreadName("Reporter");
            const std::atomic<bool> stop{false};
            while (!reports_end) {
                Core::Nx2Debug::BugBundle bundle{
                    system, {.trigger = "ui", .directory = directory.Path()}};
                bundle.Capture(stop);
                static_cast<void>(bundle.Write("bench"));
                ++reports;
                left_raised += GetThreadPriority(GetCurrentThread()) != THREAD_PRIORITY_NORMAL;
            }
        }};
    }

    StallBench::pause_count = 0;
    std::vector<s64> whole;
    std::vector<s64> working;
    std::vector<s64> sampling;
    std::vector<s64> guest;
    std::vector<s64> looked_gpu;
    std::vector<s64> looked_sound;
    for (int i = 0; i < looks; ++i) {
        gpu_gap = 0;
        sound_late = 0;
        // As StallWatch: each look on a thread of its own.
        std::thread{[&] {
            StallBench::is_look = true;
            StallBench::slept_ns = 0;
            const s64 begin = Now();
            const auto stall = Core::Nx2Debug::Look(system, Common::Nx2Activity::NowNs(),
                                                    [](Core::Nx2Debug::Stall) {});
            const s64 end = Now();
            left_raised += GetThreadPriority(GetCurrentThread()) != THREAD_PRIORITY_NORMAL;
            whole.push_back(end - begin);
            working.push_back(end - begin - StallBench::slept_ns);
            sampling.push_back(stall.host_done_ns - stall.begin_ns);
            guest.push_back(stall.guest_done_ns - stall.host_done_ns);
        }}.join();
        looked_gpu.push_back(gpu_gap);
        looked_sound.push_back(sound_late);
        if (urgent != 0) {
            std::printf("  look %d took %.1f ms\n", i, static_cast<double>(whole.back()) / 1e6);
            std::printf("    paused for %.1f ms in all\n", [] {
                s64 sum = 0;
                for (size_t at = 0; at < StallBench::pause_count; ++at) {
                    sum += StallBench::pauses[at].ns;
                }
                return static_cast<double>(sum) / 1e6;
            }());
            std::fflush(stdout);
        }
        std::this_thread::sleep_for(20ms);
    }
    const size_t count = (std::min)(StallBench::pause_count.load(), StallBench::pauses.size());
    reports_end = true;
    if (reporter.joinable()) {
        reporter.join();
        std::printf("  %d reports ran meanwhile\n", reports.load());
    }

    std::vector<s64> same_gpu;
    std::vector<s64> same_sound;
    for (int i = 0; urgent != 0 && i < looks; ++i) {
        gpu_gap = 0;
        sound_late = 0;
        std::this_thread::sleep_for(std::chrono::nanoseconds{whole[i]});
        same_gpu.push_back(gpu_gap);
        same_sound.push_back(sound_late);
    }
    const auto after = threads.Priorities();
    int changed = 0;
    for (size_t i = 0; i < before.size(); ++i) {
        if (before[i] != after[i]) {
            ++changed;
            std::printf("  %s: priority %d before, %d after\n", threads.names[i].c_str(), before[i],
                        after[i]);
        }
    }
    std::printf("  threads whose priority changed: %d of %zu; samplers left raised: %d\n", changed,
                before.size(), left_raised.load());
    CHECK(changed == 0);
    CHECK(left_raised == 0);

    std::vector<s64> by_look;
    std::vector<s64> by_report;
    for (size_t i = 0; i < count; ++i) {
        (StallBench::pauses[i].look ? by_look : by_report).push_back(StallBench::pauses[i].ns);
    }
    const auto over = [&](s64 ns) {
        return std::ranges::count_if(by_look, [ns](s64 pause) { return pause > ns; });
    };
    Print("whole look", whole);
    Print("look without its two waits", working);
    Print("until Lichii's threads were read", sampling);
    Print("then until the game's threads were read", guest);
    Print("one pause of one thread, by a look", by_look);
    for (const auto& [kind, what] :
         {std::pair{'W', "  of a waiting thread"}, std::pair{'B', "  of a busy normal thread"},
          std::pair{'L', "  of a busy low thread"}, std::pair{'C', "  of a busy urgent thread"},
          std::pair{'G', "  of the GPU thread"}, std::pair{'S', "  of the sound thread"}}) {
        std::vector<s64> of_kind;
        for (size_t i = 0; i < count; ++i) {
            const auto& pause = StallBench::pauses[i];
            if (pause.look &&
                StallBench::kinds[pause.thread / 4 % StallBench::kinds.size()] == kind) {
                of_kind.push_back(pause.ns);
            }
        }
        Print(what, std::move(of_kind));
    }
    Print("one pause of one thread, by a report", by_report);
    std::printf("  look pauses over 0.1 ms: %lld, over 1 ms: %lld, over 5 ms: %lld\n",
                static_cast<long long>(over(100'000)), static_cast<long long>(over(1'000'000)),
                static_cast<long long>(over(5'000'000)));
    Print("GPU thread, longest gap in 0.55 s, no look", quiet_gpu);
    Print("GPU thread, longest gap in a look", looked_gpu);
    Print("sound thread, latest wake in 0.55 s, no look", quiet_sound);
    Print("sound thread, latest wake in a look", looked_sound);
    Print("GPU thread, longest gap, as long as each look", same_gpu);
    Print("sound thread, latest wake, as long as each look", same_sound);
    std::fflush(stdout);
    CHECK(whole.size() == static_cast<size_t>(looks));
}

} // Anonymous namespace

TEST_CASE("How long a look at a stall takes", "[.stall_look]") {
    SysmixTests::Context context;
    Kernel::KernelCore& kernel = context.system.Kernel();
    Service::KernelHelpers::ServiceContext service{context.system, "bench"};
    Kernel::KEvent* const event = service.CreateEvent("bench");
    {
        std::vector<std::unique_ptr<GuestThread>> guests;
        for (int i = 0; i < 20; ++i) {
            guests.push_back(std::make_unique<GuestThread>(kernel, event));
        }
        std::this_thread::sleep_for(200ms);
        std::printf("%u processors\n", std::thread::hardware_concurrency());
        Measure(context.system, "Full load", 2, 10, 0, false, 200);
        Measure(context.system, "Overload", 2, 12, 3, false, 30);
        event->Signal(kernel);
    }
    service.CloseEvent(event);
}

#endif
