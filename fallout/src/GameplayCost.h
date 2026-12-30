// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

// Measurement builds only (CMake option FLS_MEASURE_GAMEPLAY_COST). Times the
// plugin's own work on the game and render threads and logs it in windows, so
// the per-frame cost outside loading screens can be read directly from the log.
// Release builds compile every macro below to nothing.

#ifdef FLS_MEASURE_GAMEPLAY_COST

#include <atomic>
#include <cstdint>

namespace GameplayCost
{
    enum Site : int
    {
        kPresentGameplay,   // our time inside the Present hook, compositor off
        kPresentLoading,    // our time inside the Present hook, compositor on
        kPresentOriginal,   // time spent in the chained original Present
        kDoorTask,          // door poller game-thread task, whole body
        kGateRescan,        // loaded-reference gate enumeration inside it
        kSiteCount
    };

    struct Counter
    {
        std::atomic<std::uint64_t> calls{ 0 };
        std::atomic<std::uint64_t> ticks{ 0 };
        std::atomic<std::uint64_t> maxTicks{ 0 };
    };

    inline Counter g_counters[kSiteCount];
    inline thread_local std::int64_t tl_originalTicks = 0;

    inline std::int64_t Now() noexcept
    {
        LARGE_INTEGER value{};
        QueryPerformanceCounter(&value);
        return value.QuadPart;
    }

    inline void Record(Site a_site, std::int64_t a_ticks) noexcept
    {
        if (a_ticks < 0) a_ticks = 0;
        auto& counter = g_counters[a_site];
        counter.calls.fetch_add(1, std::memory_order_relaxed);
        counter.ticks.fetch_add(static_cast<std::uint64_t>(a_ticks), std::memory_order_relaxed);
        auto seen = counter.maxTicks.load(std::memory_order_relaxed);
        while (static_cast<std::uint64_t>(a_ticks) > seen &&
               !counter.maxTicks.compare_exchange_weak(
                   seen, static_cast<std::uint64_t>(a_ticks), std::memory_order_relaxed)) {
        }
    }

    struct Scope
    {
        Site site;
        std::int64_t start;
        explicit Scope(Site a_site) noexcept : site(a_site), start(Now()) {}
        ~Scope() { Record(site, Now() - start); }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
    };

    // Present: total hook time minus the chained original, split by whether
    // the compositor was on when the hook returned.
    template <class IsLoading>
    struct PresentScope
    {
        std::int64_t start;
        std::int64_t originalBefore;
        IsLoading isLoading;
        explicit PresentScope(IsLoading a_isLoading) noexcept :
            start(Now()), originalBefore(tl_originalTicks), isLoading(a_isLoading) {}
        ~PresentScope()
        {
            const auto original = tl_originalTicks - originalBefore;
            Record(kPresentOriginal, original);
            Record(isLoading() ? kPresentLoading : kPresentGameplay, Now() - start - original);
        }
        PresentScope(const PresentScope&) = delete;
        PresentScope& operator=(const PresentScope&) = delete;
    };

    template <class Call>
    auto TimedOriginal(Call&& a_call)
    {
        const auto start = Now();
        auto result = a_call();
        tl_originalTicks += Now() - start;
        return result;
    }

    // One log line per window: calls, total and per-call cost for each site,
    // plus our Present-hook cost per gameplay frame.
    inline void LogAndReset(double a_windowSeconds)
    {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        const double usPerTick = 1'000'000.0 / static_cast<double>(frequency.QuadPart);
        struct Snapshot { std::uint64_t calls, ticks, maxTicks; };
        Snapshot s[kSiteCount]{};
        for (int i = 0; i < kSiteCount; ++i) {
            s[i] = { g_counters[i].calls.exchange(0, std::memory_order_relaxed),
                g_counters[i].ticks.exchange(0, std::memory_order_relaxed),
                g_counters[i].maxTicks.exchange(0, std::memory_order_relaxed) };
        }
        const auto totalUs = [&](int i) { return static_cast<double>(s[i].ticks) * usPerTick; };
        const auto meanUs = [&](int i) { return s[i].calls ? totalUs(i) / static_cast<double>(s[i].calls) : 0.0; };
        const auto maxUs = [&](int i) { return static_cast<double>(s[i].maxTicks) * usPerTick; };
        const auto gameplayFrames = s[kPresentGameplay].calls;
        const double gameThreadUs = totalUs(kDoorTask);
        logger::info(
            "COST window={:.1f}s | presentGameplay frames={} ourUs/frame={:.2f} maxUs={:.1f} | "
            "presentLoading frames={} ourUs/frame={:.2f} maxUs={:.1f} | originalPresent meanUs={:.1f} | "
            "doorTask calls={} totalMs={:.3f} meanUs={:.1f} maxUs={:.1f} perGameplayFrameUs={:.2f} | "
            "gateRescan calls={} totalMs={:.3f} meanUs={:.1f} maxUs={:.1f}",
            a_windowSeconds,
            gameplayFrames, meanUs(kPresentGameplay), maxUs(kPresentGameplay),
            s[kPresentLoading].calls, meanUs(kPresentLoading), maxUs(kPresentLoading),
            meanUs(kPresentOriginal),
            s[kDoorTask].calls, gameThreadUs / 1000.0, meanUs(kDoorTask), maxUs(kDoorTask),
            gameplayFrames ? gameThreadUs / static_cast<double>(gameplayFrames) : 0.0,
            s[kGateRescan].calls, totalUs(kGateRescan) / 1000.0, meanUs(kGateRescan), maxUs(kGateRescan));
    }
}

#define FLS_COST_CONCAT_INNER(a, b) a##b
#define FLS_COST_CONCAT(a, b) FLS_COST_CONCAT_INNER(a, b)
#define FLS_COST_SCOPE(site) \
    ::GameplayCost::Scope FLS_COST_CONCAT(flsCostScope, __LINE__) { ::GameplayCost::site }

#else

#define FLS_COST_SCOPE(site) static_cast<void>(0)

#endif
