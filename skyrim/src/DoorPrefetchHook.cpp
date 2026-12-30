#include "PCH.h"
#include "DoorPrefetchHook.h"
#include "Config.h"
#include "RuntimeTargets.h"
#include "TargetValidation.h"

#include <Windows.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace FasterLoadscreens
{
    namespace
    {
        // Exterior gate preloading. Skyrim has no engine call for preloading another worldspace:
        // ExteriorCellLoader::QueueCellLoad is only ever called by the grid shift, and everything
        // around it assumes a task belongs to the current worldspace. Queueing the city behind a
        // gate breaks that assumption in six ways, and each step below closes one of them:
        //
        // 1. World setup. The loader thread reads the world's multibound maps before it creates
        //    them, then creates them and writes the new world's nodes into scene slots 8 and 9.
        //    PrepareWorldDetached runs that setup first, in frame work, and puts the live
        //    nodes back, so the loader thread finds it done and touches neither.
        // 2. Far cells. A world's cells only exist while loaded, and a loader task would create them on
        //    its worker while the queue loop reads the same map, with an empty cell for coordinates
        //    that have no record. MakeCellsKnown creates them first, through the engine's own call.
        //    It always runs after step 1: a far cell holding a placed projectile updates its 3D on the
        //    main thread as soon as it exists, and with no world setup that crashes on a null map.
        // 3. Shared table. The loader keys tasks by cell coordinates only, and city worldspaces
        //    share Tamriel's coordinates, so a foreign task would swallow the engine's own request
        //    for the same (x, y). TryCancel also has no owner filter. Our tasks therefore live in a
        //    private loader instance, one batch at a time.
        // 4. Merging. Workers hand finished tasks to the engine's completion pump, which calls
        //    FinishOnMainThread -> TES::AddCellToBuffer every frame, with no worldspace check.
        //    HookedAddCellToBuffer keeps cells we own out of the live buffer until their
        //    worldspace is the current one.
        // 5. Scripts. OnLoad and OnCellLoad reach Papyrus with no check on the cell or world, and scripts
        //    take them to mean the player is here: Bloated Man's Grotto forces its weather and sets the
        //    clock on OnLoad, and others set quest stages or move actors. HookedSendObjectLoaded and
        //    HookedSendCellLoaded keep those events back while a cell is held, deliver them when the
        //    player arrives, and drop the load and unload pair if the player walks away.
        // 6. Lifetime. A cell we hold is unloaded through the engine's own UnloadCell once the
        //    player leaves the gate or a transition does not need it, or handed to the engine's
        //    buffer if its worldspace has become current. Teleports and save loads run a barrier
        //    first, so no task of ours overlaps the engine's grid work.
        //
        // All of this runs as frame work: straight after the completion pump's call in the frame's
        // Job_IO step, where the engine itself merges and unloads cells, under its exclusive
        // world-update claim. That step runs on a job thread, and on no fixed one. SKSE's task queues
        // are no substitute: they run from other jobs, without the claim. Teleports and save loads
        // run their barrier on the main thread, where the engine flushes its own loader.
        using QueueCellLoadFn = void (*)(void*, RE::TESWorldSpace*, std::int32_t, std::int32_t, bool);
        // Returns how many tasks survived the pass, not how many were cancelled.
        using TryCancelFn = std::uint32_t (*)(void*);
        // Waits for running tasks, cancels every task, unloading any cell it had loaded, and empties the table.
        using FlushLoaderFn = void (*)(void*);
        using AddCellToBufferFn = void (*)(RE::TES*, RE::TESObjectCELL*);
        using UnloadCellFn = void (*)(RE::TESDataHandler*, RE::TESObjectCELL*);
        using CreatePortalGraphFn = void* (*)(RE::TESWorldSpace*);
        using ProcessCompletionsFn = std::uint64_t (*)(void*);
        using GetOrLoadCellFn = RE::TESObjectCELL* (*)(RE::TESWorldSpace*, std::int32_t, std::int32_t);
        using RequestModelFn = std::uint32_t (*)(const char*, void**, const RE::BSModelDB::DBTraits::ArgsType*, std::uint32_t);
        using FreeModelHandleFn = void (*)(void**);
        using FreeModelEntryFn = void (*)(void*, void*);
        using LoadCellRecordsFn = std::uint64_t (*)(RE::TESObjectCELL*);
        using SendObjectLoadedFn = void (*)(RE::BSTEventSource<RE::TESObjectLoadedEvent>*, const RE::TESObjectLoadedEvent*);
        using SendCellLoadedFn = void (*)(RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*, const RE::TESCellFullyLoadedEvent*);

        QueueCellLoadFn s_queueCellLoad = nullptr;
        TryCancelFn s_tryCancel = nullptr;
        FlushLoaderFn s_flushLoader = nullptr;
        AddCellToBufferFn s_origAddCellToBuffer = nullptr;
        UnloadCellFn s_unloadCell = nullptr;
        CreatePortalGraphFn s_createPortalGraph = nullptr;
        GetOrLoadCellFn s_getOrLoadCell = nullptr;
        RequestModelFn s_requestModel = nullptr;
        void* s_freeModel = nullptr;
        void** s_entryDbPtr = nullptr;  // set on SE and VR, whose release takes the cache and the entry
        LoadCellRecordsFn s_loadCellRecords = nullptr;
        bool s_interiorWarmAvailable = false;
        SendObjectLoadedFn s_origSendObjectLoaded = nullptr;
        SendCellLoadedFn s_origSendCellLoaded = nullptr;
        ProcessCompletionsFn s_origProcessCompletions = nullptr;
        std::uintptr_t s_frameCompletionsReturn = 0;  // return address of the Job_IO step's pump call
        void** s_engineLoaderPtr = nullptr;
        std::uint32_t s_taskStateOffset = 0x38;
        bool s_exteriorAvailable = false;
        bool s_displayTweaksPresent = false;

        // ExteriorCellLoader layout, identical on every runtime: a BSReadWriteLock followed by a
        // BSTHashMap<coords, CellLoaderTask*>. Only frame work and the barriers add or remove entries.
        struct LoaderEntry
        {
            std::uint32_t key;    // 00
            std::uint32_t pad04;  // 04
            void* task;           // 08
            LoaderEntry* next;    // 10 - null means the slot is free
        };
        static_assert(sizeof(LoaderEntry) == 0x18);

        struct PrivateLoader
        {
            std::uint64_t lock;      // 00 - BSReadWriteLock
            std::uint64_t pad08;     // 08
            std::uint32_t pad10;     // 10
            std::uint32_t capacity;  // 14
            std::uint32_t free;      // 18
            std::uint32_t good;      // 1C
            void* sentinel;          // 20 - engine-owned chain terminator
            std::uint64_t pad28;     // 28
            LoaderEntry* entries;    // 30
        };
        static_assert(sizeof(PrivateLoader) == 0x38);
        static_assert(offsetof(PrivateLoader, capacity) == 0x14 && offsetof(PrivateLoader, entries) == 0x30);

        // 25 cells at most per batch, so the 32-slot table the engine's constructor also uses never grows.
        constexpr std::uint32_t kLoaderCapacity = 32;
        PrivateLoader* s_privateLoader = nullptr;

        // Built on first use because the engine's loader only exists once TES does.
        PrivateLoader* GetPrivateLoader()
        {
            if (s_privateLoader) {
                return s_privateLoader;
            }
            const auto* engine = s_engineLoaderPtr ? static_cast<const PrivateLoader*>(*s_engineLoaderPtr) : nullptr;
            if (!engine || !engine->sentinel || !engine->entries || engine->capacity < kLoaderCapacity ||
                (engine->capacity & (engine->capacity - 1)) != 0 || engine->free > engine->capacity) {
                return nullptr;
            }
            auto* loader = RE::malloc<PrivateLoader>();
            auto* entries = static_cast<LoaderEntry*>(RE::malloc(kLoaderCapacity * sizeof(LoaderEntry)));
            if (!loader || !entries) {
                return nullptr;
            }
            std::memset(loader, 0, sizeof(PrivateLoader));
            std::memset(entries, 0, kLoaderCapacity * sizeof(LoaderEntry));
            loader->capacity = kLoaderCapacity;
            loader->free = kLoaderCapacity;
            loader->good = kLoaderCapacity;
            loader->sentinel = engine->sentinel;
            loader->entries = entries;
            s_privateLoader = loader;
            return s_privateLoader;
        }

        // Tasks in our table: queued, running, or finished but not yet through the completion pump.
        std::uint32_t LoaderTaskCount()
        {
            return s_privateLoader ? s_privateLoader->capacity - s_privateLoader->free : 0;
        }

        // CellLoaderTask states: 0 queued, 1 running, 2 Run finished, 3-5 finishing, 6 cancelled.
        bool AllTasksAtLeast(std::uint32_t a_state)
        {
            if (!s_privateLoader) {
                return true;
            }
            for (std::uint32_t i = 0; i < s_privateLoader->capacity; ++i) {
                const auto& entry = s_privateLoader->entries[i];
                if (!entry.next) {
                    continue;
                }
                const auto state = *reinterpret_cast<const volatile std::uint32_t*>(
                    static_cast<const std::byte*>(entry.task) + s_taskStateOffset);
                if (state < a_state) {
                    return false;
                }
            }
            return true;
        }

        std::atomic<bool> s_running{ false };
        // Set when a poll task is queued, cleared when it runs. SKSE never drops a queued task, so
        // one that has not run yet will run when the task pump resumes; queueing another would
        // only build a backlog that drains in a single frame.
        std::atomic<bool> s_pollQueued{ false };
        // The poller idles with a bounded 1 s wait while prefetch is disabled, bounded to cover the
        // lock-free notify race. Config reloads bump this generation and wake it, preserving live
        // MCM toggles without a 10 Hz idle wakeup.
        std::mutex s_pollWakeMutex;
        std::condition_variable s_pollWake;
        std::atomic<std::uint64_t> s_configGeneration{ 0 };
        std::atomic<bool> s_disposeRequested{ false };  // run in the next frame work
        std::atomic<const char*> s_pendingBarrier{ nullptr };  // run in the next frame work; callers pass string literals
        thread_local bool t_inFrameWork = false;
        std::int64_t s_lastPollMs = 0;

        // Recently-prefetched cells (FormID -> last-fire time), cooldown-gated so staring at a door doesn't spam the loader.
        std::mutex s_seenMutex;
        std::unordered_map<std::uint64_t, std::chrono::steady_clock::time_point> s_seen;  // by world and coordinates

        // Cells we queued and have not handed back. Keyed by form ID, never by pointer: UnloadCell
        // deletes cells that came from a master file, so a stored pointer could dangle.
        struct OwnedCell
        {
            std::uint32_t worldID;
            std::int64_t lastNearMs;
            bool held;  // the task finished and the guard kept the cell out of the live buffer
        };
        std::mutex s_ownedMutex;
        std::unordered_map<std::uint32_t, OwnedCell> s_owned;
        std::atomic<int> s_ownedCount{ 0 };
        std::atomic<bool> s_disposeOnFinish{ false };  // a save load started: finished tasks unload at once
        bool s_batchActive = false;  // frame work only: a batch was queued and has not fully finished
        constexpr std::size_t kMaxOwnedCells = 50;  // two full 5x5 gates
        constexpr int kMaxUnloadsPerPoll = 4;  // spread disposal over frames so it cannot hitch

        // Between a teleport starting and finishing, nothing new may be queued.
        std::atomic<bool> s_transitionActive{ false };
        std::atomic<std::int64_t> s_transitionSinceMs{ 0 };
        std::atomic<bool> s_needReconcile{ false };
        constexpr std::int64_t kTransitionWatchdogMs = 120000;
        constexpr std::int64_t kBarrierWaitMs = 3000;

        DWORD s_mainThreadId = 0;

        // The scene the world nodes live in; set once this plugin has prepared a world.
        RE::NiNode* s_sceneRoot = nullptr;

        std::int64_t NowMs()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        // Prefetch suppression is an explicit state machine instead of a magic +1h timestamp: a missed
        // LoadingMenu CLOSE could otherwise wedge prefetch off for an hour. InLoad is held for the whole
        // load; CLOSE drops to Quiet(now+5s); a watchdog demotes a stuck InLoad so a dropped close self-heals.
        enum class PfState : int { Free, InLoad, Quiet };
        std::mutex s_pfMutex;
        // Start in InLoad until startup LoadingMenu CLOSE fires so startup/MainMenu is never treated as Free.
        PfState s_pfState = PfState::InLoad;
        std::int64_t s_quietUntilMs = 0;
        std::int64_t s_inLoadSinceMs = 0;
        constexpr std::int64_t kPostLoadQuietMs = 5000;
        // Only demotes InLoad when the loading menu is really gone: the poll re-arms InLoad while the
        // menu is open, so a long first load can never resume prefetch mid-load.
        constexpr std::int64_t kInLoadWatchdogMs = 120000;

        // True when prefetch must not fire (during a load + the post-load quiet window). Cheap; safe on any thread.
        bool PrefetchSuppressed()
        {
            std::lock_guard stateLock(s_pfMutex);
            const auto now = NowMs();
            if (s_pfState == PfState::InLoad) {
                if (now - s_inLoadSinceMs > kInLoadWatchdogMs) {
                    s_quietUntilMs = now + kPostLoadQuietMs;
                    s_pfState = PfState::Quiet;
                    logger::warn("DoorPrefetch: load-active watchdog fired (no menu close seen in {}s) — resuming prefetch",
                        kInLoadWatchdogMs / 1000);
                }
                return true;
            }
            if (s_pfState == PfState::Quiet) {
                if (now < s_quietUntilMs) {
                    return true;
                }
                s_pfState = PfState::Free;
                return false;
            }
            return false;  // Free
        }

        // Monotonic sequence number stamped on every FIRE log line so a tester can attribute a regression to a specific preload. Frame work only.
        std::uint32_t s_fireSeq = 0;

        // Preload-completion timing (frame work only): cells fired but not yet loaded; the poller
        // logs elapsed ms when loadedData appears so testers can see real per-door preload times.
        struct PendingTiming
        {
            std::uint32_t formID;
            std::uint32_t fireSeq;
            std::int64_t firedMs;
            bool exterior;
        };
        std::vector<PendingTiming> s_pendingTimings;
        constexpr std::int64_t kTimingTimeoutMs = 60000;

        // Full-grid completion timing (frame work only): all cells queued by one GRID fire; the
        // poller logs when every one has loadedData, so testers see the true full-grid warm time.
        struct PendingGrid
        {
            std::uint32_t centerID;
            std::uint32_t fireSeq;
            std::int64_t firedMs;
            std::vector<std::uint32_t> cells;
        };
        std::vector<PendingGrid> s_pendingGrids;

        void CheckGridTimings()
        {
            if (s_pendingGrids.empty()) {
                return;
            }
            const auto now = NowMs();
            for (auto it = s_pendingGrids.begin(); it != s_pendingGrids.end();) {
                int loaded = 0;
                for (const auto id : it->cells) {
                    auto* cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(id);
                    if (cell && cell->GetRuntimeData().loadedData != nullptr) {
                        ++loaded;
                    }
                }
                if (loaded == static_cast<int>(it->cells.size())) {
                    logger::info("DoorPrefetch GRID-DONE #{} center={:08X} all {} cells loaded in {} ms",
                        it->fireSeq, it->centerID, it->cells.size(), now - it->firedMs);
                    it = s_pendingGrids.erase(it);
                } else if (now - it->firedMs > kTimingTimeoutMs) {
                    logger::info("DoorPrefetch GRID-TIMEOUT #{} center={:08X} {}/{} cells loaded after {}s (rest cancelled or lost)",
                        it->fireSeq, it->centerID, loaded, it->cells.size(), kTimingTimeoutMs / 1000);
                    it = s_pendingGrids.erase(it);
                } else {
                    ++it;
                }
            }
        }

        // Called each poll in frame work; logs completion time for fired preloads.
        void CheckPreloadTimings()
        {
            if (s_pendingTimings.empty()) {
                return;
            }
            const auto now = NowMs();
            for (auto it = s_pendingTimings.begin(); it != s_pendingTimings.end();) {
                auto* cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(it->formID);
                if (cell && cell->GetRuntimeData().loadedData != nullptr) {
                    logger::info("DoorPrefetch DONE #{} {} cell={:08X} \"{}\" loaded in {} ms",
                        it->fireSeq, it->exterior ? "ext" : "int", it->formID, cell->GetFormEditorID(), now - it->firedMs);
                    it = s_pendingTimings.erase(it);
                } else if (now - it->firedMs > kTimingTimeoutMs) {
                    // Exterior entries are routinely cancelled by the transition barrier, so an
                    // unfinished one is expected, not alarming.
                    if (it->exterior) {
                        logger::info("DoorPrefetch: ext preload #{} cell={:08X} not loaded after {}s (cancelled at transition/abandon, or task lost)",
                            it->fireSeq, it->formID, kTimingTimeoutMs / 1000);
                    } else {
                        logger::warn("DoorPrefetch: preload #{} cell={:08X} not loaded after {}s — task lost or cancelled",
                            it->fireSeq, it->formID, kTimingTimeoutMs / 1000);
                    }
                    it = s_pendingTimings.erase(it);
                } else {
                    ++it;
                }
            }
        }

        // Dwell gate (frame work only): a gate door must be under the crosshair for N consecutive polls before it fires. Keyed by door form ID, reset when a poll misses it.
        std::uint32_t s_pollTick = 0;
        struct DwellEntry { std::uint32_t lastTick; int count; };
        std::unordered_map<std::uint32_t, DwellEntry> s_dwell;

        bool DwellSatisfied(std::uint32_t a_formID, int a_dwell)
        {
            if (a_dwell <= 1) {
                return true;
            }
            auto& e = s_dwell[a_formID];
            // The same destination can appear in more than one CrosshairPickData
            // handle (and in the extended pick) during a single poll. Do not treat
            // that duplicate observation as a missed tick and reset its dwell.
            if (e.lastTick == s_pollTick) {
                return e.count >= a_dwell;
            }
            e.count = (e.lastTick == s_pollTick - 1) ? (e.count + 1) : 1;
            e.lastTick = s_pollTick;
            return e.count >= a_dwell;
        }

        // --- Engine linked-interior door-list probe (diagnostic, bDebugEngineDoorProbe) ---------------
        // Reads the engine's door-tracking manager (the list PlayerCharacter::Update preloads from when
        // bPreloadLinkedInteriors is on) and the TES interior-preload ring, and logs both ~1/s so a
        // tester walk shows exactly which doors the engine tracked, preloaded, and evicted.
        // Layout (Ghidra AE 1.6.1170): manager global at base+0x30fdab0; entry data* at mgr+0x1A8,
        // entry count at mgr+0x18C, freed-hole count at mgr+0x190; entries are 0x10 bytes
        // {u32, u32 refrHandle, u64 rawPtr (0 = hole)}. TES interior ring: cell* array ptr at
        // TES+0xC8, uInteriorCellBuffer slots. AE 1.6.1170 only; silently unavailable elsewhere.
        std::uintptr_t s_probeDoorMgrGlobal = 0;

        RE::TESObjectCELL* GetDoorDestinationCell(RE::TESObjectREFR* a_door);

        void ResolveDoorProbe()
        {
            const auto ver = REL::Module::get().version();
            if (ver[0] == 1 && ver[1] == 6 && ver[2] == 1170) {
                const auto base = reinterpret_cast<std::uintptr_t>(::GetModuleHandleA(nullptr));
                s_probeDoorMgrGlobal = base + 0x30fdab0;
                logger::info("DoorPrefetch: engine door-list probe available (AE 1.6.1170)");
            }
        }

        const char* CellStateName(std::uint8_t a_state)
        {
            // RE::TESObjectCELL::CellState (byte at cell+0x44)
            switch (a_state) {
            case 0: return "none";
            case 1: return "unloading";
            case 2: return "loadingData";
            case 3: return "loaded";
            case 4: return "detaching";
            case 5: return "attachQueued";
            case 6: return "attaching";
            case 7: return "attached";
            default: return "?";
            }
        }

        // SEH-guarded raw reads (POD-only; no C++ objects so __try is legal). A wrong offset on a
        // future patch logs a failure code instead of taking the game down.
        struct RawDoorEntry
        {
            std::uint32_t handle;
        };

        // Returns entries found (>=0), -1 manager null, -2 access violation. Layout from the engine's
        // own list-walker FUN_1407527d0: entry data* at mgr+0x1A8, entry count at mgr+0x18C, freed-hole
        // count at mgr+0x190; entries are 0x10 bytes {u32, u32 refrHandle, u64 rawPtr(0 = hole)}.
        // The engine resolves entries via the handle, never the raw pointer — so do we.
        int ReadDoorEntriesGuarded(std::uintptr_t a_mgrGlobal, RawDoorEntry* a_out, int a_cap,
                                   std::int32_t* a_total, std::int32_t* a_holes) noexcept
        {
            __try {
                const auto mgr = *reinterpret_cast<std::uintptr_t*>(a_mgrGlobal);
                if (!mgr) {
                    return -1;
                }
                const auto data = *reinterpret_cast<std::uintptr_t*>(mgr + 0x1a8);
                *a_total = *reinterpret_cast<std::int32_t*>(mgr + 0x18c);
                *a_holes = *reinterpret_cast<std::int32_t*>(mgr + 0x190);
                if (!data || *a_total <= 0 || *a_total > 4096) {
                    return 0;
                }
                int n = 0;
                for (std::int32_t i = 0; i < *a_total && n < a_cap; ++i) {
                    const auto entry = data + static_cast<std::uintptr_t>(i) * 0x10;
                    if (*reinterpret_cast<std::uintptr_t*>(entry + 8) == 0) {
                        continue;  // hole
                    }
                    a_out[n++].handle = *reinterpret_cast<std::uint32_t*>(entry + 4);
                }
                return n;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return -2;
            }
        }

        // Guarded TES interior-ring read: formID (+0x14) and cellState (+0x44) per slot, no virtuals.
        // Returns slots read, -2 on access violation.
        int ReadRingGuarded(std::uintptr_t a_tes, int a_slots, std::uint32_t* a_formIDs, std::uint8_t* a_states) noexcept
        {
            __try {
                const auto ringData = *reinterpret_cast<std::uintptr_t*>(a_tes + 0xC8);
                if (!ringData) {
                    return 0;
                }
                int n = 0;
                for (int i = 0; i < a_slots; ++i) {
                    const auto cell = *reinterpret_cast<std::uintptr_t*>(ringData + static_cast<std::uintptr_t>(i) * 8);
                    if (cell) {
                        a_formIDs[n] = *reinterpret_cast<std::uint32_t*>(cell + 0x14);
                        a_states[n] = *reinterpret_cast<std::uint8_t*>(cell + 0x44);
                    } else {
                        a_formIDs[n] = 0;
                        a_states[n] = 0xFF;
                    }
                    ++n;
                }
                return n;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return -2;
            }
        }

        // Frame work only.
        void ProbeTick()
        {
            const auto& cfg = Config::Get();
            if (!cfg.debugEngineDoorProbe || !s_probeDoorMgrGlobal) {
                return;
            }
            static std::uint32_t s_probeCnt = 0;
            const int every = cfg.prefetchPollMs > 0 ? (std::max)(1, 1000 / cfg.prefetchPollMs) : 10;
            if (++s_probeCnt % every) {
                return;  // about 1 Hz, or once per poll when polling is slower than that
            }

            RawDoorEntry entries[8];
            std::int32_t total = 0;
            std::int32_t holes = 0;
            const int n = ReadDoorEntriesGuarded(s_probeDoorMgrGlobal, entries, 8, &total, &holes);
            if (n == -1) {
                logger::info("EngineDoorProbe: manager null");
                return;
            }
            if (n == -2) {
                logger::warn("EngineDoorProbe: access violation reading door list — layout mismatch, probe output invalid");
                return;
            }

            std::string doors;
            for (int i = 0; i < n; ++i) {
                // Resolve like the engine does: handle -> validated NiPointer, never the raw pointer.
                RE::NiPointer<RE::TESObjectREFR> refr;
                RE::LookupReferenceByHandle(entries[i].handle, refr);
                if (!refr) {
                    doors += fmt::format(" h{:08X}->stale", entries[i].handle);
                    continue;
                }
                auto* cell = GetDoorDestinationCell(refr.get());
                if (cell) {
                    const auto state = *(reinterpret_cast<const std::uint8_t*>(cell) + 0x44);
                    doors += fmt::format(" {:08X}->{:08X}\"{}\"({}{})", refr->GetFormID(), cell->GetFormID(),
                        cell->GetFormEditorID(), CellStateName(state),
                        cell->GetRuntimeData().loadedData ? ",ld" : "");
                } else {
                    doors += fmt::format(" {:08X}->none", refr->GetFormID());
                }
            }

            std::string ring;
            if (auto* tes = RE::TES::GetSingleton()) {
                int slots = 3;
                if (auto* col = RE::INISettingCollection::GetSingleton()) {
                    if (auto* setting = col->GetSetting("uInterior Cell Buffer:General")) {
                        slots = static_cast<int>(setting->GetUnsignedInteger());
                    }
                }
                if (slots > 0 && slots <= 16) {
                    std::uint32_t formIDs[16];
                    std::uint8_t states[16];
                    const int r = ReadRingGuarded(reinterpret_cast<std::uintptr_t>(tes), slots, formIDs, states);
                    if (r == -2) {
                        ring = " AV";
                    } else {
                        for (int i = 0; i < r; ++i) {
                            if (states[i] == 0xFF) {
                                ring += fmt::format(" [{}]-", i);
                            } else {
                                ring += fmt::format(" [{}]{:08X}({})", i, formIDs[i], CellStateName(states[i]));
                            }
                        }
                    }
                }
            }

            logger::info("EngineDoorProbe: tracked={} (raw {}-{}){}  ring:{}",
                total - holes, total, holes, doors.empty() ? " (none)" : doors.c_str(),
                ring.empty() ? " n/a" : ring.c_str());
        }

        // Engine prologues, read from each runtime's image in the Combined Ghidra project. -1 skips rel32 fields.
        // SE and VR share one build lineage, as do 1.6.1170 and 1.6.1179; 1.7 changed QueueCellLoad's prologue.
        constexpr std::int16_t kQueueCellLoadSeVr[] = {
            0x48, 0x85, 0xD2, 0x0F, 0x84, -1, -1, -1, -1, 0x48, 0x8B, 0xC4, 0x57, 0x41, 0x54, 0x41,
            0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x60, 0x48, 0xC7, 0x40, 0xC0, 0xFE, 0xFF, 0xFF
        };
        constexpr std::int16_t kQueueCellLoadAE16[] = {
            0x48, 0x85, 0xD2, 0x0F, 0x84, -1, -1, -1, -1, 0x4C, 0x8B, 0xDC, 0x56, 0x57, 0x41, 0x55,
            0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x49, 0xC7, 0x43, 0xC0, 0xFE, 0xFF, 0xFF, 0xFF
        };
        constexpr std::int16_t kQueueCellLoadAE17[] = {
            0x48, 0x85, 0xD2, 0x0F, 0x84, -1, -1, -1, -1, 0x4C, 0x8B, 0xDC, 0x57, 0x41, 0x54, 0x41,
            0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x49, 0xC7, 0x43, 0xC0, 0xFE, 0xFF, 0xFF
        };
        constexpr std::int16_t kTryCancelSeVr[] = {
            0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x60, 0x48,
            0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48, 0x8B, 0xE9, 0x48, 0x89, 0x8C, 0x24, 0xB0
        };
        constexpr std::int16_t kTryCancelAE[] = {
            0x48, 0x89, 0x4C, 0x24, 0x08, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41,
            0x57, 0x48, 0x83, 0xEC, 0x58, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48, 0x8B
        };
        constexpr std::int16_t kAddCellToBufferSeVr[] = {
            0x48, 0x85, 0xD2, 0x74, 0x0F, 0xF6, 0x42, 0x40, 0x01, 0x0F, 0x85, 0x11, 0x00, 0x00, 0x00, 0xE9,
            -1, -1, -1, -1, 0xC3
        };
        constexpr std::int16_t kAddCellToBufferAE[] = {
            0x48, 0x85, 0xD2, 0x0F, 0x84, -1, -1, -1, -1, 0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48,
            0x83, 0xEC, 0x20, 0xF6, 0x42, 0x40, 0x01, 0x48, 0x8B, 0xDA, 0x48, 0x8B, 0xF9
        };
        constexpr std::int16_t kUnloadCellSeVr[] = {
            0x48, 0x85, 0xD2, 0x0F, 0x84, -1, -1, -1, -1, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83,
            0xEC, 0x30, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF
        };
        constexpr std::int16_t kUnloadCellAE[] = {
            0x48, 0x85, 0xD2, 0x0F, 0x84, -1, -1, -1, -1, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56,
            0x41, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF
        };
        // 1.5.97 has the body inline; the other flat runtimes have a one-jump thunk to it.
        constexpr std::int16_t kFlushLoaderSE[] = {
            0x40, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF
        };
        constexpr std::int16_t kFlushLoaderThunk[] = { 0xE9, -1, -1, -1, -1, 0xCC };
        // Every BSTEventSource<T>::SendEvent has this shape, so each hook also checks its event source.
        constexpr std::int16_t kSendEventSeVr[] = {
            0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x60,
            0x48, 0xC7, 0x44, 0x24, 0x40, 0xFE, 0xFF, 0xFF, 0xFF
        };
        constexpr std::int16_t kSendEventAE[] = {
            0x48, 0x8B, 0xC4, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x40,
            0x48, 0xC7, 0x40, 0xC8, 0xFE, 0xFF, 0xFF, 0xFF
        };
        constexpr std::int16_t kRequestModelSeVr[] = {
            0x48, 0x8B, 0xC4, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0x30, 0x02,
            0x00, 0x00, 0x48, 0xC7, 0x44, 0x24, 0x50, 0xFE, 0xFF, 0xFF, 0xFF
        };
        constexpr std::int16_t kRequestModelAE[] = {
            0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x20, 0x55, 0x56, 0x41, 0x56, 0x48, 0x81, 0xEC, 0x70, 0x01,
            0x00, 0x00, 0x45, 0x8B, 0xF1, 0x49, 0x8B, 0xF0, 0x48, 0x8B, 0xEA
        };
        constexpr std::int16_t kFreeModelSeVr[] = {
            0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0x42, 0x0C, 0x48, 0x8B, 0xDA, 0x4C, 0x8B, 0xC1, 0x41,
            0xB9, 0x00, 0x00, 0x00, 0x40, 0x8B, 0xD0, 0x3D, 0x01, 0x00, 0x00, 0x30
        };
        constexpr std::int16_t kFreeModelAE[] = {
            0x48, 0x8B, 0x11, 0x48, 0x85, 0xD2, 0x74, 0x3D, 0x4C, 0x8B, 0x0D, -1, -1, -1, -1, 0x41,
            0xBA, 0x00, 0x00, 0x00, 0x40, 0x8B, 0x42, 0x0C
        };
        constexpr std::int16_t kLoadCellRecords[] = {
            0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0xF6, 0x41, 0x40, 0x10, 0x48, 0x8B, 0xD9, 0x74, 0x08, 0xB0,
            0x01, 0x48, 0x83, 0xC4, 0x30, 0x5B, 0xC3, 0x48, 0x89, 0x6C, 0x24, 0x40
        };
        constexpr std::int16_t kGetOrLoadCellSeVr[] = {
            0x44, 0x89, 0x44, 0x24, 0x18, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41,
            0x57, 0x48, 0x83, 0xEC, 0x48, 0x48, 0xC7, 0x44, 0x24, 0x30, 0xFE, 0xFF, 0xFF, 0xFF
        };
        constexpr std::int16_t kGetOrLoadCellAE[] = {
            0x4C, 0x8B, 0xDC, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48,
            0x83, 0xEC, 0x48, 0x49, 0xC7, 0x43, 0xA0, 0xFE, 0xFF, 0xFF, 0xFF, 0x4C, 0x8B, 0xF1
        };
        constexpr std::int16_t kProcessCompletionsSeVr[] = {
            0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x30,
            0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF
        };
        constexpr std::int16_t kProcessCompletionsAE[] = {
            0x4C, 0x8B, 0xDC, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83,
            0xEC, 0x40, 0x49, 0xC7, 0x43, 0xC0, 0xFE, 0xFF, 0xFF, 0xFF
        };
        constexpr std::int16_t kCreatePortalGraph[] = {
            0x40, 0x53, 0x56, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7, 0x44, 0x24,
            0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48, 0x8B, 0xD9
        };

        RE::TESWorldSpace* CurrentWorld()
        {
            auto* tes = RE::TES::GetSingleton();
            return tes ? tes->GetRuntimeData2().worldSpace : nullptr;
        }

        bool IsDetachedLoaded(RE::TESObjectCELL* a_cell)
        {
            // Same range the engine's cancel path treats as unloadable, minus attaching/attached.
            const auto state = static_cast<std::uint8_t>(a_cell->cellState.get());
            return state >= 3 && state <= 5 && a_cell->GetRuntimeData().loadedData != nullptr;
        }

        void UnloadIfDetached(RE::TESObjectCELL* a_cell)
        {
            if (a_cell && !a_cell->IsAttached() && IsDetachedLoaded(a_cell)) {
                s_unloadCell(RE::TESDataHandler::GetSingleton(), a_cell);
            }
        }

        bool IsInExteriorBuffer(const RE::TESObjectCELL* a_cell)
        {
            auto* tes = RE::TES::GetSingleton();
            auto* settings = RE::INISettingCollection::GetSingleton();
            auto* size = settings ? settings->GetSetting("uExterior Cell Buffer:General") : nullptr;
            if (!tes || !tes->exteriorBuffer || !size) {
                return true;  // cannot tell: leave the cell to the engine rather than risk unloading a live one
            }
            const auto slots = size->GetUnsignedInteger();
            if (slots == 0 || slots > 4096) {
                return true;
            }
            for (std::uint32_t i = 0; i < slots; ++i) {
                if (tes->exteriorBuffer[i] == a_cell) {
                    return true;
                }
            }
            return false;
        }

        // The worldspace guard the engine omits. Vanilla only queues cells of the current worldspace,
        // so AddCellToBuffer never had to check. Cells we did not queue always pass straight through.
        void HookedAddCellToBuffer(RE::TES* a_tes, RE::TESObjectCELL* a_cell)
        {
            if (a_cell && a_tes && s_ownedCount.load(std::memory_order_relaxed) != 0) {
                std::unique_lock lock(s_ownedMutex);
                if (const auto it = s_owned.find(a_cell->GetFormID()); it != s_owned.end()) {
                    // A save load is resetting the world: whichever worldspace this is, it must not stay loaded.
                    if (s_disposeOnFinish.load(std::memory_order_relaxed)) {
                        s_owned.erase(it);
                        s_ownedCount.fetch_sub(1, std::memory_order_relaxed);
                        lock.unlock();
                        UnloadIfDetached(a_cell);
                        return;
                    }
                    auto* world = a_cell->IsExteriorCell() ? a_cell->GetRuntimeData().worldSpace : nullptr;
                    if (world && world != a_tes->GetRuntimeData2().worldSpace) {
                        it->second.held = true;
                        return;
                    }
                    // Its worldspace is current now: from here on it is an ordinary engine cell.
                    s_owned.erase(it);
                    s_ownedCount.fetch_sub(1, std::memory_order_relaxed);
                }
            }
            s_origAddCellToBuffer(a_tes, a_cell);
        }

        // Script events from held cells. The sets hold form IDs, because a held cell can be deleted when it
        // unloads. Only the main thread and frame work deliver them; any thread can add to them.
        std::mutex s_heldEventsMutex;
        std::unordered_set<std::uint32_t> s_heldObjectEvents;
        std::unordered_set<std::uint32_t> s_heldCellEvents;
        std::atomic<int> s_heldEventCount{ 0 };

        bool IsHeldCell(const RE::TESObjectCELL* a_cell)
        {
            auto* world = a_cell->IsExteriorCell() ? a_cell->GetRuntimeData().worldSpace : nullptr;
            if (!world || world == CurrentWorld()) {
                return false;
            }
            std::lock_guard lock(s_ownedMutex);
            return s_owned.contains(a_cell->GetFormID());
        }

        void HookedSendObjectLoaded(RE::BSTEventSource<RE::TESObjectLoadedEvent>* a_source, const RE::TESObjectLoadedEvent* a_event)
        {
            auto* holder = RE::ScriptEventSourceHolder::GetSingleton();
            if (a_event && holder && a_source == holder->GetEventSource<RE::TESObjectLoadedEvent>()) {
                if (a_event->loaded) {
                    if (s_ownedCount.load(std::memory_order_relaxed) != 0) {
                        auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(a_event->formID);
                        auto* cell = ref ? ref->GetParentCell() : nullptr;
                        if (cell && IsHeldCell(cell)) {
                            std::lock_guard lock(s_heldEventsMutex);
                            if (s_heldObjectEvents.insert(a_event->formID).second) {
                                s_heldEventCount.fetch_add(1, std::memory_order_relaxed);
                            }
                            return;
                        }
                    }
                } else if (s_heldEventCount.load(std::memory_order_relaxed) != 0) {
                    std::lock_guard lock(s_heldEventsMutex);
                    if (s_heldObjectEvents.erase(a_event->formID) != 0) {
                        s_heldEventCount.fetch_sub(1, std::memory_order_relaxed);
                        return;  // the script never heard this reference load, so it must not hear it unload
                    }
                }
            }
            s_origSendObjectLoaded(a_source, a_event);
        }

        void HookedSendCellLoaded(RE::BSTEventSource<RE::TESCellFullyLoadedEvent>* a_source, const RE::TESCellFullyLoadedEvent* a_event)
        {
            auto* holder = RE::ScriptEventSourceHolder::GetSingleton();
            if (a_event && a_event->cell && holder && a_source == holder->GetEventSource<RE::TESCellFullyLoadedEvent>() &&
                s_ownedCount.load(std::memory_order_relaxed) != 0 && IsHeldCell(a_event->cell)) {
                std::lock_guard lock(s_heldEventsMutex);
                if (s_heldCellEvents.insert(a_event->cell->GetFormID()).second) {
                    s_heldEventCount.fetch_add(1, std::memory_order_relaxed);
                }
                return;
            }
            s_origSendCellLoaded(a_source, a_event);
        }

        // Delivers what was kept back for the world the player is now in, references before their cells as
        // the engine does. The engine sends OnCellLoad once per cell load, so this is its only delivery.
        // Entries whose reference or cell has gone are forgotten; other worlds stay held.
        void ReleaseHeldEvents()
        {
            if (s_heldEventCount.load(std::memory_order_relaxed) == 0 ||
                (::GetCurrentThreadId() != s_mainThreadId && !t_inFrameWork)) {
                return;
            }
            auto* holder = RE::ScriptEventSourceHolder::GetSingleton();
            auto* current = CurrentWorld();
            if (!holder) {
                return;
            }
            std::vector<std::uint32_t> objects;
            std::vector<RE::TESObjectCELL*> cells;
            {
                std::lock_guard lock(s_heldEventsMutex);
                for (auto it = s_heldObjectEvents.begin(); it != s_heldObjectEvents.end();) {
                    auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(*it);
                    auto* cell = ref ? ref->GetParentCell() : nullptr;
                    if (!cell) {
                        it = s_heldObjectEvents.erase(it);
                    } else if (current && cell->GetRuntimeData().worldSpace == current) {
                        objects.push_back(*it);
                        it = s_heldObjectEvents.erase(it);
                    } else {
                        ++it;
                    }
                }
                for (auto it = s_heldCellEvents.begin(); it != s_heldCellEvents.end();) {
                    auto* cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(*it);
                    if (!cell || !cell->GetRuntimeData().loadedData) {
                        it = s_heldCellEvents.erase(it);
                    } else if (current && cell->GetRuntimeData().worldSpace == current) {
                        cells.push_back(cell);
                        it = s_heldCellEvents.erase(it);
                    } else {
                        ++it;
                    }
                }
                s_heldEventCount.store(static_cast<int>(s_heldObjectEvents.size() + s_heldCellEvents.size()), std::memory_order_relaxed);
            }
            if (objects.empty() && cells.empty()) {
                return;
            }
            logger::info("DoorPrefetch: delivered {} reference and {} cell load events held for world {:08X}", objects.size(), cells.size(), current->GetFormID());
            for (const auto formID : objects) {
                RE::TESObjectLoadedEvent event{};
                event.formID = formID;
                event.loaded = true;
                s_origSendObjectLoaded(holder->GetEventSource<RE::TESObjectLoadedEvent>(), &event);
            }
            for (auto* cell : cells) {
                RE::TESCellFullyLoadedEvent event{};
                event.cell = cell;
                s_origSendCellLoaded(holder->GetEventSource<RE::TESCellFullyLoadedEvent>(), &event);
            }
        }

        // The return address of the one direct call to a_target in the a_length bytes at a_start, or 0.
        std::uintptr_t FindCallReturn(std::uintptr_t a_start, std::size_t a_length, std::uintptr_t a_target)
        {
            std::uintptr_t found = 0;
            for (auto at = a_start; at + 5 <= a_start + a_length; ++at) {
                if (*reinterpret_cast<const std::uint8_t*>(at) != 0xE8) {
                    continue;
                }
                std::int32_t relative = 0;
                std::memcpy(&relative, reinterpret_cast<const void*>(at + 1), sizeof(relative));
                if (at + 5 + static_cast<std::intptr_t>(relative) == a_target) {
                    if (found != 0) {
                        return 0;
                    }
                    found = at + 5;
                }
            }
            return found;
        }

        std::uint64_t HookedProcessCompletions(void* a_io);

        // The four engine functions the preloads hook. The hooks go in only once a preload is switched
        // on (EnsurePreloadHooks): with both off, the default, this plugin leaves the engine's cell, event
        // and IO code untouched and pauses no threads while the main menu comes up.
        std::uintptr_t s_hookAddCellToBuffer = 0;
        std::uintptr_t s_hookObjectLoaded = 0;
        std::uintptr_t s_hookCellLoaded = 0;
        std::uintptr_t s_hookCompletions = 0;
        std::atomic<bool> s_hooksInstalled{ false };
        std::atomic<bool> s_hooksFailed{ false };
        // Set only once kPostLoadGame or kNewGame has delivered a live game session.
        std::atomic<bool> s_worldEntered{ false };

        // Resolve the exterior loader contract for this runtime. Any target that is not the expected
        // code leaves the feature off; another mod's patch on a target is reported and chained.
        // Nothing is patched here.
        bool ResolveExteriorLoader()
        {
            const auto ver = REL::Module::get().version();
            const auto* targets = RuntimeTargets::Find(RuntimeTargets::kCellTargets, ver[0], ver[1], ver[2]);
            if (!targets) {
                logger::info("DoorPrefetch: exterior loader unknown on runtime {}.{}.{}; exterior preload disabled",
                    ver[0], ver[1], ver[2]);
                return false;
            }

            using Signature = TargetValidation::Signature;
            const bool seOrVR = ver[1] < 6;
            const bool ae17 = ver[1] == 7;
            const Signature queueSig = seOrVR ? Signature(kQueueCellLoadSeVr) :
                ae17                          ? Signature(kQueueCellLoadAE17) :
                                                Signature(kQueueCellLoadAE16);
            const Signature cancelSig = seOrVR ? Signature(kTryCancelSeVr) : Signature(kTryCancelAE);
            const Signature addSig = seOrVR ? Signature(kAddCellToBufferSeVr) : Signature(kAddCellToBufferAE);
            const Signature unloadSig = seOrVR ? Signature(kUnloadCellSeVr) : Signature(kUnloadCellAE);
            const Signature flushSig = ver[1] == 5 ? Signature(kFlushLoaderSE) : Signature(kFlushLoaderThunk);
            const Signature completionsSig = seOrVR ? Signature(kProcessCompletionsSeVr) : Signature(kProcessCompletionsAE);
            const Signature getOrLoadSig = seOrVR ? Signature(kGetOrLoadCellSeVr) : Signature(kGetOrLoadCellAE);
            const Signature sendEventSig = seOrVR ? Signature(kSendEventSeVr) : Signature(kSendEventAE);

            const auto base = reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr));
            const auto loaderGlobal = base + targets->loaderGlobal;
            const bool ok =
                TargetValidation::Usable(TargetValidation::Check(base + targets->queueCellLoad, queueSig, "DoorPrefetch QueueCellLoad")) &&
                TargetValidation::Usable(TargetValidation::Check(base + targets->tryCancel, cancelSig, "DoorPrefetch TryCancel")) &&
                TargetValidation::Usable(TargetValidation::Check(base + targets->flushLoader, flushSig, "DoorPrefetch flush")) &&
                TargetValidation::Usable(TargetValidation::Check(base + targets->addCellToBuffer, addSig, "DoorPrefetch AddCellToBuffer")) &&
                TargetValidation::Usable(TargetValidation::Check(base + targets->unloadCell, unloadSig, "DoorPrefetch UnloadCell")) &&
                TargetValidation::Usable(TargetValidation::Check(base + targets->createPortalGraph, Signature(kCreatePortalGraph), "DoorPrefetch world setup")) &&
                TargetValidation::Usable(TargetValidation::Check(base + targets->ioCompletions, completionsSig, "DoorPrefetch IO completions")) &&
                TargetValidation::Usable(TargetValidation::Check(base + targets->getOrLoadCell, getOrLoadSig, "DoorPrefetch GetOrLoadExteriorCell")) &&
                TargetValidation::Usable(TargetValidation::Check(base + targets->sendObjectLoaded, sendEventSig, "DoorPrefetch object load event")) &&
                TargetValidation::Usable(TargetValidation::Check(base + targets->sendCellLoaded, sendEventSig, "DoorPrefetch cell load event")) &&
                loaderGlobal % alignof(void*) == 0 && TargetValidation::IsImageData(loaderGlobal, sizeof(void*));
            if (!ok) {
                logger::warn("DoorPrefetch: exterior targets failed validation; exterior preload disabled");
                return false;
            }

            s_frameCompletionsReturn = FindCallReturn(base + targets->ioFrame, 0x100, base + targets->ioCompletions);
            if (s_frameCompletionsReturn == 0) {
                logger::warn("DoorPrefetch: the frame's IO step does not call the IO completions directly; exterior preload disabled");
                return false;
            }

            s_hookAddCellToBuffer = base + targets->addCellToBuffer;
            s_hookObjectLoaded = base + targets->sendObjectLoaded;
            s_hookCellLoaded = base + targets->sendCellLoaded;
            s_hookCompletions = base + targets->ioCompletions;

            s_queueCellLoad = reinterpret_cast<QueueCellLoadFn>(base + targets->queueCellLoad);
            s_tryCancel = reinterpret_cast<TryCancelFn>(base + targets->tryCancel);
            s_flushLoader = reinterpret_cast<FlushLoaderFn>(base + targets->flushLoader);
            s_unloadCell = reinterpret_cast<UnloadCellFn>(base + targets->unloadCell);
            s_createPortalGraph = reinterpret_cast<CreatePortalGraphFn>(base + targets->createPortalGraph);
            s_getOrLoadCell = reinterpret_cast<GetOrLoadCellFn>(base + targets->getOrLoadCell);
            s_engineLoaderPtr = reinterpret_cast<void**>(loaderGlobal);
            s_taskStateOffset = targets->taskStateOffset;
            logger::info("DoorPrefetch: exterior targets validated on {}.{}.{}", ver[0], ver[1], ver[2]);
            return true;
        }

        // Frame work, or the main thread where the engine fires its teleport and save-load events.
        bool OnWorldThread()
        {
            return t_inFrameWork || ::GetCurrentThreadId() == s_mainThreadId;
        }

        // ---- Plugin reads on the main thread
        // The engine gives every thread other than the main thread its own copy of each plugin file it
        // reads from, opened on first use and kept open until the game exits. Frame work moves between
        // the engine's worker threads and its main thread, so a read made wherever it happens to be
        // opens every plugin involved once per worker. On a large load order that uses up the game's file
        // handles, after which saves show as corrupted and menu text goes missing. The two reads made
        // here, the far cells of a gate and the object list of an interior, are therefore kept as
        // requests and carried out by the main thread itself, which reads through the files the game
        // already holds. During play frame work never is that thread, and SKSE's task queue runs on the
        // workers too, so the request travels as a thread message: the main loop picks it up between two
        // frames, where a hook on that thread's message retrieval does the reading.
        std::atomic<bool> s_readsWanted{ false };
        constexpr std::int64_t kReadRequestMaxAgeMs = 3000;
        std::mutex s_frameGate;  // frame work holds it; the main thread reads only while it is free

        // The thread the engine compares against when it decides whether a read needs a per-thread plugin
        // copy: Main + 0x28 on SE and AE, Main + 0x20 on VR. Read at those offsets because the library's
        // Main has neither layout in a build for all runtimes. It must also be the thread this plugin was
        // loaded on, so a wrong value on some runtime means no reads instead of leaked files.
        std::uint32_t EngineMainThreadId()
        {
            const auto* main = reinterpret_cast<const std::byte*>(RE::Main::GetSingleton());
            if (!main) {
                return 0;
            }
            return *reinterpret_cast<const std::uint32_t*>(main + (REL::Module::IsVR() ? 0x20 : 0x28));
        }

        bool OnEngineMainThread()
        {
            const auto current = ::GetCurrentThreadId();
            return current == EngineMainThreadId() && current == s_mainThreadId;
        }

        // The same moments a poll stays idle: a load, a pausing menu, or no loaded player cell.
        bool PluginReadAllowed()
        {
            auto* ui = RE::UI::GetSingleton();
            auto* player = RE::PlayerCharacter::GetSingleton();
            return !s_transitionActive.load(std::memory_order_relaxed) && !PrefetchSuppressed() && player && player->GetParentCell() &&
                   !(ui && (ui->GameIsPaused() || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)));
        }

        // The interior model warm-up shares the runtime tables but none of the exterior hooks, so it is
        // resolved on its own and can be available when the exterior backend is not.
        bool ResolveInteriorWarm()
        {
            const auto ver = REL::Module::get().version();
            const auto* targets = RuntimeTargets::Find(RuntimeTargets::kCellTargets, ver[0], ver[1], ver[2]);
            if (!targets) {
                return false;
            }
            using Signature = TargetValidation::Signature;
            const bool seOrVR = ver[1] < 6;
            const auto base = reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr));
            const bool ok =
                TargetValidation::Usable(TargetValidation::Check(base + targets->requestModel,
                    seOrVR ? Signature(kRequestModelSeVr) : Signature(kRequestModelAE), "InteriorWarm model precache")) &&
                TargetValidation::Usable(TargetValidation::Check(base + targets->freeModel,
                    seOrVR ? Signature(kFreeModelSeVr) : Signature(kFreeModelAE), "InteriorWarm model release")) &&
                TargetValidation::Usable(TargetValidation::Check(base + targets->loadCellRecords, Signature(kLoadCellRecords),
                    "InteriorWarm cell records")) &&
                (!seOrVR || (targets->entryDbGlobal != 0 && TargetValidation::IsImageData(base + targets->entryDbGlobal, sizeof(void*))));
            if (!ok) {
                logger::warn("DoorPrefetch: interior model targets failed validation; interior model preload disabled");
                return false;
            }
            s_requestModel = reinterpret_cast<RequestModelFn>(base + targets->requestModel);
            s_freeModel = reinterpret_cast<void*>(base + targets->freeModel);
            s_entryDbPtr = seOrVR ? reinterpret_cast<void**>(base + targets->entryDbGlobal) : nullptr;
            s_loadCellRecords = reinterpret_cast<LoadCellRecordsFn>(base + targets->loadCellRecords);
            logger::info("DoorPrefetch: interior model targets validated on {}.{}.{}", ver[0], ver[1], ver[2]);
            return true;
        }

        // ---- Interior model warm-up
        // Loading an interior early is what made shelf clutter sag and heavy interiors crash in 1.0.4: the
        // engine's preload attaches every object's 3D and physics. This never builds or attaches anything.
        // It reads the interior's object list, which the engine itself does once per cell and then skips,
        // and asks the model cache for each model the way Papyrus Game.RequestModel does, with the same
        // settings a normal load uses. The cache keys entries by path, so the engine's own load then finds
        // them ready. A released entry is freed soon after, so the handles are kept until the player is
        // inside, walks away, or loads a save. No 3D means no OnLoad or OnCellLoad, and nothing is placed.
        struct WarmedInterior
        {
            std::uint32_t cellID;
            std::int64_t lastNearMs;
            std::vector<std::string> pending;
            std::vector<void*> handles;
            std::int64_t requestUs = 0;  // frame time spent asking for the models, for the log
        };
        struct WarmRead
        {
            std::uint32_t cellID = 0;
            const char* source = "";
            std::int64_t postedMs = 0;  // when a poll last asked for it
        };
        std::mutex s_warmMutex;
        std::vector<WarmedInterior> s_warmed;
        WarmRead s_warmRead;                     // guarded by s_warmMutex
        std::vector<std::uint32_t> s_warmEmpty;  // interiors found to hold no models, guarded by s_warmMutex
        constexpr std::size_t kMaxWarmedInteriors = 2;
        constexpr std::size_t kMaxModelsPerInterior = 512;
        constexpr std::size_t kModelRequestsPerPoll = 64;
        constexpr std::int64_t kInteriorWarmAbandonMs = 20000;
        constexpr float kInteriorWarmDistance = 1536.0f;

        void FreeModelHandle(void* a_handle)
        {
            if (!a_handle) {
                return;
            }
            if (s_entryDbPtr) {
                if (auto* db = static_cast<std::byte*>(*s_entryDbPtr)) {
                    reinterpret_cast<FreeModelEntryFn>(s_freeModel)(db + 0xD0, a_handle);
                }
            } else {
                void* handle = a_handle;
                reinterpret_cast<FreeModelHandleFn>(s_freeModel)(&handle);
            }
        }

        void ReleaseWarmedInteriors(const char* a_why, std::uint32_t a_onlyCell = 0)
        {
            std::vector<WarmedInterior> released;
            {
                std::lock_guard lock(s_warmMutex);
                if (a_onlyCell == 0) {
                    s_warmRead = {};
                    s_warmEmpty.clear();
                }
                for (auto it = s_warmed.begin(); it != s_warmed.end();) {
                    if (a_onlyCell == 0 || it->cellID == a_onlyCell) {
                        released.push_back(std::move(*it));
                        it = s_warmed.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            for (auto& w : released) {
                for (auto* handle : w.handles) {
                    FreeModelHandle(handle);
                }
                logger::info("InteriorWarm: released {} models of {:08X} ({})", w.handles.size(), w.cellID, a_why);
            }
        }

        void TouchWarmedInteriors(std::int64_t a_nowMs)
        {
            std::lock_guard lock(s_warmMutex);
            for (auto& w : s_warmed) {
                w.lastNearMs = a_nowMs;
            }
        }

        RE::TESObjectCELL* InteriorDestination(RE::TESObjectREFR* a_door)
        {
            const auto* teleport = a_door ? a_door->extraList.GetByType<RE::ExtraTeleport>() : nullptr;
            const auto linkedDoor = teleport && teleport->teleportData ? teleport->teleportData->linkedDoor.get() : RE::NiPointer<RE::TESObjectREFR>{};
            auto* cell = linkedDoor ? linkedDoor->GetParentCell() : nullptr;
            return cell && cell->IsInteriorCell() ? cell : nullptr;
        }

        // Frame work on the main thread. Reads the object list of the interior that was asked for and
        // files its models. Returns true while a request is still waiting.
        bool ReadInteriorModels()
        {
            WarmRead job;
            {
                std::lock_guard lock(s_warmMutex);
                job = s_warmRead;
                s_warmRead = {};
            }
            if (job.cellID == 0 || NowMs() - job.postedMs > kReadRequestMaxAgeMs || !Config::Get().prefetchInteriorModels) {
                return false;  // nothing asked, or the player has left that door
            }
            auto* a_cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(job.cellID);
            if (!a_cell || !a_cell->IsInteriorCell() || a_cell->IsAttached() || a_cell->GetRuntimeData().loadedData) {
                return false;
            }
            const auto cellID = job.cellID;
            const char* a_source = job.source;

            const auto start = std::chrono::steady_clock::now();
            s_loadCellRecords(a_cell);  // returns at once when the records are already loaded
            const auto recordsUs = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();

            std::vector<std::string> paths;
            std::size_t refs = 0;
            {
                std::unordered_set<std::string> seen;
                auto& rd = a_cell->GetRuntimeData();
                const RE::BSSpinLockGuard locker(rd.spinLock);
                for (const auto& refptr : rd.references) {
                    auto* ref = refptr.get();
                    if (!ref || ref->IsDisabled() || ref->IsDeleted() || ref->Is(RE::FormType::ActorCharacter)) {
                        continue;
                    }
                    auto* base = ref->GetBaseObject();
                    if (!base || base->Is(RE::FormType::NPC) || base->Is(RE::FormType::LeveledNPC)) {
                        continue;
                    }
                    auto* model = base->As<RE::TESModel>();
                    const char* path = model ? model->GetModel() : nullptr;
                    ++refs;
                    if (path && *path && seen.emplace(path).second) {
                        paths.emplace_back(path);
                        if (paths.size() >= kMaxModelsPerInterior) {
                            break;
                        }
                    }
                }
            }
            logger::info("InteriorWarm: {} \"{}\" {:08X}: {} models from {} objects queued ({} us reading its records, src={})",
                paths.empty() ? "nothing to warm in" : "warming", a_cell->GetFormEditorID(), cellID, paths.size(), refs, recordsUs, a_source);
            std::lock_guard lock(s_warmMutex);
            if (paths.empty()) {
                if (s_warmEmpty.size() >= 32) {
                    s_warmEmpty.erase(s_warmEmpty.begin());
                }
                s_warmEmpty.push_back(cellID);
                return false;
            }
            const bool held = std::any_of(s_warmed.begin(), s_warmed.end(), [cellID](const WarmedInterior& w) { return w.cellID == cellID; });
            if (!held && s_warmed.size() < kMaxWarmedInteriors) {
                s_warmed.push_back(WarmedInterior{ cellID, NowMs(), std::move(paths), {} });
            }
            return false;
        }

        // Frame work only. Starts or refreshes the warm-up of one interior.
        void WarmInterior(RE::TESObjectCELL* a_cell, const char* a_source)
        {
            if (!s_interiorWarmAvailable || !a_cell || !a_cell->IsInteriorCell() || !Config::Get().prefetchInteriorModels ||
                s_transitionActive.load(std::memory_order_relaxed) || a_cell->IsAttached() || a_cell->GetRuntimeData().loadedData) {
                return;
            }
            const auto nowMs = NowMs();
            const auto cellID = a_cell->GetFormID();
            std::uint32_t evict = 0;
            {
                std::lock_guard lock(s_warmMutex);
                for (auto& w : s_warmed) {
                    if (w.cellID == cellID) {
                        w.lastNearMs = nowMs;
                        return;
                    }
                }
                if (std::find(s_warmEmpty.begin(), s_warmEmpty.end(), cellID) != s_warmEmpty.end()) {
                    return;  // nothing to warm there
                }
                if (s_warmRead.cellID == cellID) {
                    s_warmRead.postedMs = nowMs;  // still wanted; the read waits for a main-thread frame
                    return;
                }
                if (s_warmed.size() >= kMaxWarmedInteriors) {
                    evict = std::min_element(s_warmed.begin(), s_warmed.end(),
                        [](const WarmedInterior& a, const WarmedInterior& b) { return a.lastNearMs < b.lastNearMs; })->cellID;
                }
            }
            if (evict != 0) {
                ReleaseWarmedInteriors("another door is nearer", evict);
            }
            std::lock_guard lock(s_warmMutex);
            s_warmRead = WarmRead{ cellID, a_source, nowMs };
            s_readsWanted.store(true, std::memory_order_relaxed);
        }

        // Frame work only, every poll: requests the next models, and releases what is no longer needed.
        void InteriorWarmTick(std::int64_t a_nowMs)
        {
            if (!s_interiorWarmAvailable) {
                return;
            }
            if (!Config::Get().prefetchInteriorModels) {
                ReleaseWarmedInteriors("switched off");
                return;
            }
            auto* player = RE::PlayerCharacter::GetSingleton();
            auto* playerCell = player ? player->GetParentCell() : nullptr;
            std::vector<std::pair<std::uint32_t, const char*>> release;
            {
                std::lock_guard lock(s_warmMutex);
                for (auto& w : s_warmed) {
                    if (playerCell && playerCell->GetFormID() == w.cellID) {
                        release.emplace_back(w.cellID, "the player is inside");  // the engine holds every model now
                    } else if (a_nowMs - w.lastNearMs > kInteriorWarmAbandonMs) {
                        release.emplace_back(w.cellID, "the player walked away");
                    } else {
                        if (w.pending.empty()) {
                            continue;
                        }
                        // The request only queues the file for the background loader, as Papyrus does.
                        const RE::BSModelDB::DBTraits::ArgsType args{};
                        const auto start = std::chrono::steady_clock::now();
                        for (std::size_t n = 0; n < kModelRequestsPerPoll && !w.pending.empty(); ++n) {
                            void* handle = nullptr;
                            s_requestModel(w.pending.back().c_str(), &handle, &args, 1);
                            w.pending.pop_back();
                            if (handle) {
                                w.handles.push_back(handle);
                            }
                        }
                        w.requestUs += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
                        if (w.pending.empty()) {
                            logger::info("InteriorWarm: {} models of {:08X} requested ({} us of frame time)", w.handles.size(), w.cellID, w.requestUs);
                        }
                    }
                }
            }
            for (const auto& [cellID, why] : release) {
                ReleaseWarmedInteriors(why, cellID);
            }
        }

        // Resolve the destination cell of a load door, or null.
        RE::TESObjectCELL* GetDoorDestinationCell(RE::TESObjectREFR* a_door)
        {
            if (!a_door) {
                return nullptr;
            }
            const auto* teleport = a_door->extraList.GetByType<RE::ExtraTeleport>();
            if (!teleport || !teleport->teleportData) {
                return nullptr;
            }
            const auto linkedDoor = teleport->teleportData->linkedDoor.get();
            if (!linkedDoor) {
                return nullptr;
            }
            return linkedDoor->GetParentCell();
        }

        // Where a gate door leads, read without touching the far world. The far door only has a parent cell
        // while its cell exists, because the engine deletes an unloaded cell whose newest record is in a
        // master file. Its persistent cell always names its world, though, and the door's own teleport
        // data gives the point the player arrives at.
        struct GateDestination
        {
            RE::TESWorldSpace* world;
            std::int16_t x;
            std::int16_t y;
        };

        RE::TESWorldSpace* WorldOfPersistentCell(const RE::TESObjectCELL* a_cell)
        {
            if (auto* world = a_cell->GetRuntimeData().worldSpace) {
                return world;
            }
            static std::unordered_map<std::uint32_t, RE::TESWorldSpace*> s_worlds;  // frame work only; worlds are never unloaded
            const auto [it, inserted] = s_worlds.try_emplace(a_cell->GetFormID(), nullptr);
            if (inserted) {
                if (auto* handler = RE::TESDataHandler::GetSingleton()) {
                    for (auto* world : handler->GetFormArray<RE::TESWorldSpace>()) {
                        if (world && world->persistentCell == a_cell) {
                            it->second = world;
                            break;
                        }
                    }
                }
            }
            return it->second;
        }

        bool ResolveGateDestination(RE::TESObjectREFR* a_door, GateDestination& a_out)
        {
            const auto* teleport = a_door ? a_door->extraList.GetByType<RE::ExtraTeleport>() : nullptr;
            if (!teleport || !teleport->teleportData) {
                return false;
            }
            const auto linkedDoor = teleport->teleportData->linkedDoor.get();
            if (!linkedDoor) {
                return false;
            }
            RE::TESWorldSpace* world = nullptr;
            if (const auto* parent = linkedDoor->GetParentCell()) {
                world = parent->IsExteriorCell() ? parent->GetRuntimeData().worldSpace : nullptr;
            } else if (const auto* saveCell = linkedDoor->GetSaveParentCell(); saveCell && !saveCell->IsInteriorCell()) {
                world = WorldOfPersistentCell(saveCell);
            }
            if (!world) {
                return false;
            }
            auto arrival = teleport->teleportData->position;
            if (arrival.x == 0.0f && arrival.y == 0.0f) {
                arrival = linkedDoor->GetPosition();
            }
            const float cellX = std::floor(arrival.x / 4096.0f);
            const float cellY = std::floor(arrival.y / 4096.0f);
            if (!(std::abs(cellX) < 32000.0f) || !(std::abs(cellY) < 32000.0f)) {
                return false;  // also rejects NaN
            }
            a_out = { world, static_cast<std::int16_t>(cellX), static_cast<std::int16_t>(cellY) };
            return true;
        }

        // Builds the destination world's portal graph, multibound maps and nodes before any cell of
        // that world loads. The engine does this in TES::SetWorldSpace, and also lazily at the end of
        // GetOrCreate3DRoot, which is too late for references that need the maps and, for a foreign
        // world, swaps the live scene's nodes from the loader thread. Running it here and restoring
        // the live nodes leaves the scene unchanged. AttachCurrentWorldIfDetached attaches the new
        // nodes when the player arrives. Reading the scene from the live nodes also verifies the
        // slot layout on every runtime: anything unexpected refuses the preload.
        bool PrepareWorldDetached(RE::TESWorldSpace* a_world)
        {
            const auto isReady = [](const RE::TESWorldSpace* a_ws) {
                return a_ws->portalGraph && a_ws->unk138 && a_ws->unk140 && a_ws->multiBoundNode && a_ws->portalSharedNode;
            };
            if (isReady(a_world)) {
                return true;
            }

            auto* current = CurrentWorld();
            auto* liveMultiBound = current ? current->multiBoundNode.get() : nullptr;
            auto* liveShared = current ? current->portalSharedNode.get() : nullptr;
            auto* scene = liveMultiBound ? liveMultiBound->parent : nullptr;
            if (!liveShared || !scene || liveShared->parent != scene) {
                logger::warn("DoorPrefetch: live world nodes not attached as expected; preload of world {:08X} refused",
                    a_world->GetFormID());
                return false;
            }
            auto& children = scene->GetChildren();
            if (children.capacity() <= 9 || children[8].get() != liveMultiBound || children[9].get() != liveShared) {
                logger::warn("DoorPrefetch: scene slots not as expected; preload of world {:08X} refused", a_world->GetFormID());
                return false;
            }

            s_createPortalGraph(a_world);
            scene->SetAt(8, liveMultiBound);
            scene->SetAt(9, liveShared);

            if (!isReady(a_world) || children[8].get() != liveMultiBound || children[9].get() != liveShared) {
                logger::warn("DoorPrefetch: world {:08X} setup incomplete; preload refused", a_world->GetFormID());
                return false;
            }
            s_sceneRoot = scene;
            logger::info("DoorPrefetch: prepared world {:08X} \"{}\" without touching the live scene",
                a_world->GetFormID(), a_world->GetFormEditorID());
            return true;
        }

        // A world whose graph already exists gets no attach from SetWorldSpace's setup call, and
        // EnterExteriorWorld only attaches when coming from an interior. Vanilla's attach happens inside
        // that setup call, and it tears the old graph down first, but held cells skip the teardown. So
        // any crossing between worlds that preloading has touched can leave the current world's nodes
        // outside the scene, whichever way the player arrived. EnterInteriorCell detaches on purpose, so
        // nothing is done in an interior.
        void AttachCurrentWorldIfDetached()
        {
            if (!s_sceneRoot || !OnWorldThread()) {
                return;
            }
            auto* tes = RE::TES::GetSingleton();
            auto* current = CurrentWorld();
            if (!tes || !current || tes->interiorCell) {
                return;
            }
            auto* multiBound = current->multiBoundNode.get();
            auto* shared = current->portalSharedNode.get();
            bool attached = false;
            if (multiBound && !multiBound->parent) {
                s_sceneRoot->SetAt(8, multiBound);
                attached = true;
            }
            if (shared && !shared->parent) {
                s_sceneRoot->SetAt(9, shared);
                attached = true;
            }
            if (attached) {
                logger::info("DoorPrefetch: attached world {:08X} on arrival", current->GetFormID());
            }
        }

        bool BlockedByDisplayTweaks(const Config& a_cfg)
        {
            return s_displayTweaksPresent && !a_cfg.prefetchIgnoreDisplayTweaks;
        }

        // Keeps a gate's cells held while the player is still near it.
        void TouchOwnedWorld(std::uint32_t a_worldID, std::int64_t a_nowMs)
        {
            if (s_ownedCount.load(std::memory_order_relaxed) == 0) {
                return;
            }
            std::lock_guard lock(s_ownedMutex);
            for (auto& [formID, owned] : s_owned) {
                if (owned.worldID == a_worldID || a_worldID == 0) {
                    owned.lastNearMs = a_nowMs;
                }
            }
        }

        // Makes the cells around a far gate known to their world, a few at a time: each one reads the
        // plugins and pauses the IO thread, so a read stops once it has taken its share of a frame. A
        // poll keeps the request and a main-thread frame does the reading. Returns true once every
        // coordinate has been tried. Coordinates with no record stay unknown, which is right, because
        // nothing is queued for them. If the batch is then cancelled the cells stay in memory unloaded,
        // as they do for the engine's other callers, and the next approach queues them.
        constexpr std::int64_t kKnownCellsBudgetUs = 4000;
        constexpr std::int64_t kKnownCellsStaleMs = 2000;
        bool s_knownCellsPending = false;

        struct KnownCellsRequest
        {
            std::uint32_t world = 0;
            std::int16_t x = 0;
            std::int16_t y = 0;
            int radius = 0;
            int next = 0;
            std::int64_t lastMs = 0;
            std::int64_t spentUs = 0;
            std::int64_t askedMs = 0;
        };
        std::mutex s_knownMutex;
        KnownCellsRequest s_known;

        // Frame work on the main thread. Reads the next cells of the request. Returns true while cells remain.
        bool ReadKnownCells()
        {
            KnownCellsRequest job;
            {
                std::lock_guard lock(s_knownMutex);
                job = s_known;
            }
            const int side = job.radius * 2 + 1;
            if (job.world == 0 || job.next >= side * side || NowMs() - job.lastMs > kKnownCellsStaleMs) {
                return false;  // nothing asked, all read, or the polls stopped asking
            }
            auto* world = RE::TESForm::LookupByID<RE::TESWorldSpace>(job.world);
            if (!world || world == CurrentWorld()) {
                return false;
            }
            int next = job.next;
            const auto start = std::chrono::steady_clock::now();
            std::int64_t spentUs = 0;
            for (; next < side * side && spentUs < kKnownCellsBudgetUs; ++next) {
                s_getOrLoadCell(world, job.x + (next % side) - job.radius, job.y + (next / side) - job.radius);
                spentUs = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
            }
            std::lock_guard lock(s_knownMutex);
            if (s_known.world == job.world && s_known.x == job.x && s_known.y == job.y && s_known.radius == job.radius &&
                s_known.next == job.next) {
                s_known.next = next;
                s_known.spentUs += spentUs;
            }
            return next < side * side;
        }

        // Frame work only.
        bool MakeCellsKnown(RE::TESWorldSpace* a_ws, std::int16_t a_x, std::int16_t a_y, int a_radius)
        {
            const auto nowMs = NowMs();
            const int side = a_radius * 2 + 1;
            std::lock_guard lock(s_knownMutex);
            if (s_known.world != a_ws->GetFormID() || s_known.x != a_x || s_known.y != a_y || s_known.radius != a_radius ||
                nowMs - s_known.lastMs > kKnownCellsStaleMs) {
                s_known = KnownCellsRequest{ a_ws->GetFormID(), a_x, a_y, a_radius };
                s_known.askedMs = nowMs;
            }
            s_known.lastMs = nowMs;
            if (s_known.next >= side * side) {
                logger::info("DoorPrefetch: {} cells of world {:08X} known around ({},{}) in {} us, {} ms after asking", a_ws->cellMap.size(),
                    s_known.world, a_x, a_y, s_known.spentUs, nowMs - s_known.askedMs);
                s_known = {};  // a later approach starts over: these cells may have been unloaded by then
                return true;
            }
            s_readsWanted.store(true, std::memory_order_relaxed);
            s_knownCellsPending = true;
            return false;
        }

        // Main thread, from its message loop.
        void RunPluginReads()
        {
            static std::atomic<bool> announced{ false };
            if (!OnEngineMainThread()) {
                return;
            }
            const std::unique_lock gate(s_frameGate, std::try_to_lock);
            if (!gate.owns_lock() || !PluginReadAllowed()) {
                return;  // frame work is busy or a load is under way: the next frame asks again
            }
            if (!announced.exchange(true, std::memory_order_relaxed)) {
                logger::info("DoorPrefetch: plugin reads run on the main thread {}", ::GetCurrentThreadId());
            }
            const bool cellsLeft = ReadKnownCells();
            const bool interiorLeft = ReadInteriorModels();
            if (!cellsLeft && !interiorLeft) {
                const std::scoped_lock lock(s_knownMutex, s_warmMutex);
                const int side = s_known.radius * 2 + 1;
                const bool cellsWaiting = s_known.world != 0 && s_known.next < side * side && NowMs() - s_known.lastMs <= kKnownCellsStaleMs;
                if (!cellsWaiting && s_warmRead.cellID == 0) {
                    s_readsWanted.store(false, std::memory_order_relaxed);  // the next request raises it again
                }
            }
        }

        // The way onto the main thread. The engine's main loop empties its message queue before every
        // frame with PeekMessage for any window, so a thread message posted here is picked up there, and
        // a WH_GETMESSAGE hook on that one thread sees it being taken out. No window is subclassed and
        // the message means nothing to anyone else.
        HHOOK s_pumpHook = nullptr;
        UINT s_pumpMessage = 0;
        std::atomic<bool> s_pumpPosted{ false };
        std::atomic<bool> s_pumpBroken{ false };
        std::int64_t s_pumpPostedMs = 0;
        int s_pumpMissed = 0;
        constexpr std::int64_t kPumpLateMs = 2000;
        constexpr int kPumpMaxMissed = 5;

        LRESULT CALLBACK PumpProc(int a_code, WPARAM a_wParam, LPARAM a_lParam)
        {
            if (a_code == HC_ACTION && a_wParam == PM_REMOVE) {
                const auto* message = reinterpret_cast<const MSG*>(a_lParam);
                if (message && message->hwnd == nullptr && s_pumpMessage != 0 && message->message == s_pumpMessage) {
                    s_pumpPosted.store(false, std::memory_order_relaxed);
                    RunPluginReads();
                }
            }
            return ::CallNextHookEx(nullptr, a_code, a_wParam, a_lParam);
        }

        // Frame work only, once per frame while a read is wanted.
        void RequestMainThreadRead()
        {
            if (s_pumpBroken.load(std::memory_order_relaxed)) {
                return;
            }
            if (!s_pumpHook) {
                const auto engineId = EngineMainThreadId();
                if (engineId == 0 || engineId != s_mainThreadId) {
                    s_pumpBroken.store(true, std::memory_order_relaxed);
                    logger::error("DoorPrefetch: the engine's main thread {} is not the thread this plugin was loaded on ({}); "
                                  "gate and interior preloading stay idle", engineId, s_mainThreadId);
                    return;
                }
                s_pumpMessage = ::RegisterWindowMessageW(L"FasterLoadscreens.PluginRead");
                s_pumpHook = s_pumpMessage ? ::SetWindowsHookExW(WH_GETMESSAGE, PumpProc, nullptr, s_mainThreadId) : nullptr;
                if (!s_pumpHook) {
                    s_pumpBroken.store(true, std::memory_order_relaxed);
                    logger::error("DoorPrefetch: no hook on the main thread's message loop (error {}); gate and interior preloading stay idle",
                        ::GetLastError());
                    return;
                }
                logger::info("DoorPrefetch: plugin reads are handed to the main thread {} through its message loop", s_mainThreadId);
            }
            const auto nowMs = NowMs();
            if (s_pumpPosted.load(std::memory_order_relaxed)) {
                if (nowMs - s_pumpPostedMs <= kPumpLateMs) {
                    return;  // one request at a time
                }
                if (++s_pumpMissed >= kPumpMaxMissed) {
                    s_pumpBroken.store(true, std::memory_order_relaxed);
                    logger::error("DoorPrefetch: the main thread never picked up {} read requests; gate and interior preloading stay idle",
                        s_pumpMissed);
                    return;
                }
            } else {
                s_pumpMissed = 0;
            }
            s_pumpPosted.store(true, std::memory_order_relaxed);
            s_pumpPostedMs = nowMs;
            if (!::PostThreadMessageW(s_mainThreadId, s_pumpMessage, 0, 0)) {
                s_pumpPosted.store(false, std::memory_order_relaxed);
            }
        }

        // Queue the arrival cells around a gate destination into our private loader. Radius 0 is the
        // destination cell alone; the default and maximum of 2 is the full uGrids window. One batch
        // at a time: coordinates are only unique within one worldspace, and with nothing of ours in
        // flight no worker is writing this world's cellMap while it is read here. The center cell
        // goes into the timing list so the log shows how long the gate destination takes to load.
        //
        // The order matters: room for the batch first, so no cell is created for a gate that cannot be
        // queued, then world setup, then the cells. Returns true when a batch was queued.
        bool PreloadExteriorGrid(RE::TESWorldSpace* a_ws, std::int16_t a_x, std::int16_t a_y, const char* a_source)
        {
            const auto& cfg = Config::Get();
            if (!s_exteriorAvailable || !a_ws || a_ws == CurrentWorld() || BlockedByDisplayTweaks(cfg) ||
                s_transitionActive.load(std::memory_order_relaxed) || LoaderTaskCount() != 0) {
                return false;
            }
            const int radius = cfg.prefetchGridRadius;

            // Queue at most once per cooldown per center. The cooldown is stamped only AFTER
            // something actually fires (below) — a zero-fire pass (everything resident/held) must not
            // start a cooldown that delays a legitimate re-queue. The re-scan cost of a no-op pass is
            // a handful of hash lookups.
            const auto centerKey = (static_cast<std::uint64_t>(a_ws->GetFormID()) << 32) |
                                   (static_cast<std::uint64_t>(static_cast<std::uint16_t>(a_x)) << 16) |
                                   static_cast<std::uint16_t>(a_y);
            const auto now = std::chrono::steady_clock::now();
            const auto cooldown = std::chrono::milliseconds(cfg.prefetchDoorCooldownMs);
            {
                std::lock_guard lock(s_seenMutex);
                const auto it = s_seen.find(centerKey);
                if (it != s_seen.end() && (now - it->second) < cooldown) {
                    return false;
                }
            }
            const auto startCooldown = [&]() {
                std::lock_guard lock(s_seenMutex);
                s_seen[centerKey] = now;
            };

            if (cfg.prefetchLogOnly) {
                logger::info("DoorPrefetch GRID #{} ext at ({},{}) r={} ws={:08X} src={} [LOGONLY]", ++s_fireSeq, a_x, a_y, radius, a_ws->GetFormID(), a_source);
                startCooldown();
                return true;
            }

            {
                std::lock_guard lock(s_ownedMutex);
                const auto side = static_cast<std::size_t>(radius * 2 + 1);
                if (s_owned.size() + side * side > kMaxOwnedCells) {
                    logger::info("DoorPrefetch: cells at ({},{}) in world {:08X} not queued, {} already held", a_x, a_y, a_ws->GetFormID(), s_owned.size());
                    startCooldown();  // earlier gates release once the player leaves them
                    return false;
                }
            }
            void* loader = GetPrivateLoader();
            if (!loader || !PrepareWorldDetached(a_ws)) {
                startCooldown();  // the refusal will not clear within a second
                return false;
            }
            if (!MakeCellsKnown(a_ws, a_x, a_y, radius)) {
                return false;  // carries on next poll
            }

            struct ColdCell
            {
                std::uint32_t formID;
                std::int32_t x, y;
            };
            std::vector<ColdCell> cold;
            {
                std::lock_guard lock(s_ownedMutex);
                for (int dy = -radius; dy <= radius; ++dy) {
                    for (int dx = -radius; dx <= radius; ++dx) {
                        const std::int32_t cx = a_x + dx;
                        const std::int32_t cy = a_y + dy;
                        const RE::CellID id(static_cast<std::int16_t>(cy), static_cast<std::int16_t>(cx));
                        const auto it = a_ws->cellMap.find(id);
                        if (it == a_ws->cellMap.end() || !it->second) {
                            continue;
                        }
                        // Cold-only: a resident cell would take QueueCellLoad's early path into the live buffer.
                        auto* c = it->second;
                        if (c->IsAttached() || c->GetRuntimeData().loadedData != nullptr || s_owned.contains(c->GetFormID())) {
                            continue;
                        }
                        cold.push_back({ c->GetFormID(), cx, cy });
                    }
                }
                if (cold.empty()) {
                    logger::info("DoorPrefetch: no cold cells at ({},{}) in world {:08X} ({} known to the world)",
                        a_x, a_y, a_ws->GetFormID(), a_ws->cellMap.size());
                    startCooldown();  // nothing can change for this center soon: do not rescan every second
                    return false;
                }
                const auto nowMs = NowMs();
                for (const auto& c : cold) {
                    s_owned.emplace(c.formID, OwnedCell{ a_ws->GetFormID(), nowMs, false });
                }
                s_ownedCount.store(static_cast<int>(s_owned.size()), std::memory_order_relaxed);
            }

            std::vector<std::uint32_t> queuedCells;
            queuedCells.reserve(cold.size());
            s_batchActive = true;
            for (const auto& c : cold) {
                s_queueCellLoad(loader, a_ws, c.x, c.y, false);
                queuedCells.push_back(c.formID);
            }
            startCooldown();  // only on an actual fire

            const auto centerIt = a_ws->cellMap.find(RE::CellID(a_y, a_x));
            const auto* center = centerIt != a_ws->cellMap.end() ? centerIt->second : nullptr;
            const auto centerID = center ? center->GetFormID() : queuedCells.front();
            logger::info("DoorPrefetch GRID #{} ext center={:08X} \"{}\" queued={} r={} ws={:08X} src={}",
                ++s_fireSeq, centerID, center ? center->GetFormEditorID() : "", cold.size(), radius, a_ws->GetFormID(), a_source);

            // Full-grid completion tracker (dedupe by center).
            if (queuedCells.size() > 1) {
                bool replaced = false;
                for (auto& g : s_pendingGrids) {
                    if (g.centerID == centerID) {
                        g.fireSeq = s_fireSeq;
                        g.firedMs = NowMs();
                        g.cells = queuedCells;
                        replaced = true;
                        break;
                    }
                }
                if (!replaced) {
                    s_pendingGrids.push_back({ centerID, s_fireSeq, NowMs(), std::move(queuedCells) });
                }
            }
            // Dedupe by cell so a cooldown re-queue of the same gate doesn't double-log DONE.
            for (auto& p : s_pendingTimings) {
                if (p.formID == centerID) {
                    p.fireSeq = s_fireSeq;
                    p.firedMs = NowMs();
                    return true;
                }
            }
            s_pendingTimings.push_back({ centerID, s_fireSeq, NowMs(), true });  // gate data-load time -> DONE line
            return true;
        }

        // Proximity gate trigger (FO4 fTeleportPreloadDistance backport, exterior-only).
        // v1 walked the whole loaded grid with TES::ForEachReferenceInRange every second and CRASHED:
        // the walk raced post-transition ref-list mutation (AV in engine code ~1s after the quiet
        // window). v2 never iterates engine containers on the hot path: the 3x3 attached cells around
        // the player are enumerated under each cell's spin lock on a cell change and at least every
        // kGateCacheRefreshMs, always after the post-load quiet window, and cross-worldspace load
        // doors are cached by value (formIDs + position). The 1 Hz tick then does pure distance math
        // against the cache. Frame work only.
        struct GateDoorEntry
        {
            std::uint32_t doorID;
            std::uint32_t destWorldID;  // 0 for a door to an interior
            std::int16_t destX;
            std::int16_t destY;
            RE::NiPoint3 pos;
            std::uint32_t interiorCellID;  // set for a door to an interior
        };
        std::vector<GateDoorEntry> s_gateDoors;
        std::uint32_t s_gateCacheCellID = 0;
        // Rebuild timestamp: refresh every few seconds even without a cell change, so doors in
        // neighbors that ATTACHED after the last build become visible (review finding: a cache built
        // during grid settle could otherwise hide a gate until the next cell-crossing).
        std::int64_t s_gateCacheBuiltMs = 0;
        constexpr std::int64_t kGateCacheRefreshMs = 5000;

        void RebuildGateDoorCache(RE::TESObjectCELL* a_playerCell, RE::TESWorldSpace* a_ws)
        {
            s_gateDoors.clear();
            const auto* coords = a_playerCell->GetCoordinates();
            auto* tes = RE::TES::GetSingleton();
            auto* grid = tes ? tes->gridCells : nullptr;
            if (!coords || !grid) {
                return;
            }
            // Walk the engine's own grid rather than this world's cellMap, which loader threads insert into.
            for (std::uint32_t gx = 0; gx < grid->length; ++gx) {
                for (std::uint32_t gy = 0; gy < grid->length; ++gy) {
                    auto* c = grid->GetCell(gx, gy);
                    if (!c || !c->IsAttached() || c->GetRuntimeData().worldSpace != a_ws) {
                        continue;  // only fully-attached cells have stable reference lists
                    }
                    const auto* cellCoords = c->GetCoordinates();
                    if (!cellCoords || std::abs(cellCoords->cellX - coords->cellX) > 1 ||
                        std::abs(cellCoords->cellY - coords->cellY) > 1) {
                        continue;
                    }
                    auto& rd = c->GetRuntimeData();
                    const RE::BSSpinLockGuard locker(rd.spinLock);
                    for (const auto& refptr : rd.references) {
                        auto* ref = refptr.get();
                        if (!ref || ref->IsDisabled() || ref->IsDeleted()) {
                            continue;
                        }
                        auto* base = ref->GetBaseObject();
                        if (!base || !base->Is(RE::FormType::Door)) {
                            continue;
                        }
                        // Read only: this list covers every door nearby, and nothing of a far world may be
                        // touched until one of them is chosen and its world is set up.
                        if (auto* interior = InteriorDestination(ref)) {
                            s_gateDoors.push_back({ ref->GetFormID(), 0, 0, 0, ref->GetPosition(), interior->GetFormID() });
                            continue;
                        }
                        GateDestination dest{};
                        if (!ResolveGateDestination(ref, dest) || dest.world == a_ws) {
                            continue;
                        }
                        s_gateDoors.push_back({ ref->GetFormID(), dest.world->GetFormID(), dest.x, dest.y, ref->GetPosition(), 0 });
                    }
                }
            }
        }

        // Inside an interior: the doors in the player's own cell that lead to other interiors.
        void RebuildInteriorDoorCache(RE::TESObjectCELL* a_playerCell)
        {
            s_gateDoors.clear();
            auto& rd = a_playerCell->GetRuntimeData();
            const RE::BSSpinLockGuard locker(rd.spinLock);
            for (const auto& refptr : rd.references) {
                auto* ref = refptr.get();
                if (!ref || ref->IsDisabled() || ref->IsDeleted()) {
                    continue;
                }
                auto* base = ref->GetBaseObject();
                if (!base || !base->Is(RE::FormType::Door)) {
                    continue;
                }
                if (auto* interior = InteriorDestination(ref); interior && interior != a_playerCell) {
                    s_gateDoors.push_back({ ref->GetFormID(), 0, 0, 0, ref->GetPosition(), interior->GetFormID() });
                }
            }
        }

        // The nearest interior door within reach is warmed once it has stayed nearest for two ticks.
        void WarmNearestInterior(const RE::NiPoint3& a_playerPos)
        {
            static std::uint32_t s_lastNearestDoor = 0;
            const GateDoorEntry* nearest = nullptr;
            float nearestDist2 = kInteriorWarmDistance * kInteriorWarmDistance;
            for (const auto& e : s_gateDoors) {
                if (e.interiorCellID == 0) {
                    continue;
                }
                const auto d = e.pos - a_playerPos;
                const float d2 = d.x * d.x + d.y * d.y + d.z * d.z;
                if (d2 <= nearestDist2) {
                    nearest = &e;
                    nearestDist2 = d2;
                }
            }
            const auto doorID = nearest ? nearest->doorID : 0;
            if (nearest && doorID == s_lastNearestDoor) {
                WarmInterior(RE::TESForm::LookupByID<RE::TESObjectCELL>(nearest->interiorCellID), "proximity");
            }
            s_lastNearestDoor = doorID;
        }

        void ProximityGateTick()
        {
            const auto& cfg = Config::Get();
            const bool gates = cfg.prefetchExteriorCells && s_exteriorAvailable && !BlockedByDisplayTweaks(cfg);
            const bool interiors = cfg.prefetchInteriorModels && s_interiorWarmAvailable;
            if (!cfg.prefetchGateProximity || (!gates && !interiors)) {
                return;
            }
            static std::int64_t s_lastProxMs = 0;
            const auto nowMs = NowMs();
            if (nowMs - s_lastProxMs < 1000 && !s_knownCellsPending) {
                return;  // ~1 Hz regardless of poll cadence, every poll while far cells are being made known
            }
            s_lastProxMs = nowMs;
            s_knownCellsPending = false;
            auto* player = RE::PlayerCharacter::GetSingleton();
            auto* playerWS = player ? player->GetWorldspace() : nullptr;
            auto* playerCell = player ? player->GetParentCell() : nullptr;
            if (interiors && playerCell && playerCell->IsInteriorCell() && playerCell->IsAttached()) {
                if (playerCell->GetFormID() != s_gateCacheCellID || nowMs - s_gateCacheBuiltMs > kGateCacheRefreshMs) {
                    s_gateCacheCellID = playerCell->GetFormID();
                    s_gateCacheBuiltMs = nowMs;
                    RebuildInteriorDoorCache(playerCell);
                }
                WarmNearestInterior(player->GetPosition());
                return;
            }
            if (!playerWS || !playerCell || playerCell->IsInteriorCell() || playerWS != CurrentWorld()) {
                s_gateDoors.clear();
                s_gateCacheCellID = 0;
                return;
            }
            if (playerCell->GetFormID() != s_gateCacheCellID ||
                nowMs - s_gateCacheBuiltMs > kGateCacheRefreshMs) {
                s_gateCacheCellID = playerCell->GetFormID();
                s_gateCacheBuiltMs = nowMs;
                const auto before = s_gateDoors.size();
                RebuildGateDoorCache(playerCell, playerWS);
                if (s_gateDoors.size() != before) {
                    const auto interiorDoors = std::count_if(s_gateDoors.begin(), s_gateDoors.end(),
                        [](const GateDoorEntry& e) { return e.interiorCellID != 0; });
                    logger::info("DoorPrefetch: {} gate door(s) and {} interior door(s) around cell {:08X}",
                        s_gateDoors.size() - interiorDoors, interiorDoors, playerCell->GetFormID());
                }
            }
            if (s_gateDoors.empty()) {
                return;
            }
            const float dist = cfg.prefetchGateDistance > 0.0f ? cfg.prefetchGateDistance : 4096.0f;
            const float dist2 = dist * dist;
            const auto ppos = player->GetPosition();
            if (interiors) {
                WarmNearestInterior(ppos);
            }
            if (!gates) {
                return;
            }
            // Every gate in range keeps what it holds, but only the nearest may start work, so a cluster
            // of doors to different worlds never touches more than one of them.
            const GateDoorEntry* nearest = nullptr;
            float nearestDist2 = dist2;
            for (const auto& e : s_gateDoors) {
                if (e.destWorldID == 0) {
                    continue;
                }
                const auto d = e.pos - ppos;
                const float d2 = d.x * d.x + d.y * d.y + d.z * d.z;
                if (d2 > dist2) {
                    continue;
                }
                TouchOwnedWorld(e.destWorldID, nowMs);
                if (d2 <= nearestDist2) {
                    nearest = &e;
                    nearestDist2 = d2;
                }
            }
            auto* destWS = nearest ? RE::TESForm::LookupByID<RE::TESWorldSpace>(nearest->destWorldID) : nullptr;
            if (destWS && destWS != playerWS && PreloadExteriorGrid(destWS, nearest->destX, nearest->destY, "proximity")) {
                logger::info("DoorPrefetch PROX door={:08X} dist={:.0f}u -> ({},{})", nearest->doorID, std::sqrt(nearestDist2), nearest->destX, nearest->destY);
            }
        }

        // Hands back or unloads the cells we own. kRoutine only releases what the engine has taken and
        // what the player walked away from. kAfterTransition also unloads everything the transition did
        // not use. kDisposeAll is for a save load, or the feature being switched off. A task that has
        // not reached the completion pump is never touched, so a cell is never unloaded mid-load.
        // Returns true while cells that should have gone remain, so the caller can retry on a later poll.
        enum class Reconcile
        {
            kRoutine,
            kAfterTransition,
            kDisposeAll
        };

        bool ReconcileOwned(Reconcile a_mode)
        {
            if (s_ownedCount.load(std::memory_order_relaxed) == 0) {
                return false;
            }
            const bool tableEmpty = LoaderTaskCount() == 0;
            auto* currentWorld = CurrentWorld();
            const auto nowMs = NowMs();
            const auto abandonMs = Config::Get().prefetchExteriorAbandonMs;

            std::vector<std::pair<std::uint32_t, OwnedCell>> snapshot;
            {
                std::lock_guard lock(s_ownedMutex);
                snapshot.assign(s_owned.begin(), s_owned.end());
            }

            bool remaining = false;
            int unloads = 0;
            for (const auto& [formID, owned] : snapshot) {
                if (!owned.held && !tableEmpty) {
                    remaining = remaining || a_mode != Reconcile::kRoutine;
                    continue;  // its task may still be running
                }
                auto* cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(formID);
                // Nothing to do for a cell that is gone, or that the engine has taken over.
                if (cell && cell->GetRuntimeData().loadedData && !cell->IsAttached() && !IsInExteriorBuffer(cell)) {
                    if (cell->GetRuntimeData().worldSpace == currentWorld) {
                        // Its worldspace is current, so the engine may already be loading it through its own
                        // loader and must own its eviction. Never unload it from here.
                        s_origAddCellToBuffer(RE::TES::GetSingleton(), cell);
                    } else {
                        const bool abandoned = abandonMs > 0 && nowMs - owned.lastNearMs > abandonMs;
                        if (a_mode == Reconcile::kRoutine && !abandoned) {
                            continue;  // still held for this gate
                        }
                        if (a_mode != Reconcile::kDisposeAll && unloads >= kMaxUnloadsPerPoll) {
                            remaining = remaining || a_mode != Reconcile::kRoutine;
                            continue;
                        }
                        ++unloads;
                        UnloadIfDetached(cell);
                    }
                }
                std::lock_guard lock(s_ownedMutex);
                if (s_owned.erase(formID) != 0) {
                    s_ownedCount.fetch_sub(1, std::memory_order_relaxed);
                }
            }
            if (unloads > 0) {
                logger::info("DoorPrefetch: unloaded {} preloaded cell(s) no longer needed ({} still owned)",
                    unloads, s_ownedCount.load(std::memory_order_relaxed));
            }
            return remaining;
        }

        // Stops our tasks before the engine's grid work starts, so the same cell can never run in two
        // loaders at once. Runs inline in the event, because holding the caller up is its whole purpose:
        // the engine carries on as soon as the event returns. Unstarted tasks are cancelled, then we wait
        // for started ones to finish their Run, bounded so that a starved IO thread cannot turn this into
        // a hang. The engine's flush then does what it does to its own loader on the same event: anything
        // not yet through the completion pump is cancelled and unloaded, and the table is emptied.
        void RunTransitionBarrier(const char* a_why)
        {
            if (LoaderTaskCount() == 0) {
                return;
            }
            const auto queued = LoaderTaskCount();
            s_tryCancel(s_privateLoader);
            const auto waitStart = NowMs();
            while (!AllTasksAtLeast(2) && NowMs() - waitStart < kBarrierWaitMs) {
                ::Sleep(1);
            }
            if (AllTasksAtLeast(2)) {
                s_flushLoader(s_privateLoader);
                logger::info("DoorPrefetch: barrier ({}): {} unfinished task(s) stopped in {} ms", a_why, queued, NowMs() - waitStart);
            } else {
                // Nothing safe to flush yet. The poll clears the table once these finish.
                logger::warn("DoorPrefetch: barrier ({}): tasks still running after {} ms; continuing", a_why, kBarrierWaitMs);
            }
        }

        void BeginTransition(const char* a_why)
        {
            s_transitionActive.store(true, std::memory_order_relaxed);
            s_transitionSinceMs.store(NowMs(), std::memory_order_relaxed);
            if (OnWorldThread()) {
                RunTransitionBarrier(a_why);
            } else {
                // A menu event can arrive on the UI job. The flush must not race the completion pump.
                s_pendingBarrier.store(a_why, std::memory_order_relaxed);
            }
        }

        void EndTransition()
        {
            s_transitionActive.store(false, std::memory_order_relaxed);
            s_needReconcile.store(true, std::memory_order_relaxed);
        }

        // The engine's own TES sink drains its loader on this same event, before the grid changes.
        class PositionPlayerSink final : public RE::BSTEventSink<RE::PositionPlayerEvent>
        {
        public:
            RE::BSEventNotifyControl ProcessEvent(const RE::PositionPlayerEvent* a_event,
                RE::BSTEventSource<RE::PositionPlayerEvent>*) override
            {
                if (a_event) {
                    switch (a_event->type.get()) {
                    case RE::PositionPlayerEvent::EVENT_TYPE::kPre:
                        BeginTransition("teleport");
                        break;
                    case RE::PositionPlayerEvent::EVENT_TYPE::kFinish:
                        AttachCurrentWorldIfDetached();
                        ReleaseHeldEvents();
                        EndTransition();
                        break;
                    default:
                        AttachCurrentWorldIfDetached();
                        break;
                    }
                }
                return RE::BSEventNotifyControl::kContinue;
            }
        };
        PositionPlayerSink s_positionPlayerSink;
        bool s_positionSinkRegistered = false;

        bool EnsurePositionSink()
        {
            if (!s_positionSinkRegistered) {
                if (auto* player = RE::PlayerCharacter::GetSingleton()) {
                    player->AsPositionPlayerEventSource()->AddEventSink(&s_positionPlayerSink);
                    s_positionSinkRegistered = true;
                }
            }
            return s_positionSinkRegistered;
        }

        // Queue an exterior gate destination if the targeted refr is a cross-worldspace load door.
        // Interior destinations are deliberately ignored: both custom QueuePreload variants and the
        // native linked-interior setting reproduce a post-transition render-list cycle.
        void TryPreloadFromRef(RE::TESObjectREFR* a_refr, const char* a_source)
        {
            const auto& cfg = Config::Get();
            if (auto* interior = InteriorDestination(a_refr)) {
                if (cfg.prefetchInteriorModels && DwellSatisfied(a_refr->GetFormID(), cfg.prefetchInteriorDwellPolls)) {
                    WarmInterior(interior, a_source);
                }
                return;
            }
            GateDestination dest{};
            if (!ResolveGateDestination(a_refr, dest)) {
                return;
            }
            if (!cfg.prefetchExteriorCells || BlockedByDisplayTweaks(cfg)) {
                return;
            }
            auto* player = RE::PlayerCharacter::GetSingleton();
            auto* playerWS = player ? player->GetWorldspace() : nullptr;
            // Require a KNOWN, DIFFERENT player worldspace, and no interior: the previous exterior
            // grid is still resident there and the destination may be that very worldspace.
            if (!playerWS || dest.world == playerWS || playerWS != CurrentWorld()) {
                return;
            }
            TouchOwnedWorld(dest.world->GetFormID(), NowMs());
            // The proximity tick already ran this poll: let the gate it is working on finish first.
            if ((cfg.prefetchGateProximity && s_knownCellsPending) || !DwellSatisfied(a_refr->GetFormID(), cfg.prefetchInteriorDwellPolls)) {
                return;
            }
            PreloadExteriorGrid(dest.world, dest.x, dest.y, a_source);
        }

        // The game's activation pick ray length (fActivatePickLength), cached; default 180.0 if unreadable.
        float ActivatePickLength()
        {
            static float cached = 0.0f;
            if (cached > 0.0f) {
                return cached;
            }
            if (auto* col = RE::INISettingCollection::GetSingleton()) {
                if (auto* s = col->GetSetting("fActivatePickLength:Interface")) {
                    cached = s->GetFloat();
                }
            }
            if (cached <= 0.0f) {
                cached = 180.0f;
            }
            return cached;
        }

        // Extended door detection (preload-only): an independent camera pick at fActivatePickLength * mult that never writes CrosshairPickData, so activation reach is unchanged.
        void TryExtendedDoorPick()
        {
            if (!Config::Get().prefetchExtendedRay) {
                return;
            }
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) {
                return;
            }
            auto* cell = player->GetParentCell();
            if (!cell) {
                return;
            }
            auto* world = cell->GetbhkWorld();
            if (!world) {
                return;
            }
            auto* cam = RE::PlayerCamera::GetSingleton();
            if (!cam || !cam->cameraRoot) {
                return;
            }
            const auto& xf = cam->cameraRoot->world;
            const RE::NiPoint3 origin = xf.translate;
            // Engine derives the crosshair forward from the camera node's world-rotation Y column.
            RE::NiPoint3 fwd{ xf.rotate.entry[0][1], xf.rotate.entry[1][1], xf.rotate.entry[2][1] };
            const float mag = std::sqrt(fwd.x * fwd.x + fwd.y * fwd.y + fwd.z * fwd.z);
            if (mag < 1.0e-4f) {
                return;
            }
            fwd *= (1.0f / mag);

            const float dist = ActivatePickLength() * Config::Get().prefetchRangeMult;
            const float scale = RE::bhkWorld::GetWorldScale();
            const RE::NiPoint3 end = origin + fwd * dist;

            RE::bhkPickData pick;
            pick.rayInput.from = RE::hkVector4(origin.x * scale, origin.y * scale, origin.z * scale, 0.0f);
            pick.rayInput.to = RE::hkVector4(end.x * scale, end.y * scale, end.z * scale, 0.0f);
            player->GetCollisionFilterInfo(pick.rayInput.filterInfo);  // ignore the player's own body

            world->PickObject(pick);
            if (!pick.rayOutput.HasHit() || !pick.rayOutput.rootCollidable) {
                return;
            }
            if (auto* refr = RE::TESHavokUtilities::FindCollidableRef(*pick.rayOutput.rootCollidable)) {
                TryPreloadFromRef(refr, "extray");  // reuses the load-door / cooldown gating
            }
        }

        // Distance gate for the crosshair door preload: fPrefetchDoorMaxDistance=0 fires wherever the crosshair reaches, >0 only once the player is within that many units.
        bool WithinPrefetchDistance(RE::TESObjectREFR* a_refr)
        {
            const float maxDist = Config::Get().prefetchDoorMaxDistance;
            if (maxDist <= 0.0f || !a_refr) {
                return true;
            }
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) {
                return true;
            }
            const auto d = a_refr->GetPosition() - player->GetPosition();
            return (d.x * d.x + d.y * d.y + d.z * d.z) <= maxDist * maxDist;  // squared compare, no sqrt
        }

        // Runs in frame work; checks the crosshair targets so an aimed-at gate triggers the preload.
        void PollInFrame()
        {
            // The Job_IO step stops while a menu holds the game, and a held gate's abandon clock only
            // counts time the player could actually have walked away.
            const auto pollNowMs = NowMs();
            if (pollNowMs - s_lastPollMs > std::max<std::int64_t>(2000, 4 * Config::Get().prefetchPollMs)) {
                TouchOwnedWorld(0, pollNowMs);
                TouchWarmedInteriors(pollNowMs);
            }
            s_lastPollMs = pollNowMs;
            auto* ui = RE::UI::GetSingleton();
            // The authoritative check: a long load must never resume polling because a watchdog expired.
            if (ui && ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) {
                DoorPrefetchHook::RearmLoadSuppression();
                return;
            }
            const auto& cfg = Config::Get();
            if (cfg.benchmarkMode == 0) {
                ReconcileOwned(Reconcile::kDisposeAll);
                ReleaseWarmedInteriors("baseline mode");
                return;
            }
            // Re-check suppression HERE (not only on the poller thread): a poll requested just before
            // a load begins would otherwise run mid-transition and fire a preload into it.
            if (PrefetchSuppressed()) {
                return;
            }
            ProbeTick();  // diagnostic engine door-list dump (self-gated on bDebugEngineDoorProbe)
            CheckPreloadTimings();  // log fired-preload completion times (~100ms resolution)
            CheckGridTimings();     // log full-grid warm completion (all queued cells loaded)
            {
                std::lock_guard lock(s_seenMutex);
                if (s_seen.size() > 32) {
                    const auto cutoff = std::chrono::steady_clock::now() - std::chrono::seconds(60);
                    for (auto it = s_seen.begin(); it != s_seen.end();) {
                        it = (it->second < cutoff) ? s_seen.erase(it) : std::next(it);
                    }
                }
            }
            if (s_transitionActive.load(std::memory_order_relaxed) &&
                NowMs() - s_transitionSinceMs.load(std::memory_order_relaxed) > kTransitionWatchdogMs) {
                logger::warn("DoorPrefetch: no teleport finish event seen in {}s; resuming", kTransitionWatchdogMs / 1000);
                EndTransition();
            }
            if (s_transitionActive.load(std::memory_order_relaxed)) {
                return;
            }
            AttachCurrentWorldIfDetached();
            ReleaseHeldEvents();
            // A task cancelled between a worker picking it up and its Run starting never reaches the
            // completion pump, so nothing else would ever remove its entry.
            if (LoaderTaskCount() != 0 && AllTasksAtLeast(5)) {
                s_flushLoader(s_privateLoader);
            }
            if (s_disposeOnFinish.load(std::memory_order_relaxed) && LoaderTaskCount() == 0) {
                s_disposeOnFinish.store(false, std::memory_order_relaxed);
            }
            if (s_needReconcile.load(std::memory_order_relaxed)) {
                if (!ReconcileOwned(Reconcile::kAfterTransition)) {
                    s_needReconcile.store(false, std::memory_order_relaxed);
                }
                return;  // queue nothing until the last transition is settled, or the new batch would be swept up in it
            }
            if (s_batchActive && LoaderTaskCount() == 0) {
                s_batchActive = false;
                std::size_t held = 0;
                {
                    std::lock_guard lock(s_ownedMutex);
                    for (const auto& [formID, owned] : s_owned) {
                        held += owned.held ? 1 : 0;
                    }
                }
                logger::info("DoorPrefetch BATCH-DONE: {} cell(s) held out of the live buffer", held);
            }

            if (ui && ui->GameIsPaused()) {
                // A menu is up: a quit or load could follow, so queue nothing.
                TouchOwnedWorld(0, NowMs());
                TouchWarmedInteriors(NowMs());
                return;
            }
            InteriorWarmTick(NowMs());
            const bool gatesOn = cfg.prefetchExteriorCells && !BlockedByDisplayTweaks(cfg);
            if (!gatesOn) {
                ReconcileOwned(Reconcile::kDisposeAll);
                if (!(cfg.prefetchInteriorModels && s_interiorWarmAvailable)) {
                    return;
                }
            } else {
                ReconcileOwned(Reconcile::kRoutine);
            }
            if (!EnsurePositionSink()) {
                return;
            }
            ProximityGateTick();    // FO4-style no-aim gate preload (self-gated on bPrefetchGateProximity)

            ++s_pollTick;
            auto* pick = RE::CrosshairPickData::GetSingleton();
            if (!pick) {
                return;
            }
            const RE::ObjectRefHandle base[] = {
                pick->target[0], pick->target[1], pick->target[2]
            };
            for (const auto& h : base) {
                if (auto refr = h.get()) {
                    if (WithinPrefetchDistance(refr.get())) {
                        TryPreloadFromRef(refr.get(), "crosshair");
                    }
                }
            }

            // Extended-range detection beyond the crosshair pick (preload-only).
            TryExtendedDoorPick();

            // Bound the dwell map: drop cells not seen this or last poll.
            if (s_dwell.size() > 16) {
                for (auto it = s_dwell.begin(); it != s_dwell.end();) {
                    if (it->second.lastTick + 1 < s_pollTick) {
                        it = s_dwell.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
        }

        // Runs what other threads asked for, then a poll if one is due, straight after the engine's completions.
        void RunFrameWork()
        {
            static std::atomic<bool> announced{ false };
            if (!announced.exchange(true, std::memory_order_relaxed)) {
                logger::info("DoorPrefetch: frame work runs after the engine's IO completions on thread {} (main thread {}, engine main thread {})",
                    ::GetCurrentThreadId(), s_mainThreadId, EngineMainThreadId());
            }
            {
                const std::lock_guard gate(s_frameGate);  // no main-thread plugin read while this runs
                if (const char* why = s_pendingBarrier.exchange(nullptr, std::memory_order_relaxed)) {
                    RunTransitionBarrier(why);
                }
                if (s_disposeRequested.exchange(false, std::memory_order_relaxed)) {
                    ReconcileOwned(Reconcile::kDisposeAll);
                }
                if (s_pollQueued.exchange(false, std::memory_order_relaxed)) {
                    PollInFrame();
                }
            }
            if (s_readsWanted.load(std::memory_order_relaxed)) {
                RequestMainThreadRead();
            }
        }

        std::uint64_t HookedProcessCompletions(void* a_io)
        {
            const auto caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
            const auto result = s_origProcessCompletions(a_io);
            // Every other caller is a flush nested inside engine work, which must finish first.
            if (caller == s_frameCompletionsReturn) {
                t_inFrameWork = true;
                RunFrameWork();
                t_inFrameWork = false;
            }
            return result;
        }

        bool PreloadWanted(const Config& a_cfg) noexcept
        {
            return a_cfg.benchmarkMode != 0 &&
                   (a_cfg.debugEngineDoorProbe || a_cfg.prefetchExteriorCells || a_cfg.prefetchInteriorModels);
        }

        // Main thread only. Installs the four preload hooks in one atomic MinHook batch the first time
        // a preload is switched on AND the player has actually entered a loaded game world (never during
        // startup, never on the Main Menu, and never from the background poller thread).
        bool EnsurePreloadHooksOnMainThread()
        {
            if (s_hooksInstalled.load(std::memory_order_acquire)) {
                return true;
            }
            if (s_hooksFailed.load(std::memory_order_relaxed) || !s_exteriorAvailable) {
                return false;
            }
            if (::GetCurrentThreadId() != s_mainThreadId || !s_worldEntered.load(std::memory_order_acquire)) {
                return false;
            }
            const Config cfg = Config::Get().Snapshot();
            if (!PreloadWanted(cfg)) {
                return false;
            }
            auto* ui = RE::UI::GetSingleton();
            if (ui && (ui->IsMenuOpen(RE::MainMenu::MENU_NAME) || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME))) {
                return false;
            }
            const auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player || !player->GetParentCell()) {
                return false;
            }
            const TargetValidation::HookSpec batch[] = {
                { s_hookAddCellToBuffer, reinterpret_cast<void*>(&HookedAddCellToBuffer),
                    reinterpret_cast<void**>(&s_origAddCellToBuffer), "DoorPrefetch AddCellToBuffer" },
                { s_hookObjectLoaded, reinterpret_cast<void*>(&HookedSendObjectLoaded),
                    reinterpret_cast<void**>(&s_origSendObjectLoaded), "DoorPrefetch object load event" },
                { s_hookCellLoaded, reinterpret_cast<void*>(&HookedSendCellLoaded),
                    reinterpret_cast<void**>(&s_origSendCellLoaded), "DoorPrefetch cell load event" },
                { s_hookCompletions, reinterpret_cast<void*>(&HookedProcessCompletions),
                    reinterpret_cast<void**>(&s_origProcessCompletions), "DoorPrefetch IO completions" },
            };
            if (!TargetValidation::InstallHookBatch(batch)) {
                s_hooksFailed.store(true, std::memory_order_relaxed);
                logger::warn("DoorPrefetch: a preload hook could not be installed; gate and interior preloading stay idle");
                return false;
            }
            s_hooksInstalled.store(true, std::memory_order_release);
            logger::info("DoorPrefetch: preload hooks installed on main thread after entering the world");
            return true;
        }

        // ~10 Hz cadence thread; only raises flags, all engine access and hook installation happen on engine threads.
        void PollerThread()
        {
            std::unique_lock wakeLock(s_pollWakeMutex);
            auto observedGeneration = s_configGeneration.load(std::memory_order_relaxed);
            while (s_running.load(std::memory_order_relaxed)) {
                Config cfg = Config::Get().Snapshot();
                if (!s_worldEntered.load(std::memory_order_acquire) || !PreloadWanted(cfg)) {
                    // Going idle while we still own cells (prefetch toggled off in the MCM): release
                    // them now, because parked, no poll would ever run the disposal.
                    if (s_ownedCount.load(std::memory_order_relaxed) != 0) {
                        s_disposeRequested.store(true, std::memory_order_relaxed);
                    }
                    // Bounded idle wait (1s): pairs with the lock-free NotifyConfigChanged — even a
                    // missed notify is only ever one second of latency, and the main thread can
                    // never block on this thread's mutex hold.
                    s_pollWake.wait_for(wakeLock, std::chrono::seconds(1), [&] {
                        return !s_running.load(std::memory_order_relaxed) ||
                               s_configGeneration.load(std::memory_order_relaxed) != observedGeneration;
                    });
                    observedGeneration = s_configGeneration.load(std::memory_order_relaxed);
                    continue;
                }

                const auto interval = std::chrono::milliseconds(cfg.prefetchPollMs > 0 ? cfg.prefetchPollMs : 100);
                const bool configChanged = s_pollWake.wait_for(wakeLock, interval, [&] {
                    return !s_running.load(std::memory_order_relaxed) ||
                           s_configGeneration.load(std::memory_order_relaxed) != observedGeneration;
                });
                if (!s_running.load(std::memory_order_relaxed)) {
                    break;
                }
                if (configChanged) {
                    observedGeneration = s_configGeneration.load(std::memory_order_relaxed);
                    continue;
                }

                // Recheck after the wait so a just-closed MCM cannot leave one stale poll queued.
                cfg = Config::Get().Snapshot();
                if (!s_worldEntered.load(std::memory_order_acquire) || !PreloadWanted(cfg)) {
                    continue;
                }
                // Paused during a load and for the post-load quiet window after it (the poll re-checks too).
                if (PrefetchSuppressed()) {
                    continue;
                }
                if (!s_hooksInstalled.load(std::memory_order_acquire)) {
                    continue;  // hooks are installed only on the main thread
                }
                // A flag, so a stalled game cannot build a backlog of polls.
                s_pollQueued.store(true, std::memory_order_relaxed);
                observedGeneration = s_configGeneration.load(std::memory_order_relaxed);
            }
        }
    }

    void DoorPrefetchHook::SetMainThread()
    {
        s_mainThreadId = ::GetCurrentThreadId();
    }

    bool DoorPrefetchHook::Install()
    {
        // Interior QueuePreload is intentionally neither resolved nor called. Resolve the independent
        // exterior/diagnostic backends, each of which remains version-gated and fails closed.
        s_exteriorAvailable = ResolveExteriorLoader();
        ResolveDoorProbe();
        s_interiorWarmAvailable = ResolveInteriorWarm();
        if (!s_exteriorAvailable && !s_probeDoorMgrGlobal && !s_interiorWarmAvailable) {
            logger::info("DoorPrefetch: no compatible exterior/probe backend — poller not installed");
            return false;
        }
        const auto& cfg = Config::Get();
        s_displayTweaksPresent = ::GetModuleHandleW(L"SSEDisplayTweaks.dll") != nullptr;
        if (s_displayTweaksPresent && cfg.prefetchExteriorCells) {
            if (cfg.prefetchIgnoreDisplayTweaks) {
                logger::info("DoorPrefetch: SSE Display Tweaks detected; exterior preload stays on (bPrefetchIgnoreDisplayTweaks=1)");
            } else {
                logger::info("DoorPrefetch: SSE Display Tweaks detected; exterior preload off because the combination can hang "
                             "exterior loads (set bPrefetchIgnoreDisplayTweaks=1 to override)");
            }
        }
        {
            std::lock_guard stateLock(s_pfMutex);
            s_inLoadSinceMs = NowMs();
            s_pfState = PfState::InLoad;
        }
        s_running.store(true, std::memory_order_relaxed);
        std::thread(PollerThread).detach();
        logger::info("DoorPrefetch: ready (exterior gate backend={}; gates={} interior models={}); hooks stay uninstalled until a preload is on and a game is loaded",
            s_exteriorAvailable, cfg.prefetchExteriorCells, cfg.prefetchInteriorModels);
        return true;
    }

    void DoorPrefetchHook::NotifyConfigChanged()
    {
        EnsurePreloadHooksOnMainThread();
        // Deliberately LOCK-FREE: this runs on the main thread (MCM/Journal close) and must never
        // be able to block on the poller, however briefly. The missed-wakeup case (predicate read
        // old generation, then blocked after the notify) is closed by the poller's idle wait being
        // BOUNDED (1s) instead of indefinite — worst case a toggle lands one second late.
        s_configGeneration.fetch_add(1, std::memory_order_relaxed);
        s_pollWake.notify_one();
    }

    void DoorPrefetchHook::NotifyLoadStart()
    {
        // Enter InLoad: suppress prefetch for the whole load. A watchdog in PrefetchSuppressed() self-heals
        // if the matching CLOSE is ever missed, so a dropped menu event can't wedge prefetch off for good.
        RearmLoadSuppression();
        BeginTransition("loading screen");
    }

    void DoorPrefetchHook::RearmLoadSuppression()
    {
        std::lock_guard stateLock(s_pfMutex);
        s_inLoadSinceMs = NowMs();
        s_pfState = PfState::InLoad;
    }

    void DoorPrefetchHook::NotifyLoadComplete()
    {
        // Enter Quiet: hold prefetch off for a short window past the load so it never lands cell-load work on the stutter-prone first seconds.
        {
            std::lock_guard stateLock(s_pfMutex);
            s_quietUntilMs = NowMs() + kPostLoadQuietMs;
            s_pfState = PfState::Quiet;
        }
        AttachCurrentWorldIfDetached();
        ReleaseHeldEvents();
        EndTransition();
        EnsurePreloadHooksOnMainThread();
    }

    void DoorPrefetchHook::NotifyWorldEntered()
    {
        s_worldEntered.store(true, std::memory_order_release);
        EnsurePreloadHooksOnMainThread();
        s_configGeneration.fetch_add(1, std::memory_order_relaxed);
        s_pollWake.notify_one();
    }

    void DoorPrefetchHook::NotifyPreLoadGame()
    {
        // A save load resets the world, and nothing else would ever unload a cell that is not in the
        // engine's buffers. SKSE sends this before the load starts. If the barrier could not settle,
        // the guard unloads anything still finishing as soon as its completion runs.
        s_disposeOnFinish.store(true, std::memory_order_relaxed);
        BeginTransition("save load");
        ReleaseWarmedInteriors("save load");
        {
            std::lock_guard lock(s_knownMutex);
            s_known = {};
        }
        {
            // The load resets every script: nothing kept back for the old world may reach the new one.
            std::lock_guard lock(s_heldEventsMutex);
            s_heldObjectEvents.clear();
            s_heldCellEvents.clear();
            s_heldEventCount.store(0, std::memory_order_relaxed);
        }
        if (OnWorldThread()) {
            ReconcileOwned(Reconcile::kDisposeAll);
        } else {
            s_disposeRequested.store(true, std::memory_order_relaxed);
        }
    }
}
