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

        enum class TrapPhase : u8 {
            None,
            WaitingForTrapMutex, //!< Waiting for the global mutex that protects the memory traps
            RunningCallbacks, //!< Holding the trap mutex while running the callbacks that synchronise guest memory with the GPU
            LockingResource, //!< Locking a GPU resource outside of the trap mutex
        };

        enum class FenceWait : u8 {
            None,
            Submission, //!< Waiting for a command buffer to be submitted to the GPU
            Completion, //!< Waiting for the GPU to finish a command buffer
        };

        static u64 NowNanoseconds() {
            return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
        }

        /**
         * @brief Marks the calling guest thread as being inside the memory trap handler (the handler runs inside a signal handler, so this only uses atomics)
         */
        class TrapScope {
          private:
            type::KThread *thread{};

          public:
            TrapScope(const DeviceState &state, const void *address) {
                if (!Enabled.load(std::memory_order_relaxed) || !state.thread)
                    return;

                thread = state.thread.get();
                auto &activity{thread->hostActivity};
                activity.trapAddress.store(reinterpret_cast<u64>(address), std::memory_order_relaxed);
                activity.trapStart.store(NowNanoseconds(), std::memory_order_relaxed);
                activity.trapPhase.store(static_cast<u8>(TrapPhase::WaitingForTrapMutex), std::memory_order_release);
            }

            void SetPhase(TrapPhase phase) {
                if (thread)
                    thread->hostActivity.trapPhase.store(static_cast<u8>(phase), std::memory_order_release);
            }

            TrapScope(const TrapScope &) = delete;

            TrapScope &operator=(const TrapScope &) = delete;

            ~TrapScope() {
                if (thread)
                    thread->hostActivity.trapPhase.store(static_cast<u8>(TrapPhase::None), std::memory_order_release);
            }
        };

        /**
         * @brief Marks the calling guest thread as waiting for the GPU, host threads that aren't guest threads are ignored
         * @note Scopes nest, the previous state is restored when one ends
         */
        class FenceScope {
          private:
            type::KThread *thread{};
            u8 previousWait{};
            u64 previousStart{};

          public:
            explicit FenceScope(FenceWait wait) {
                if (!Enabled.load(std::memory_order_relaxed) || !DeviceState::thread)
                    return;

                thread = DeviceState::thread.get();
                auto &activity{thread->hostActivity};
                previousWait = activity.fenceWait.load(std::memory_order_relaxed);
                previousStart = activity.fenceStart.load(std::memory_order_relaxed);
                activity.fenceStart.store(NowNanoseconds(), std::memory_order_relaxed);
                activity.fenceWait.store(static_cast<u8>(wait), std::memory_order_release);
            }

            FenceScope(const FenceScope &) = delete;

            FenceScope &operator=(const FenceScope &) = delete;

            ~FenceScope() {
                if (!thread)
                    return;

                auto &activity{thread->hostActivity};
                activity.fenceStart.store(previousStart, std::memory_order_relaxed);
                activity.fenceWait.store(previousWait, std::memory_order_release);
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
