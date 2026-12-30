#include "PCH.h"

#include "CellWorldspaceGuard.h"
#include "Config.h"
#include "DoorPrefetchHook.h"
#include "GameSettingTweaks.h"
#include "LoadingLoopHook.h"

#include <Windows.h>
#include <ShlObj.h>  // SHGetKnownFolderPath / FOLDERID_Documents
#pragma comment(lib, "Shell32.lib")
#include <psapi.h>  // GetProcessMemoryInfo
#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "version.lib")  // GetFileVersionInfoW

#include <share.h>  // _SH_DENYNO

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>

using namespace FasterLoadscreens;

namespace
{
    // Resolve the SKSE log folder explicitly rather than logger::log_directory(), which on some 1.6.1170 setups resolves to My Games\Skyrim.INI\SKSE instead of the real documents folder.
    // Same folder names as SKSE itself: GOG builds (no steam_api64.dll next to the exe) log under "Skyrim Special Edition GOG".
    std::filesystem::path ResolveLogDir()
    {
        std::filesystem::path dir;
        PWSTR docs = nullptr;
        if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs)) && docs) {
            dir = docs;
        }
        if (docs) {
            ::CoTaskMemFree(docs);
        }
        if (dir.empty()) {
            return {};
        }
        dir /= L"My Games";

        wchar_t exe[MAX_PATH]{};
        ::GetModuleFileNameW(nullptr, exe, MAX_PATH);
        const std::filesystem::path exePath(exe);
        const std::wstring fname = exePath.filename().wstring();
        const bool isVR = fname.find(L"VR") != std::wstring::npos ||
                          fname.find(L"vr") != std::wstring::npos;

        std::error_code ec;
        const bool isSteam = std::filesystem::exists(exePath.parent_path() / L"steam_api64.dll", ec);
        dir /= isVR ? L"Skyrim VR" : (isSteam ? L"Skyrim Special Edition" : L"Skyrim Special Edition GOG");
        dir /= L"SKSE";
        return dir;
    }

    // spdlog's own file sink opens narrow (ANSI code page) paths, and path::string() throws for a Documents
    // path with characters outside that code page. This sink opens the wide path directly, so it never throws.
    class WideFileSink final : public spdlog::sinks::base_sink<std::mutex>
    {
    public:
        explicit WideFileSink(std::FILE* a_file) noexcept :
            file_(a_file)
        {}
        ~WideFileSink() override { std::fclose(file_); }

    protected:
        void sink_it_(const spdlog::details::log_msg& a_msg) override
        {
            spdlog::memory_buf_t formatted;
            formatter_->format(a_msg, formatted);
            std::fwrite(formatted.data(), 1, formatted.size(), file_);
        }
        void flush_() override { std::fflush(file_); }

    private:
        std::FILE* file_;
    };

    // Writes one line to our log file without spdlog, for failures found before it is safe to use.
    void WriteEarlyLogLine(const std::string& a_line)
    {
        auto path = ResolveLogDir();
        if (path.empty()) {
            return;
        }
        std::error_code ec;
        std::filesystem::create_directories(path, ec);
        path /= std::string(SKSE::PluginDeclaration::GetSingleton()->GetName()) + ".log";
        if (std::FILE* file = ::_wfsopen(path.c_str(), L"wb", _SH_DENYNO)) {
            std::fputs(a_line.c_str(), file);
            std::fputs("\r\n", file);
            std::fclose(file);
        }
    }

    // Our toolchain constructs std::mutex with a constexpr constructor, which crashes in _Mtx_lock on
    // a Visual C++ runtime older than 14.40. Everything we link is built that way, including the code
    // SKSE::Init and spdlog run, so this has to be checked before either: refuse to load, cleanly.
    bool VisualCppRuntimeTooOld(std::string& a_found)
    {
        const HMODULE module = ::GetModuleHandleW(L"msvcp140.dll");
        wchar_t path[MAX_PATH]{};
        if (!module || !::GetModuleFileNameW(module, path, MAX_PATH)) {
            return false;
        }
        DWORD handle = 0;
        const DWORD size = ::GetFileVersionInfoSizeW(path, &handle);
        if (!size) {
            return false;
        }
        std::vector<char> data(size);
        VS_FIXEDFILEINFO* info = nullptr;
        UINT infoSize = 0;
        if (!::GetFileVersionInfoW(path, 0, size, data.data()) ||
            !::VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &infoSize) || !info) {
            return false;
        }
        const auto major = HIWORD(info->dwFileVersionMS);
        const auto minor = LOWORD(info->dwFileVersionMS);
        a_found = std::to_string(major) + "." + std::to_string(minor);
        return major < 14 || (major == 14 && minor < 40);
    }

    // SKSE::Init ends the game with a fatal message box when this file is missing. Every feature here
    // is optional, so a missing requirement disables the plugin instead.
    std::filesystem::path AddressLibraryPath()
    {
        const auto version = REL::Module::get().version().string();
        std::wstring name = (REL::Module::IsAE() && !REL::Module::IsVR()) ? L"versionlib-" : L"version-";
        name.append(version.begin(), version.end());
        name += REL::Module::IsVR() ? L".csv" : L".bin";
        return std::filesystem::path(L"Data") / L"SKSE" / L"Plugins" / name;
    }

    // Logging is diagnostics only: if the folder or file is unavailable, keep running with a logger that drops
    // messages instead of terminating the game.
    void InitializeLog() noexcept
    {
        try {
            std::shared_ptr<spdlog::sinks::sink> sink;
            if (auto path = ResolveLogDir(); !path.empty()) {
                std::error_code ec;
                std::filesystem::create_directories(path, ec);
                path /= std::string(SKSE::PluginDeclaration::GetSingleton()->GetName()) + ".log";
                if (std::FILE* file = ::_wfsopen(path.c_str(), L"wb", _SH_DENYNO)) {
                    sink = std::make_shared<WideFileSink>(file);
                }
            }

            auto log = sink ? std::make_shared<spdlog::logger>("global log", std::move(sink)) :
                              std::make_shared<spdlog::logger>("global log");
            log->set_level(spdlog::level::info);
            log->flush_on(spdlog::level::info);

            spdlog::set_default_logger(std::move(log));
            spdlog::set_pattern("[%T.%e] [%=5t] [%L] %v");
        } catch (...) {
            // Out of memory this early: continue without a file log.
        }
    }

    // Process working set in MB, stamped on the per-load log lines so a preload system's
    // memory cost is visible next to its time cost (0 on failure).
    std::uint64_t WorkingSetMB()
    {
        PROCESS_MEMORY_COUNTERS pmc{};
        if (!::GetProcessMemoryInfo(::GetCurrentProcess(), &pmc, sizeof(pmc))) {
            return 0;
        }
        return static_cast<std::uint64_t>(pmc.WorkingSetSize / (1024 * 1024));
    }

    // Black-screen-to-playable measurement: times the tail the CLOSE timer misses (loading-menu CLOSE -> movement controls restored), in all modes, by polling ControlMap on the game thread.
    std::atomic<bool> s_awaitVisible{ false };
    std::atomic<int>  s_visibleLoad{ 0 };
    std::chrono::steady_clock::time_point s_hideTime{};  // written + read on the game thread only
    double s_lastScreenSecs = 0.0;  // OPEN->CLOSE of the load being tailed; game thread only
    std::atomic<bool> s_visiblePollRun{ false };
    std::atomic<bool> s_visibleTaskQueued{ false };
    // Steady-clock ms when the current poll task was queued; lets the poller expire a task the game thread never ran.
    std::atomic<std::int64_t> s_visibleTaskQueuedMs{ 0 };
    std::mutex s_visibleWakeMutex;
    std::condition_variable s_visibleWake;

    void BeginVisibleMeasure(int a_loadNum)
    {
        s_hideTime = std::chrono::steady_clock::now();
        s_visibleLoad.store(a_loadNum, std::memory_order_relaxed);
        {
            std::lock_guard lock(s_visibleWakeMutex);
            s_awaitVisible.store(true, std::memory_order_relaxed);
        }
        s_visibleWake.notify_one();
    }

    void VisiblePollerThread()
    {
        using namespace std::chrono_literals;
        std::unique_lock wakeLock(s_visibleWakeMutex);
        while (s_visiblePollRun.load(std::memory_order_relaxed)) {
            // Sleep without periodic wakeups between loads; BeginVisibleMeasure
            // wakes us exactly when a close-to-playable measurement begins.
            s_visibleWake.wait(wakeLock, [] {
                return !s_visiblePollRun.load(std::memory_order_relaxed) ||
                       s_awaitVisible.load(std::memory_order_relaxed);
            });
            wakeLock.unlock();
            while (s_visiblePollRun.load(std::memory_order_relaxed) &&
                   s_awaitVisible.load(std::memory_order_relaxed)) {
                // Expire a queued task the game thread never ran: one dropped task would
                // otherwise wedge the flag and silently kill every later measurement.
                const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                if (s_visibleTaskQueued.load(std::memory_order_relaxed) &&
                    nowMs - s_visibleTaskQueuedMs.load(std::memory_order_relaxed) > 5000) {
                    s_visibleTaskQueued.store(false, std::memory_order_relaxed);
                }
                if (!s_visibleTaskQueued.exchange(true, std::memory_order_relaxed)) {
                    s_visibleTaskQueuedMs.store(nowMs, std::memory_order_relaxed);
                    if (auto* task = SKSE::GetTaskInterface()) {
                        task->AddTask([]() {
                            s_visibleTaskQueued.store(false, std::memory_order_relaxed);
                            if (!s_awaitVisible.load(std::memory_order_relaxed)) {
                                return;
                            }
                            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                                std::chrono::steady_clock::now() - s_hideTime)
                                                .count();
                            auto* cm = RE::ControlMap::GetSingleton();
                            if (cm && cm->IsMovementControlsEnabled()) {
                                s_awaitVisible.store(false, std::memory_order_relaxed);
                                const double tail = ms / 1000.0;
                                const auto loadNum = s_visibleLoad.load(std::memory_order_relaxed);
                                logger::info("Playable: {:.2f}s after load #{} closed (CLOSE -> controls restored)",
                                    tail, loadNum);
                                // The benchmark headline: save/door activated -> player can move again.
                                logger::info("Load #{} TOTAL: {:.2f}s screen + {:.2f}s tail = {:.2f}s (activated -> can move)",
                                    loadNum, s_lastScreenSecs, tail, s_lastScreenSecs + tail);
                            } else if (ms > 30000) {
                                s_awaitVisible.store(false, std::memory_order_relaxed);  // abandon (menu/idle) — no garbage log
                            }
                        });
                    } else {
                        s_visibleTaskQueued.store(false, std::memory_order_relaxed);
                    }
                }
                std::this_thread::sleep_for(33ms);  // ~30 Hz only while measuring
            }
            wakeLock.lock();
        }
    }

    // Post-load frametime sampler. A detached thread dispatches one tiny stamp-task per poll
    // onto the game thread for fpsMeasureWindowMs after each load close; the wall-clock gap
    // between consecutive task RUNS is the main-loop frame time, so a multi-hundred-ms
    // main-thread stall shows up as one big sample. Deliberately NOT a self-requeuing task:
    // the SKSE queue can drain a requeued task within the same update, which turned the old
    // chain into a ~10 s main-thread spin (the 77M-frame log artifact). Runs in all modes
    // for a clean A/B.
    std::int64_t FpsNowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    std::atomic<bool> s_fpsPollRun{ false };
    std::atomic<bool> s_fpsMeasuring{ false };
    std::atomic<std::int64_t> s_fpsEndMs{ 0 };      // window end (steady ms)
    std::atomic<std::int64_t> s_fpsStampMs{ 0 };    // last stamp-task run time; game thread writes
    std::atomic<std::uint32_t> s_fpsGeneration{ 0 };  // bumped per window; sampler serves the latest
    std::atomic<int> s_fpsLoadNum{ 0 };
    std::atomic<bool> s_fpsTaskQueued{ false };
    std::atomic<std::int64_t> s_fpsTaskQueuedMs{ 0 };
    std::mutex s_fpsWakeMutex;
    std::condition_variable s_fpsWake;

    void BeginFpsMeasure(int a_loadNum)
    {
        const auto windowMs = Config::Get().fpsMeasureWindowMs;
        if (windowMs <= 0) {
            return;  // disabled
        }
        s_fpsLoadNum.store(a_loadNum, std::memory_order_relaxed);
        s_fpsStampMs.store(0, std::memory_order_relaxed);
        s_fpsEndMs.store(FpsNowMs() + windowMs, std::memory_order_relaxed);
        s_fpsGeneration.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard lock(s_fpsWakeMutex);
            s_fpsMeasuring.store(true, std::memory_order_relaxed);
        }
        s_fpsWake.notify_one();
    }

    void FpsSamplerThread()
    {
        using namespace std::chrono_literals;
        std::unique_lock wakeLock(s_fpsWakeMutex);
        auto servedGeneration = s_fpsGeneration.load(std::memory_order_relaxed);
        while (s_fpsPollRun.load(std::memory_order_relaxed)) {
            // Sleep without wakeups between loads; BeginFpsMeasure wakes us per window.
            s_fpsWake.wait(wakeLock, [&] {
                return !s_fpsPollRun.load(std::memory_order_relaxed) ||
                       s_fpsMeasuring.load(std::memory_order_relaxed);
            });
            wakeLock.unlock();

            // Accumulators are thread-local; a generation bump mid-window (two loads closing
            // within fpsMeasureWindowMs) resets them instead of mixing two windows.
            std::uint32_t frames = 0, hitch50 = 0, hitch100 = 0;
            double worstMs = 0.0, sumMs = 0.0;
            std::int64_t lastStamp = 0;

            while (s_fpsPollRun.load(std::memory_order_relaxed) &&
                   s_fpsMeasuring.load(std::memory_order_relaxed)) {
                const auto gen = s_fpsGeneration.load(std::memory_order_relaxed);
                if (gen != servedGeneration) {
                    servedGeneration = gen;
                    frames = hitch50 = hitch100 = 0;
                    worstMs = sumMs = 0.0;
                    lastStamp = 0;
                }
                // One stamp-task outstanding at a time (with the same dropped-task expiry as the other pollers).
                const auto nowMs = FpsNowMs();
                if (s_fpsTaskQueued.load(std::memory_order_relaxed) &&
                    nowMs - s_fpsTaskQueuedMs.load(std::memory_order_relaxed) > 5000) {
                    s_fpsTaskQueued.store(false, std::memory_order_relaxed);
                }
                if (!s_fpsTaskQueued.exchange(true, std::memory_order_relaxed)) {
                    s_fpsTaskQueuedMs.store(nowMs, std::memory_order_relaxed);
                    if (auto* task = SKSE::GetTaskInterface()) {
                        task->AddTask([]() {
                            s_fpsStampMs.store(FpsNowMs(), std::memory_order_relaxed);
                            s_fpsTaskQueued.store(false, std::memory_order_relaxed);
                        });
                    } else {
                        s_fpsTaskQueued.store(false, std::memory_order_relaxed);
                    }
                }
                // A fresh stamp = one main-loop tick completed; the gap since the previous run is the frame time.
                const auto stamp = s_fpsStampMs.load(std::memory_order_relaxed);
                if (stamp != 0 && stamp != lastStamp) {
                    if (lastStamp != 0) {
                        const double frameMs = static_cast<double>(stamp - lastStamp);
                        if (frameMs <= 30000.0) {  // beyond this the game was paused/in a menu — not a frame
                            ++frames;
                            sumMs += frameMs;
                            if (frameMs > worstMs) worstMs = frameMs;
                            if (frameMs > 50.0) ++hitch50;
                            if (frameMs > 100.0) ++hitch100;
                        }
                    }
                    lastStamp = stamp;
                }
                if (nowMs >= s_fpsEndMs.load(std::memory_order_relaxed)) {
                    if (frames > 0) {
                        const double avgMs = sumMs / frames;
                        const double avgFps = avgMs > 0.0 ? 1000.0 / avgMs : 0.0;
                        logger::info("Post-load frametime (load #{}, {} frames): avg {:.0f} fps ({:.1f}ms), "
                                     "worst frame {:.0f}ms, hitches >50ms: {}, >100ms: {}",
                            s_fpsLoadNum.load(std::memory_order_relaxed), frames, avgFps, avgMs,
                            worstMs, hitch50, hitch100);
                    }
                    s_fpsMeasuring.store(false, std::memory_order_relaxed);
                }
                std::this_thread::sleep_for(8ms);  // ~per-frame at 60 fps; stamps still catch full hitches
            }
            wakeLock.lock();
        }
    }

    // Loading Menu watcher: per-load timing + process priority boost. The menu-close event is the
    // authoritative end-of-load signal across every supported loop mode.
    class MenuWatcher : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
    {
    public:
        static MenuWatcher* GetSingleton()
        {
            static MenuWatcher instance;
            return &instance;
        }

        RE::BSEventNotifyControl ProcessEvent(
            const RE::MenuOpenCloseEvent* a_event,
            RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
        {
            if (!a_event) {
                return RE::BSEventNotifyControl::kContinue;
            }

            // The MCM lives in the Journal menu, so re-read config on its close to apply changes live without a save-reload or restart.
            if (a_event->menuName == RE::JournalMenu::MENU_NAME && !a_event->opening) {
                Config::Get().Load();
                DoorPrefetchHook::NotifyConfigChanged();
                GameSettingTweaks::Apply();
                logger::info("Config reloaded (MCM / Journal menu closed)");
                return RE::BSEventNotifyControl::kContinue;
            }

            if (a_event->menuName != RE::LoadingMenu::MENU_NAME) {
                return RE::BSEventNotifyControl::kContinue;
            }

            if (a_event->opening) {
                m_loadStart = std::chrono::steady_clock::now();
                m_haveOpen = true;
                ++m_loadCount;

                if (Config::Get().benchmarkMode != 0 && Config::Get().boostPriority && !m_boosted) {
                    m_savedPriority = ::GetPriorityClass(::GetCurrentProcess());
                    if (!m_savedPriority) {
                        m_savedPriority = NORMAL_PRIORITY_CLASS;
                    }
                    ::SetPriorityClass(::GetCurrentProcess(), HIGH_PRIORITY_CLASS);
                    m_boosted = true;
                }
                // Pause door prefetch so it doesn't pile cell-load work onto the load and the
                // stutter-prone first seconds afterward.
                DoorPrefetchHook::NotifyLoadStart();  // also stops this plugin's own queued exterior work
                logger::info("Loading Menu OPEN (load #{}) — mem {}MB", m_loadCount, WorkingSetMB());
            } else {
                if (m_boosted) {
                    ::SetPriorityClass(::GetCurrentProcess(), m_savedPriority);
                    m_boosted = false;
                }
                // The startup loading screen opens before this sink registers, so don't print a bogus duration for its untracked open.
                if (m_haveOpen) {
                    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - m_loadStart).count();
                    logger::info("Loading Menu CLOSE (load #{}) — {:.2f}s — mem {}MB", m_loadCount, ms / 1000.0, WorkingSetMB());
                    s_lastScreenSecs = ms / 1000.0;  // for the activated->can-move TOTAL line
                    m_haveOpen = false;
                    BeginVisibleMeasure(m_loadCount);  // time the post-close black/fade until controls return
                    BeginFpsMeasure(m_loadCount);      // sample frametime through the post-load window
                } else {
                    logger::info("Loading Menu CLOSE (startup — open not tracked)");
                    LoadingLoopHook::NotifyStartupComplete();
                }

                // Re-assert fades (other mods/the engine may have rewritten them during the load),
                // then open the post-load door-prefetch quiet window.
                GameSettingTweaks::Apply();
                DoorPrefetchHook::NotifyLoadComplete();
            }
            return RE::BSEventNotifyControl::kContinue;
        }

    private:
        std::chrono::steady_clock::time_point m_loadStart{};
        int m_loadCount = 0;
        DWORD m_savedPriority = NORMAL_PRIORITY_CLASS;
        bool m_boosted = false;
        bool m_haveOpen = false;
    };

    void MessageHandler(SKSE::MessagingInterface::Message* a_message)
    {
        switch (a_message->type) {
        case SKSE::MessagingInterface::kDataLoaded:
            GameSettingTweaks::Apply();
            if (auto* ui = RE::UI::GetSingleton()) {
                ui->AddEventSink(MenuWatcher::GetSingleton());
                logger::info("MenuWatcher registered");
            } else {
                logger::warn("RE::UI unavailable — per-load timing/boost disabled");
            }
            DoorPrefetchHook::Install();
            if (!s_visiblePollRun.exchange(true)) {
                std::thread(VisiblePollerThread).detach();
                logger::info("Black-screen-to-playable measure: poller started");
            }
            if (!s_fpsPollRun.exchange(true)) {
                std::thread(FpsSamplerThread).detach();
            }
            break;
        case SKSE::MessagingInterface::kPreLoadGame:
            DoorPrefetchHook::NotifyPreLoadGame();
            break;
        case SKSE::MessagingInterface::kNewGame:
            LoadingLoopHook::NotifyStartupComplete();
            Config::Get().Load();  // pick up MCM / INI edits made since last load
            DoorPrefetchHook::NotifyWorldEntered();
            GameSettingTweaks::Apply();
            break;
        case SKSE::MessagingInterface::kPostLoadGame:
            LoadingLoopHook::NotifyStartupComplete();
            // Re-read config so MCM (or manual INI) changes apply on the next load,
            // and re-assert game settings, which the engine can reset around a save load.
            Config::Get().Load();
            DoorPrefetchHook::NotifyWorldEntered();
            GameSettingTweaks::Apply();
            break;
        default:
            break;
        }
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
    // Before anything that locks a mutex, spdlog included.
    if (std::string found; VisualCppRuntimeTooOld(found)) {
        WriteEarlyLogLine("Faster Loadscreens disabled: Visual C++ runtime " + found +
                          " is too old, 14.40 or newer is required. Install the latest Microsoft Visual C++ Redistributable.");
        return false;
    }

    InitializeLog();
    DoorPrefetchHook::SetMainThread();

    const auto plugin = SKSE::PluginDeclaration::GetSingleton();
    logger::info("{} v{} loading", plugin->GetName(), plugin->GetVersion());

    if (std::error_code ec; !std::filesystem::exists(AddressLibraryPath(), ec)) {
        logger::error("Address Library for this game version is not installed ({}); Faster Loadscreens disabled",
            SKSE::stl::utf16_to_utf8(AddressLibraryPath().wstring()).value_or("path unavailable"));
        return false;
    }

    // a_log=false: CommonLib's default logger would replace ours, truncate the same file again and narrow-convert
    // the path inside the noexcept Init.
    SKSE::Init(a_skse, false);

    const auto ver = REL::Module::get().version();
    logger::info("Runtime: Skyrim{} v{}", REL::Module::IsVR() ? " VR" : "", ver.string());

    Config::Get().Load();

    // A crash guard, not a tweak: independent of every feature and of baseline mode.
    CellWorldspaceGuard::Install();

    // Install the loading-loop hooks immediately (pure code hooks, no game-state dependency) so they also catch the startup loading screen.
    LoadingLoopHook::Install();

    const auto messaging = SKSE::GetMessagingInterface();
    if (!messaging || !messaging->RegisterListener(MessageHandler)) {
        logger::critical("Failed to register message listener");
        return false;
    }

    logger::info("{} loaded", plugin->GetName());
    return true;
}
