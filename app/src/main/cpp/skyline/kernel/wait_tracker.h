// SPDX-License-Identifier: MPL-2.0

#pragma once

#include <atomic>
#include <chrono>
#include <mutex>
#include <common.h>
#include "types/KThread.h"

namespace skyline::kernel {
    /**
     * @brief Records what each guest thread is blocked on so that threads which stay blocked can be reported (see BlockedThreadMonitor)
     * @details Blocking SVCs create a WaitTracker::Scope for the duration of their wait. While the "log blocked threads" option is disabled a Scope costs a single relaxed atomic load
     * and does nothing else, nothing is recorded and no lock is taken
     * @note Only host-side information is recorded: the guest PC/LR of the caller is not available inside SVC handlers, so a wait is described by the SVC and the kernel object/guest address it waits on
     */
    class WaitTracker {
      public:
        using Record = type::KThread::WaitRecord;

        static inline std::atomic<bool> Enabled{false}; //!< If waits are currently being recorded, mirrors the `logBlockedThreads` setting

        /**
         * @brief RAII object that marks the calling guest thread as blocked until it goes out of scope
         */
        class Scope {
          private:
            type::KThread *thread{}; //!< The thread whose record was filled in, null if tracking was disabled when the scope was created

          public:
            /**
             * @param fill A callable taking a `Record &`, it describes the wait and is only invoked when tracking is enabled (it runs without any lock held)
             */
            template<typename Fill>
            Scope(const DeviceState &state, Record::Kind kind, Fill &&fill) {
                if (!Enabled.load(std::memory_order_relaxed) || !state.thread)
                    return;

                Record record{};
                record.kind = kind;
                record.start = std::chrono::steady_clock::now();
                fill(record);

                thread = state.thread.get();
                std::scoped_lock lock{thread->waitRecordMutex};
                record.episode = ++thread->waitEpisode;
                thread->waitRecord = record;
            }

            Scope(const Scope &) = delete;

            Scope &operator=(const Scope &) = delete;

            ~Scope() {
                if (!thread)
                    return;

                std::scoped_lock lock{thread->waitRecordMutex};
                thread->waitRecord.kind = Record::Kind::None;
            }
        };

        /**
         * @brief Attaches the name of the HLE service function being executed to the IPC wait of the calling thread
         * @param function A string with static storage duration (the `name` of a ServiceFunctionDescriptor)
         */
        static void SetIpcFunction(const DeviceState &state, const char *function) {
            if (!Enabled.load(std::memory_order_relaxed) || !state.thread)
                return;

            std::scoped_lock lock{state.thread->waitRecordMutex};
            if (state.thread->waitRecord.kind == Record::Kind::Ipc)
                state.thread->waitRecord.ipcFunction = function;
        }
    };
}
