// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/assert.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/k_worker_task.h"
#include "core/hle/kernel/k_worker_task_manager.h"
#include "core/hle/kernel/kernel.h"

namespace Kernel {

KWorkerTask::KWorkerTask(KernelCore& kernel) : KSynchronizationObject{kernel} {}

void KWorkerTask::DoWorkerTask(KernelCore& kernel) {
    if (auto* const thread = this->DynamicCast<KThread*>(); thread != nullptr) {
        return thread->DoWorkerTaskImpl(kernel);
    } else {
        auto* const process = this->DynamicCast<KProcess*>();
        ASSERT(process != nullptr);

        return process->DoWorkerTaskImpl(kernel);
    }
}

KWorkerTaskManager::KWorkerTaskManager()
    : m_waiting_thread(std::make_unique<Common::ThreadWorker>(1, "KWorkerTaskManager")) {}

void KWorkerTaskManager::AddTask(KernelCore& kernel, WorkerType type, KWorkerTask* task) {
    ASSERT(type <= WorkerType::Count);
    kernel.WorkerTaskManager().AddTask(kernel, task);
}

void KWorkerTaskManager::AddTask(KernelCore& kernel, KWorkerTask* task) {
    KScopedSchedulerLock sl(kernel);
    m_waiting_thread->QueueWork([&kernel, task]() {
        // Do the task.
        task->DoWorkerTask(kernel);
    });
}

bool KWorkerTaskManager::WaitForTasks(std::chrono::nanoseconds limit) {
    if (m_waiting_thread->WaitForRequestsOrDrop(limit)) {
        return true;
    }
    // Leaked on purpose: destroying it joins the stuck thread.
    static_cast<void>(m_waiting_thread.release());
    m_waiting_thread = std::make_unique<Common::ThreadWorker>(1, "KWorkerTaskManager");
    return false;
}

} // namespace Kernel
