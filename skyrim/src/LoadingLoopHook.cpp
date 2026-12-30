#include "PCH.h"
#include "LoadingLoopHook.h"
#include "Config.h"
#include "RuntimeTargets.h"
#include "TargetValidation.h"

#include <Windows.h>

#include <filesystem>

namespace FasterLoadscreens
{
    namespace
    {
        // Hook targets come from a per-runtime RVA table and are byte-checked before anything is
        // written: an unknown build or unexpected code leaves the hooks off (fail-safe, no scan).
        // version() can't tell Steam from GOG for a shared build number, so only add such entries
        // behind an explicit storefront check.
        //
        // Flat DisplayLoadingScreen prologue, byte-identical on 1.5.97, 1.6.1170, 1.6.1179 and
        // 1.7.104. 1.7.99 has no image to read, so its match is checked at runtime rather than known.
        constexpr std::int16_t kDisplayLoadingScreenFlat[] = {
            0x40, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x48, 0xC7, 0x44, 0x24, 0x30, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
            0x89, 0x5C, 0x24, 0x68, 0x0F, 0x29, 0x74, 0x24, 0x40
        };
        constexpr std::int16_t kDisplayLoadingScreenVR[] = {
            0x4C, 0x8B, 0xDC, 0x57, 0x48, 0x81, 0xEC, 0xC0, 0x00, 0x00, 0x00, 0x48, 0xC7, 0x44, 0x24, 0x30,
            0xFE, 0xFF, 0xFF, 0xFF, 0x49, 0x89, 0x5B, 0x10, 0x49
        };
        // The state check. Its RIP displacement differs per build; the state field is +0x68 on flat and +0x70 on VR.
        constexpr std::int16_t kStateCheckFlat[] = {
            0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48, 0x85, 0xC0, 0x74, 0x12, 0x85, 0xC9, 0x75, 0x07,
            0x39, 0x48, 0x68, 0x0F, 0x95, 0xC0, 0xC3, 0x39, 0x48, 0x68, 0x0F, 0x94, 0xC0, 0xC3, 0xC3
        };
        constexpr std::int16_t kStateCheckVR[] = {
            0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48, 0x85, 0xC0, 0x74, 0x12, 0x85, 0xC9, 0x75, 0x07,
            0x39, 0x48, 0x70, 0x0F, 0x95, 0xC0, 0xC3, 0x39, 0x48, 0x70, 0x0F, 0x94, 0xC0, 0xC3, 0xC3
        };

        // Hook state.
        using DisplayLoadingScreenFn = void (*)();
        using StateCheckFn = bool (*)(std::int32_t);

        DisplayLoadingScreenFn s_origDLS = nullptr;
        StateCheckFn s_origStateCheck = nullptr;

        thread_local bool tls_inLoadingLoop = false;
        thread_local bool tls_frozen = false;
        // One immutable config view for the whole serving-thread invocation. This
        // keeps the state-check hook lock-free while MCM reloads remain race-free.
        thread_local Config tls_configSnapshot{};

        // Loop statistics for the current loading screen (serving thread only).
        thread_local std::uint32_t tls_iterations = 0;
        bool s_isVR = false;

        // SSE Display Tweaks coexistence: its loading-screen FPS limiter can re-occupy the CPU core
        // our throttle frees. Mode 1 freezes the cosmetic loop; mode 2 instead lowers this serving
        // thread's priority so the screen stays animated.
        std::atomic<bool> s_dtPresent{ false };
        std::atomic<bool> s_dtChecked{ false };

        // PureDark's Skyrim Upscaler proxies the DXGI swapchain and needs an uninterrupted present stream, so when detected the loop is forced OFF to avoid black-screening or deadlocking it.
        std::atomic<bool> s_upscalerPresent{ false };

        // True once the initial startup loading screen has closed (and the main menu is up).
        // Keeping loop intervention off during startup avoids racing D3D/Upscaler/MainMenu init.
        std::atomic<bool> s_startupComplete{ false };

        const char* DetectUpscalerModule() noexcept
        {
            static constexpr const char* kUpscalerModules[] = {
                "SkyrimUpscaler.dll",
                "SkyrimUpscalerAIO.dll",
                "SkyrimUpscalerFG.dll",
                "UpscalerBasePlugin.dll",
                "PDPerfPlugin.dll"
            };
            for (const char* name : kUpscalerModules) {
                if (::GetModuleHandleA(name) != nullptr) {
                    return name;
                }
            }
            return nullptr;
        }

        void CheckUpscaler(const Config& a_cfg)
        {
            if (s_upscalerPresent.load(std::memory_order_relaxed)) {
                return;
            }
            const char* found = DetectUpscalerModule();
            if (!found) {
                return;
            }
            if (!s_upscalerPresent.exchange(true, std::memory_order_relaxed)) {
                if (a_cfg.upscalerAutoDisable) {
                    logger::warn("Skyrim Upscaler detected ({}) — loading-loop intervention DISABLED. It proxies the "
                                 "DXGI swapchain and needs an uninterrupted present stream; our loop "
                                 "manipulation would black-screen or deadlock it. Fade overrides remain as configured.",
                        found);
                } else {
                    logger::warn("Skyrim Upscaler detected ({}), bUpscalerAutoDisable=0 — loop left as configured; "
                                 "this can black-screen or deadlock it.",
                        found);
                }
            }
        }

        // Input Manager crashes on a null pointer in its present hook when the loop is throttled
        // (two players' crash logs and reports, both fixed by iLoopMode=0), so the loop stays out of its way.
        std::atomic<bool> s_inputManagerPresent{ false };

        // Community Shaders builds its shader cache on first run (and after a CS update that invalidates it), driven through the loading-render loop, so our loop throttling can disrupt it. If it is about to compile, we force the loop OFF for the startup screen and the first load, and no longer: with CS's disk cache disabled the cache never appears, so the guard must not wait for it, and its first file appears long before compilation ends.
        std::atomic<bool> s_csChecked{ false };
        std::atomic<bool> s_csPresent{ false };
        std::atomic<bool> s_csColdCache{ false };
        std::atomic<int> s_csGuardedScreens{ 0 };
        constexpr int kCsGuardMaxScreens = 2;

        // CS deletes a stale cache at kPostPostLoad, so this cannot be decided at plugin load, and it writes
        // Info.ini only at kDataLoaded, so at the first loading screen a missing Info.ini means a compile.
        bool ShaderCacheIsWarm()
        {
            // Relative to the game root, so game folders outside the ANSI code page resolve correctly.
            std::error_code ec;
            return std::filesystem::exists(std::filesystem::path(L"Data") / L"ShaderCache" / L"Info.ini", ec) && !ec;
        }

        void UpdateCompileGuard(const Config& a_cfg)
        {
            if (a_cfg.communityShadersCompileGuard && !s_csChecked.exchange(true, std::memory_order_relaxed)) {
                if (s_csPresent.load(std::memory_order_relaxed) ||
                    ::GetModuleHandleA("CommunityShaders.dll") != nullptr) {
                    s_csPresent.store(true, std::memory_order_relaxed);
                }
            }
            if (s_csPresent.exchange(false, std::memory_order_relaxed)) {
                if (ShaderCacheIsWarm()) {
                    logger::info("Community Shaders detected with a valid shader cache; loop mode unchanged.");
                } else {
                    s_csColdCache.store(true, std::memory_order_relaxed);
                    logger::info("Community Shaders is compiling its shader cache; loading loop forced OFF for the "
                                 "startup screen and first load (bCommunityShadersCompileGuard).");
                }
            }
            if (!s_csColdCache.load(std::memory_order_relaxed)) {
                return;
            }
            if (s_csGuardedScreens.fetch_add(1, std::memory_order_relaxed) + 1 > kCsGuardMaxScreens) {
                s_csColdCache.store(false, std::memory_order_relaxed);
                logger::info("Community Shaders compile guard released after the startup screens; loop mode restored. "
                             "bCommunityShadersCompileGuard=0 skips the guard entirely.");
            }
        }

        // True when something present in this session requires the loop to be left alone.
        bool LoopForcedOff(const Config& a_cfg)
        {
            return (a_cfg.skipStartupScreen && !s_startupComplete.load(std::memory_order_acquire)) ||
                   (s_upscalerPresent.load(std::memory_order_relaxed) && a_cfg.upscalerAutoDisable) ||
                   (s_inputManagerPresent.load(std::memory_order_relaxed) && a_cfg.inputManagerAutoDisable) ||
                   (s_csColdCache.load(std::memory_order_relaxed) && a_cfg.communityShadersCompileGuard);
        }

        void HookedDisplayLoadingScreen()
        {
            tls_configSnapshot = Config::Get().Snapshot();
            const auto& cfg = tls_configSnapshot;
            if (!s_dtChecked.exchange(true, std::memory_order_relaxed)) {
                const bool dt = ::GetModuleHandleA("SSEDisplayTweaks.dll") != nullptr;
                s_dtPresent.store(dt, std::memory_order_relaxed);
                if (dt) {
                    const char* how =
                        cfg.benchmarkMode == 0     ? "BASELINE — detection only; timing wrapper will not change thread priority" :
                        s_isVR                     ? "VR — leaving loop mode as configured" :
                        cfg.loopMode != 1          ? "loop mode is not Throttle — no Display Tweaks adjustment applies" :
                        cfg.displayTweaksMode == 1 ? "mode 1 FREEZE — loading-screen animation stops after "
                                                     "the configured warm-up frames" :
                        cfg.displayTweaksMode == 2 ? "mode 2 NEUTRALIZE — screen stays animated; loading serving "
                                                     "thread dropped to LOWEST priority so DT's busy-wait yields "
                                                     "to the loader (DT's in-game FPS untouched)" :
                                                     "mode 0 OFF — leaving loop mode as configured (DT may negate the throttle)";
                    logger::info("SSE Display Tweaks detected — {}", how);
                }
            }

            // Re-check every loading screen until found: the Upscaler's PDPerfPlugin loads during D3D init, possibly after our first loading screen, so a one-shot check could miss it.
            CheckUpscaler(cfg);
            if (!s_inputManagerPresent.load(std::memory_order_relaxed) && ::GetModuleHandleA("InputManager.dll") != nullptr) {
                s_inputManagerPresent.store(true, std::memory_order_relaxed);
                if (cfg.inputManagerAutoDisable) {
                    logger::warn("Input Manager detected — loading-loop intervention DISABLED, because the throttle "
                                 "triggers a crash in it. bInputManagerAutoDisable=0 keeps the throttle on.");
                } else {
                    logger::warn("Input Manager detected, bInputManagerAutoDisable=0 — loop left as configured; "
                                 "this combination has crashed on load.");
                }
            }
            UpdateCompileGuard(cfg);

            // Neutralize (mode 2): drop this serving thread to LOWEST priority so DT's busy-wait limiter yields to the loader while the screen stays animated.
            const bool neutralize = cfg.benchmarkMode != 0 && !s_isVR && cfg.loopMode == 1 &&
                cfg.displayTweaksMode == 2 && s_dtPresent.load(std::memory_order_relaxed) &&
                !LoopForcedOff(cfg);
            const int savedPriority = neutralize ? ::GetThreadPriority(::GetCurrentThread())
                                                 : THREAD_PRIORITY_NORMAL;
            bool priorityLowered = false;
            if (neutralize) {
                if (savedPriority == THREAD_PRIORITY_ERROR_RETURN) {
                    logger::warn("SSE Display Tweaks neutralize: GetThreadPriority failed ({})", ::GetLastError());
                } else if (::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_LOWEST)) {
                    priorityLowered = true;
                } else {
                    logger::warn("SSE Display Tweaks neutralize: could not lower serving-thread priority ({})", ::GetLastError());
                }
            }

            const auto start = std::chrono::steady_clock::now();
            tls_inLoadingLoop = true;
            tls_frozen = false;
            tls_iterations = 0;

            s_origDLS();

            tls_inLoadingLoop = false;
            if (priorityLowered && !::SetThreadPriority(::GetCurrentThread(), savedPriority)) {
                logger::warn("SSE Display Tweaks neutralize: could not restore serving-thread priority ({})", ::GetLastError());
            }

            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start).count();
            logger::info("Loading screen done: {:.2f}s, {} render iterations{}",
                ms / 1000.0, tls_iterations, tls_frozen ? " (frozen)" : "");
        }

        bool HookedStateCheck(std::int32_t a_state)
        {
            const bool result = s_origStateCheck(a_state);

            // Only intervene for the loading-screen loop condition on the serving thread inside DisplayLoadingScreen.
            if (!result || a_state != 2 || !tls_inLoadingLoop) {
                return result;
            }

            ++tls_iterations;
            const auto& cfg = tls_configSnapshot;
            if (cfg.benchmarkMode == 0) {
                return result;  // baseline: timing only, including after a live switch from the MCM or INI
            }
            // Catch a late-loading PDPerfPlugin.dll mid-screen (e.g. during D3D init).
            if (!s_upscalerPresent.load(std::memory_order_relaxed) && (tls_iterations & 0xFu) == 1u) {
                CheckUpscaler(cfg);
            }

            // Display Tweaks neutralize mode is handled by lowering this serving thread's priority
            // in HookedDisplayLoadingScreen. Its force-freeze mode promotes normal Throttle to Freeze.
            int mode = cfg.loopMode;
            if (LoopForcedOff(cfg)) {
                mode = 0;  // something present this session must keep its present cadence
            } else if (!s_isVR && mode == 1 && cfg.displayTweaksMode == 1 &&
                       s_dtPresent.load(std::memory_order_relaxed)) {
                mode = 2;
            }

            switch (mode) {
            case 1:  // throttle
                ::Sleep(static_cast<DWORD>(s_isVR ? cfg.throttleMsVR : cfg.throttleMs));
                break;
            case 2:  // freeze on flat; VR always keeps feeding its compositor
                if (s_isVR) {
                    ::Sleep(static_cast<DWORD>(cfg.throttleMsVR));
                } else if (tls_iterations > static_cast<std::uint32_t>(cfg.freezeAfterFrames)) {
                    tls_frozen = true;
                    return false;
                }
                break;
            default:
                break;
            }
            return result;
        }
    }

    bool LoadingLoopHook::Install()
    {
        const auto& cfg = Config::Get();
        s_isVR = REL::Module::IsVR();
        const auto ver = REL::Module::get().version();

        // Community Shaders builds its shader cache the first run (and after a CS update invalidates it),
        // compiled through the loading-render loop, so loop throttling can make that screen look stuck.
        // UpdateCompileGuard decides at the first loading screen, once CS has validated its cache.
        if (cfg.communityShadersCompileGuard && ::GetModuleHandleA("CommunityShaders.dll") != nullptr) {
            s_csPresent.store(true, std::memory_order_relaxed);
        }

        // On VR the loading-render loop feeds the SteamVR compositor each frame and is already frame-rate gated, so throttling it mostly causes judder for little gain (iLoopMode=0 advised).
        if (cfg.benchmarkMode != 0 && cfg.loopMode != 0 && s_isVR) {
            logger::warn("VR: loading-loop intervention enabled (iLoopMode={}) — Freeze falls back to "
                         "Throttle and may cause loading-screen judder because the VR loop feeds the "
                         "compositor each frame. iLoopMode=0 advised.",
                cfg.loopMode);
        }

        const auto* targets = RuntimeTargets::Find(RuntimeTargets::kLoopTargets, ver[0], ver[1], ver[2]);
        if (!targets) {
            logger::warn("LoadingLoopHook: unsupported runtime {}.{}.{} — not installing (fail-safe)",
                ver[0], ver[1], ver[2]);
            return false;
        }

        using Signature = TargetValidation::Signature;
        const auto base = reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr));
        const auto dlsAddr = base + targets->displayLoadingScreen;
        const auto checkAddr = base + targets->stateCheck;
        const Signature dlsSig = s_isVR ? Signature(kDisplayLoadingScreenVR) : Signature(kDisplayLoadingScreenFlat);
        const Signature checkSig = s_isVR ? Signature(kStateCheckVR) : Signature(kStateCheckFlat);
        const auto dlsResult = TargetValidation::Check(dlsAddr, dlsSig, "LoadingLoopHook DisplayLoadingScreen");
        const auto checkResult = TargetValidation::Check(checkAddr, checkSig, "LoadingLoopHook stateCheck");
        if (!TargetValidation::Usable(dlsResult) || !TargetValidation::Usable(checkResult)) {
            return false;
        }

        // Timing wrapper — always installed (both baseline and full).
        if (!TargetValidation::InstallHook(dlsAddr, reinterpret_cast<void*>(&HookedDisplayLoadingScreen),
                reinterpret_cast<void**>(&s_origDLS), "DisplayLoadingScreen")) {
            return false;
        }

        // Loop-mode hook — installed unconditionally. HookedStateCheck reads the mode from its per-screen
        // snapshot and cheaply no-ops in baseline or mode 0, so any MCM change (Off->Throttle, VR's default
        // auto=off -> on, or a live baseline switch) takes effect without a game restart.
        const bool stateCheckInstalled = TargetValidation::InstallHook(checkAddr, reinterpret_cast<void*>(&HookedStateCheck),
            reinterpret_cast<void**>(&s_origStateCheck), "ServingThread::stateCheck");

        const char* capability = stateCheckInstalled ? (cfg.benchmarkMode == 0 ? "BASELINE/timing-only until switched" : "full") :
                                                       "timing-only (state-check hook failed)";
        logger::info("LoadingLoopHook installed ({}, mode={}, VR={}, skipStartup={})",
            capability, cfg.loopMode, s_isVR, cfg.skipStartupScreen);
        return true;
    }

    void LoadingLoopHook::NotifyStartupComplete()
    {
        if (!s_startupComplete.exchange(true, std::memory_order_release)) {
            logger::info("LoadingLoopHook: startup complete — in-game loading-loop mode active");
        }
    }
}
