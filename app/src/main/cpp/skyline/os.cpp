// SPDX-License-Identifier: MPL-2.0
// Copyright © 2020 Skyline Team and Contributors (https://github.com/skyline-emu/)

#include "gpu.h"
#include "nce.h"
#include "nce/guest.h"
#include "kernel/types/KProcess.h"
#include "vfs/os_backing.h"
#include "loader/nro.h"
#include "loader/nso.h"
#include "loader/nca.h"
#include "loader/nsp.h"
#include "loader/xci.h"
#include "os.h"
#include "stall_watchdog.h"
#include "blocked_thread_monitor.h"
#include "common/settings.h"

namespace skyline::kernel {
    OS::OS(
        std::shared_ptr<JvmManager> &jvmManager,
        std::shared_ptr<Settings> &settings,
        std::string publicAppFilesPath,
        std::string privateAppFilesPath,
        std::string nativeLibraryPath,
        std::string deviceTimeZone,
        std::shared_ptr<vfs::FileSystem> assetFileSystem)
        : nativeLibraryPath(std::move(nativeLibraryPath)),
          publicAppFilesPath(std::move(publicAppFilesPath)),
          privateAppFilesPath(std::move(privateAppFilesPath)),
          deviceTimeZone(std::move(deviceTimeZone)),
          assetFileSystem(std::move(assetFileSystem)),
          state(this, jvmManager, settings),
          serviceManager(state) {}

    void OS::Execute(int romFd, loader::RomFormat romType) {
        Logger::Info("Boot: Execute() entered (RomFormat {})", static_cast<int>(romType)); // Boot breadcrumbs are Info on purpose: Info lines are flushed immediately so the last one survives a native crash
        auto romFile{std::make_shared<vfs::OsBacking>(romFd)};
        auto keyStore{std::make_shared<crypto::KeyStore>(privateAppFilesPath + "keys/")};

        state.loader = [&]() -> std::shared_ptr<loader::Loader> {
            switch (romType) {
                case loader::RomFormat::NRO:
                    return std::make_shared<loader::NroLoader>(std::move(romFile));
                case loader::RomFormat::NSO:
                    return std::make_shared<loader::NsoLoader>(std::move(romFile));
                case loader::RomFormat::NCA:
                    return std::make_shared<loader::NcaLoader>(std::move(romFile), std::move(keyStore));
                case loader::RomFormat::NSP:
                    return std::make_shared<loader::NspLoader>(romFile, keyStore);
                case loader::RomFormat::XCI:
                    return std::make_shared<loader::XciLoader>(romFile, keyStore);
                default:
                    throw exception("Unsupported ROM extension.");
            }
        }();

        Logger::Info("Boot: Loader constructed");

        Logger::Info("Boot: GPU::Initialise begin");
        state.gpu->Initialise();
        Logger::Info("Boot: GPU::Initialise end");

        auto &process{state.process};
        process = std::make_shared<kernel::type::KProcess>(state);
        Logger::Info("Boot: KProcess created");

        Logger::Info("Boot: LoadProcessData begin");
        auto entry{state.loader->LoadProcessData(process, state)};
        Logger::Info("Boot: LoadProcessData end");
        auto &nacp{state.loader->nacp};
        if (nacp) {
            std::string name{nacp->GetApplicationName(language::ApplicationLanguage::AmericanEnglish)}, publisher{nacp->GetApplicationPublisher(language::ApplicationLanguage::AmericanEnglish)};
            if (name.empty())
                name = nacp->GetApplicationName(nacp->GetFirstSupportedTitleLanguage());
            if (publisher.empty())
                publisher = nacp->GetApplicationPublisher(nacp->GetFirstSupportedTitleLanguage());
            Logger::InfoNoPrefix(R"(Starting "{}" ({}) v{} by "{}")", name, nacp->GetSaveDataOwnerId(), nacp->GetApplicationVersion(), publisher);
        }

        StallWatchdog stallWatchdog{state}; // Reports a frozen game (no frame presented), it is joined when this function returns

        // Mirror the "log blocked threads" option into the wait tracker (it can change while the game runs), the monitor reports threads that stay blocked and is joined when this function returns
        WaitTracker::Enabled = *state.settings->logBlockedThreads;
        state.settings->logBlockedThreads.AddCallback([](const bool &enabled) { WaitTracker::Enabled = enabled; });
        BlockedThreadMonitor blockedThreadMonitor{state};

        Logger::Info("Boot: InitializeHeapTls begin");
        process->InitializeHeapTls();
        Logger::Info("Boot: InitializeHeapTls end, creating main thread");
        auto thread{process->CreateThread(entry)};
        if (thread) {
            Logger::Info("Starting main HOS thread");
            Logger::EmulationContext.Flush();
            thread->Start(true);
            process->Kill(true, true, true);
        }
    }
}
