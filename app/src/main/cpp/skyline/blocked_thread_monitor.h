// SPDX-License-Identifier: MPL-2.0

#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <pthread.h>
#include <common.h>
#include <loader/loader.h>
#include <kernel/svc.h>
#include <kernel/wait_tracker.h>
#include <kernel/types/KProcess.h>

extern std::atomic<skyline::u64> PresentedFrames; //!< The amount of frames presented so far, defined next to the presentation engine and also used by the StallWatchdog

namespace skyline {
    /**
     * @brief Diagnostic thread, enabled by the "log blocked threads" option, that reports guest threads which stay blocked without being woken up
     * @details Once a second it looks at every guest thread and logs (at Info level):
     * - each thread the first time it is seen, with its entry function and arguments, which tells threads apart and maps them to the functions they run
     * - each thread that has been blocked for 5s, with what it is blocked on (SVC, kernel object, guest mutex/condition variable/address, service function of an IPC request)
     * and the thread that owns the mutex it waits for, following the chain so that deadlocks show up as such, then again after 10s, 20s... up to every 120s
     * - the end of a wait that had been reported
     * It only reads state and never touches the emulation, it is destroyed (and joined) when the emulation ends.
     * @note A thread's name is stored in guest memory by the game and can't be read from the host, so threads are identified by id and entry point instead
     * @note Threads that start and exit between two checks are not seen
     */
    class BlockedThreadMonitor {
      private:
        using Record = kernel::type::KThread::WaitRecord;
        using Kind = Record::Kind;
        using Threads = std::vector<std::shared_ptr<kernel::type::KThread>>;

        static constexpr std::chrono::seconds Period{1};
        static constexpr std::chrono::seconds FirstReport{5}; //!< How long a thread has to be blocked before it is reported
        static constexpr std::chrono::seconds MaxReportInterval{120}; //!< The reports for a thread that stays blocked back off up to this interval
        static constexpr size_t MaxChainDepth{8};
        static constexpr std::chrono::seconds FirstStallReport{10}; //!< How long no frame has to have been presented for before the threads that aren't blocked are listed

        /**
         * @brief What is known about a blocked thread that has been reported
         */
        struct Reported {
            u64 episode; //!< The WaitRecord episode that was reported
            std::chrono::seconds nextReport; //!< How long the thread has to have been blocked for the next report
            std::chrono::seconds lastWaited; //!< How long the thread was blocked when it was last seen
        };

        const DeviceState &state;
        std::mutex mutex;
        std::condition_variable condition;
        bool stop{};
        std::thread thread;

        // The members below are only accessed by the monitor thread
        std::unordered_set<size_t> knownThreads; //!< The ids of the threads that were already logged
        std::unordered_map<size_t, Reported> reported; //!< Threads that are currently blocked and have been reported, by id
        std::unordered_map<size_t, Reported> reportedHost; //!< Threads that are currently stuck in the memory trap handler or waiting for the GPU and have been reported, by id
        std::unordered_map<size_t, std::string> entryNames; //!< Cache of the symbolised entry points, by thread id
        std::unordered_map<size_t, u64> previousSvcCounts; //!< The SVC count of each thread at the previous scan, by thread id
        u64 lastFrames{}; //!< The amount of frames that had been presented at the last scan
        std::chrono::steady_clock::time_point lastFrameChange; //!< When the amount of presented frames last changed
        std::chrono::seconds nextStallReport{FirstStallReport}; //!< How long no frame has to have been presented for the next report of the threads that aren't blocked

        /**
         * @return A description of a guest address (symbol and executable if it's inside one that was loaded)
         */
        std::string Symbolize(void *address) const {
            if (!state.loader)
                return fmt::format("0x{:X}", reinterpret_cast<uintptr_t>(address));

            auto trace{state.loader->GetStackTrace(std::vector<void *>{address})};
            constexpr std::string_view prefix{"\n* "};
            if (trace.compare(0, prefix.size(), prefix) == 0)
                trace.erase(0, prefix.size());
            return trace;
        }

        /**
         * @return The executable a guest data address belongs to as a suffix (e.g. " [main]"), empty if it isn't inside a loaded executable
         */
        std::string Module(u64 address) const {
            if (!state.loader)
                return {};

            auto symbol{state.loader->ResolveSymbol(reinterpret_cast<void *>(address))};
            if (symbol.executableName.empty())
                return {};
            return fmt::format(" [{}]", symbol.executableName);
        }

        static std::string FormatTimeout(i64 timeout) {
            if (timeout < 0)
                return "infinite";
            return fmt::format("{} ms", timeout / 1000000);
        }

        static const char *TypeName(kernel::type::KType type) {
            switch (type) {
                case kernel::type::KType::KThread:
                    return "thread";
                case kernel::type::KType::KProcess:
                    return "process";
                case kernel::type::KType::KSharedMemory:
                    return "shared memory";
                case kernel::type::KType::KTransferMemory:
                    return "transfer memory";
                case kernel::type::KType::KPrivateMemory:
                    return "private memory";
                case kernel::type::KType::KSession:
                    return "session";
                case kernel::type::KType::KEvent:
                    return "event";
            }
            return "unknown";
        }

        static const char *ArbitrationName(u32 type) {
            switch (static_cast<kernel::type::KProcess::ArbitrationType>(type)) {
                case kernel::type::KProcess::ArbitrationType::WaitIfLessThan:
                    return "wait if less than";
                case kernel::type::KProcess::ArbitrationType::DecrementAndWaitIfLessThan:
                    return "decrement and wait if less than";
                case kernel::type::KProcess::ArbitrationType::WaitIfEqual:
                    return "wait if equal";
            }
            return "unknown type";
        }

        /**
         * @return What a thread is blocked on and, where it can be told, what it needs to be woken up
         */
        std::string DescribeWait(const Record &record) const {
            switch (record.kind) {
                case Kind::None:
                    return "not blocked";

                case Kind::Sleep:
                    return fmt::format("sleeping for {} (svcSleepThread)", FormatTimeout(record.timeout));

                case Kind::Synchronization: {
                    std::string objects;
                    for (size_t i{}; i < record.syncHandleCount; i++) {
                        const auto &object{record.syncHandles[i]};
                        objects += fmt::format("{}0x{:X} ({}", i ? ", " : "", object.handle, TypeName(object.type));
                        if (object.threadId >= 0)
                            objects += fmt::format(" T{}", object.threadId);
                        objects += ")";
                    }
                    if (record.syncHandleTotal > record.syncHandleCount)
                        objects += fmt::format(" and {} more", record.syncHandleTotal - record.syncHandleCount);

                    return fmt::format("waiting for one of its kernel objects to be signalled (svcWaitSynchronization), timeout {}: {}", FormatTimeout(record.timeout), objects);
                }

                case Kind::MutexLock: {
                    std::string owner;
                    if (record.ownerThreadId >= 0)
                        owner = fmt::format(", currently held by T{}", record.ownerThreadId);
                    else
                        owner = fmt::format(", its owner handle 0x{:X} doesn't match any thread", record.handle);
                    return fmt::format("waiting to lock the guest mutex 0x{:X}{} (svcArbitrateLock){}", record.address, Module(record.address), owner);
                }

                case Kind::ConditionVariable:
                    return fmt::format("waiting on the condition variable 0x{:X}{} with mutex 0x{:X}{} (svcWaitProcessWideKeyAtomic), timeout {}; it needs another thread to signal it", record.address, Module(record.address), record.secondAddress, Module(record.secondAddress), FormatTimeout(record.timeout));

                case Kind::Address:
                    return fmt::format("waiting on the guest address 0x{:X}{} (svcWaitForAddress, {}, value {}), timeout {}; it needs another thread to signal that address", record.address, Module(record.address), ArbitrationName(record.arbitrationType), record.value, FormatTimeout(record.timeout));

                case Kind::Ipc:
                    return fmt::format("waiting for a service to answer (svcSendSyncRequest on session handle 0x{:X}): {}", record.handle, record.ipcFunction ? record.ipcFunction : "request not decoded yet");
            }
            return "blocked";
        }

        /**
         * @brief A copy of what a thread is doing inside the host
         */
        struct HostSnapshot {
            u8 trapPhase{};
            u64 trapAddress{};
            u64 trapStart{};
            u8 fenceWait{};
            u64 fenceStart{};
        };

        static HostSnapshot ReadHostActivity(const kernel::type::KThread::HostActivity &activity) {
            HostSnapshot snapshot;
            snapshot.trapPhase = activity.trapPhase.load(std::memory_order_acquire);
            snapshot.trapAddress = activity.trapAddress.load(std::memory_order_relaxed);
            snapshot.trapStart = activity.trapStart.load(std::memory_order_relaxed);
            snapshot.fenceWait = activity.fenceWait.load(std::memory_order_acquire);
            snapshot.fenceStart = activity.fenceStart.load(std::memory_order_relaxed);
            return snapshot;
        }

        /**
         * @return When the thread's current stay inside the host started (0 if it isn't in the trap handler or waiting for the GPU), it identifies the stay
         */
        static u64 HostStart(const HostSnapshot &host) {
            if (host.trapPhase)
                return host.trapStart;
            return host.fenceWait ? host.fenceStart : 0;
        }

        static u64 SecondsSince(u64 start, u64 nowNanoseconds) {
            return start < nowNanoseconds ? (nowNanoseconds - start) / 1000000000ULL : 0;
        }

        /**
         * @return What a thread that doesn't enter the kernel is doing inside the host, empty if it isn't in the memory trap handler or waiting for the GPU
         */
        std::string DescribeHostActivity(const HostSnapshot &host, u64 nowNanoseconds) const {
            using Phase = kernel::WaitTracker::TrapPhase;
            std::string text;

            if (host.trapPhase) {
                const char *phase;
                switch (static_cast<Phase>(host.trapPhase)) {
                    case Phase::WaitingForTrapMutex:
                        phase = "waiting for the global trap mutex";
                        break;
                    case Phase::RunningCallbacks:
                        phase = "running the callbacks that synchronise guest memory with the GPU while holding the global trap mutex";
                        break;
                    default:
                        phase = "locking a GPU resource";
                        break;
                }
                text += fmt::format("inside the memory trap handler for {} s (guest address 0x{:X}{}), {}", SecondsSince(host.trapStart, nowNanoseconds), host.trapAddress, Module(host.trapAddress), phase);
            }

            if (host.fenceWait) {
                bool submission{static_cast<kernel::WaitTracker::FenceWait>(host.fenceWait) == kernel::WaitTracker::FenceWait::Submission};
                text += fmt::format("{}waiting for {} for {} s", text.empty() ? "" : "; ", submission ? "a GPU command buffer to be submitted" : "the GPU to finish a command buffer (fence, no timeout)", SecondsSince(host.fenceStart, nowNanoseconds));
            }

            return text;
        }

        static const char *SvcName(u16 id) {
            if (id < kernel::svc::SvcTable.size() && kernel::svc::SvcTable[id].name)
                return kernel::svc::SvcTable[id].name;
            return "unknown";
        }

        /**
         * @return What a thread that isn't blocked has been doing, from how many SVCs it made during the last second
         */
        static std::string DescribeActivity(u64 svcCalls, u16 lastSvc) {
            if (svcCalls == 0)
                return "no kernel call in the last second: it is running guest code without entering the kernel (e.g. a busy loop) or is stuck inside the host";
            return fmt::format("{} kernel calls in the last second, the last one was {} (0x{:X})", svcCalls, SvcName(lastSvc), lastSvc);
        }

        /**
         * @return The thread's id, handle, scheduling parameters and entry point
         */
        std::string DescribeThread(size_t id, const kernel::type::KThread &guestThread) {
            auto [entry, inserted] = entryNames.try_emplace(id);
            if (inserted)
                entry->second = Symbolize(guestThread.entry);

            return fmt::format("T{} (handle 0x{:X}, priority {}, core {}, entry {}, argument 0x{:X})", id, guestThread.handle, static_cast<int>(guestThread.priority.load()), static_cast<int>(guestThread.coreId), entry->second, guestThread.entryArgument);
        }

        /**
         * @return What the owner of the mutex that `id` is blocked on is doing, repeated along the chain of owners, empty if `id` isn't waiting for a mutex
         * @note A cycle in the chain is a deadlock
         */
        std::string DescribeOwnerChain(size_t id, const std::vector<Record> &records, const Threads &threads) const {
            std::string chain;
            std::vector<size_t> visited{id};
            size_t current{id};

            for (size_t depth{}; depth < MaxChainDepth; depth++) {
                const auto &record{records[current]};
                if (record.kind != Kind::MutexLock || record.ownerThreadId < 0 || static_cast<size_t>(record.ownerThreadId) >= records.size())
                    break;

                auto owner{static_cast<size_t>(record.ownerThreadId)};
                if (owner == current) {
                    chain += fmt::format("\n    SELF-LOCK: T{} waits for a mutex whose owner is T{} itself, it can never be woken up", current, current);
                    break;
                }
                if (std::find(visited.begin(), visited.end(), owner) != visited.end()) {
                    chain += fmt::format("\n    DEADLOCK: T{} holds a mutex that T{} waits for and is itself waiting for a mutex held by a thread in this chain", owner, current);
                    break;
                }
                visited.push_back(owner);

                if (threads[owner] && threads[owner]->killed) {
                    chain += fmt::format("\n    owner T{} has exited without unlocking the mutex", owner);
                    break;
                }

                const auto &ownerRecord{records[owner]};
                if (ownerRecord.kind == Kind::None) {
                    chain += fmt::format("\n    owner T{} is not blocked: it is running or ready and simply hasn't released the mutex", owner);
                    break;
                }

                chain += fmt::format("\n    owner T{} is itself {}", owner, DescribeWait(ownerRecord));
                current = owner;
            }

            return chain;
        }

        void Scan() {
            if (!state.process)
                return;

            Threads threads;
            if (!state.process->TryCopyThreads(threads))
                return; // The thread list is being modified (thread creation or kill), try again next period

            const auto now{std::chrono::steady_clock::now()};
            const u64 nowNanoseconds{kernel::WaitTracker::NowNanoseconds()};

            const u64 frames{PresentedFrames.load(std::memory_order_relaxed)};
            if (frames != lastFrames) {
                lastFrames = frames;
                lastFrameChange = now;
                nextStallReport = FirstStallReport;
            }

            // Take a consistent copy of every record first so that the owner chains are computed from the same instant
            std::vector<Record> records(threads.size());
            std::vector<u64> svcCalls(threads.size());
            std::vector<u16> lastSvcs(threads.size());
            std::vector<HostSnapshot> hosts(threads.size());
            for (size_t id{}; id < threads.size(); id++) {
                if (!threads[id])
                    continue;
                {
                    std::scoped_lock lock{threads[id]->waitRecordMutex};
                    records[id] = threads[id]->waitRecord;
                }

                u64 count{threads[id]->svcCount.load(std::memory_order_relaxed)};
                u64 &previous{previousSvcCounts[id]};
                svcCalls[id] = count - previous;
                previous = count;
                lastSvcs[id] = threads[id]->lastSvc.load(std::memory_order_relaxed);
                hosts[id] = ReadHostActivity(threads[id]->hostActivity);
            }

            for (size_t id{}; id < threads.size(); id++) {
                const auto &guestThread{threads[id]};
                if (!guestThread)
                    continue;

                if (knownThreads.insert(id).second)
                    Logger::Info("BlockedThreads: thread {}", DescribeThread(id, *guestThread));

                auto &record{records[id]};
                if (guestThread->killed)
                    record.kind = Kind::None; // A thread that exited while blocked (e.g. killed) leaves a stale record behind

                auto it{reported.find(id)};
                if (it != reported.end() && (record.kind == Kind::None || it->second.episode != record.episode)) {
                    Logger::Info("BlockedThreads: T{} is no longer blocked (it had been blocked for at least {} s)", id, it->second.lastWaited.count());
                    reported.erase(it);
                    it = reported.end();
                }

                if (record.kind == Kind::None)
                    continue;

                auto waited{std::chrono::duration_cast<std::chrono::seconds>(now - record.start)};
                if (it == reported.end()) {
                    if (waited < FirstReport)
                        continue;
                    reported.emplace(id, Reported{record.episode, FirstReport * 2, waited});
                } else {
                    it->second.lastWaited = waited;
                    if (waited < it->second.nextReport)
                        continue;
                    it->second.nextReport = std::min(it->second.nextReport * 2, MaxReportInterval);
                }

                Logger::Info("BlockedThreads: {}\n    blocked for {} s: {}{}", DescribeThread(id, *guestThread), waited.count(), DescribeWait(record), DescribeOwnerChain(id, records, threads));
            }

            // The threads that hold the memory trap mutex while running callbacks, the ones waiting for the mutex are stuck behind them
            std::string trapHolders;
            for (size_t id{}; id < threads.size(); id++) {
                using Phase = kernel::WaitTracker::TrapPhase;
                auto phase{static_cast<Phase>(hosts[id].trapPhase)};
                if (threads[id] && !threads[id]->killed && (phase == Phase::RunningCallbacks || phase == Phase::LockingResource))
                    trapHolders += fmt::format("{}T{} ({} s)", trapHolders.empty() ? "" : ", ", id, SecondsSince(hosts[id].trapStart, nowNanoseconds));
            }

            // Guest threads that look like they run guest code can actually be stuck inside the host: in the memory trap handler or waiting for the GPU
            for (size_t id{}; id < threads.size(); id++) {
                const auto &guestThread{threads[id]};
                if (!guestThread)
                    continue;

                u64 hostStart{guestThread->killed ? 0 : HostStart(hosts[id])};
                auto it{reportedHost.find(id)};
                if (it != reportedHost.end() && (hostStart == 0 || it->second.episode != hostStart)) {
                    Logger::Info("BlockedThreads: T{} is no longer stuck in the host (it had been for at least {} s)", id, it->second.lastWaited.count());
                    reportedHost.erase(it);
                    it = reportedHost.end();
                }

                if (hostStart == 0)
                    continue;

                auto waited{std::chrono::seconds(SecondsSince(hostStart, nowNanoseconds))};
                if (it == reportedHost.end()) {
                    if (waited < FirstReport)
                        continue;
                    reportedHost.emplace(id, Reported{hostStart, FirstReport * 2, waited});
                } else {
                    it->second.lastWaited = waited;
                    if (waited < it->second.nextReport)
                        continue;
                    it->second.nextReport = std::min(it->second.nextReport * 2, MaxReportInterval);
                }

                std::string holders;
                if (hosts[id].trapPhase == static_cast<u8>(kernel::WaitTracker::TrapPhase::WaitingForTrapMutex) && !trapHolders.empty())
                    holders = fmt::format("\n    the trap mutex is held by: {}", trapHolders);

                Logger::Info("BlockedThreads: {}\n    {}{}", DescribeThread(id, *guestThread), DescribeHostActivity(hosts[id], nowNanoseconds), holders);
            }

            // When the game doesn't present frames, the threads that aren't blocked are the ones that can explain why: they either keep polling the kernel, spin without entering it or are stuck inside the host
            auto stalledFor{std::chrono::duration_cast<std::chrono::seconds>(now - lastFrameChange)};
            if (stalledFor >= nextStallReport) {
                nextStallReport = std::min(nextStallReport * 2, MaxReportInterval);

                std::string message{fmt::format("BlockedThreads: no frame presented for {} s ({} frames in total), threads that are not blocked:", stalledFor.count(), frames)};
                size_t blocked{};
                for (size_t id{}; id < threads.size(); id++) {
                    const auto &guestThread{threads[id]};
                    if (!guestThread || guestThread->killed)
                        continue;
                    if (records[id].kind != Kind::None) {
                        blocked++;
                        continue;
                    }

                    std::string host{DescribeHostActivity(hosts[id], nowNanoseconds)};
                    message += fmt::format("\n    {}: {}", DescribeThread(id, *guestThread), host.empty() ? DescribeActivity(svcCalls[id], lastSvcs[id]) : fmt::format("{} ({} kernel calls in the last second)", host, svcCalls[id]));
                }
                message += fmt::format("\n    {} other threads are blocked", blocked);
                if (!trapHolders.empty())
                    message += fmt::format("\n    threads holding the memory trap mutex: {}", trapHolders);
                Logger::Info("{}", message);
            }
        }

        void Run() {
            pthread_setname_np(pthread_self(), "Sky-BlockedThr");

            bool wasEnabled{};
            std::unique_lock lock{mutex};
            while (!condition.wait_for(lock, Period, [this] { return stop; })) {
                bool enabled{kernel::WaitTracker::Enabled.load(std::memory_order_relaxed)};
                if (!enabled) {
                    if (wasEnabled) {
                        wasEnabled = false;
                        reported.clear();
                        reportedHost.clear();
                    }
                    continue;
                }

                if (!wasEnabled) {
                    wasEnabled = true;
                    knownThreads.clear(); // Enabling the option while the game runs lists every existing thread
                    previousSvcCounts.clear();
                    lastFrames = PresentedFrames.load(std::memory_order_relaxed);
                    lastFrameChange = std::chrono::steady_clock::now();
                    nextStallReport = FirstStallReport;
                    Logger::Info("BlockedThreads: reporting threads blocked for {} s or more", FirstReport.count());
                }

                lock.unlock(); // The scan only touches members that belong to this thread
                Scan();
                lock.lock();
            }
        }

      public:
        BlockedThreadMonitor(const DeviceState &state) : state{state}, thread{&BlockedThreadMonitor::Run, this} {}

        ~BlockedThreadMonitor() {
            {
                std::scoped_lock lock{mutex};
                stop = true;
            }
            condition.notify_all();
            thread.join();
        }
    };
}
