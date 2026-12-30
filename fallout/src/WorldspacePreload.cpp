#include "PCH.h"
#include "WorldspacePreload.h"
#include "WorldspacePreloadState.h"
#include "DoorPrefetch.h"

#include <MinHook.h>
#include <array>
#include <cstring>
#include <mutex>
#include <span>

namespace VRLoadingScreens::WorldspacePreload
{
    namespace
    {
        using World = RE::TESWorldSpace;
        using Graph = RE::NiRefObject;
        using CreateGraph = Graph* (*)(World*);
        using ClearWorld = void (*)(World*);
        // AE passes an additional reset context in RDX. OG/VR ignore RDX.
        using ResetGame = void (*)(void*, void*);
        using SetSceneChild = void (*)(RE::NiNode*, std::uint32_t, RE::NiNode*);

        struct FunctionContract
        {
            std::uintptr_t rva;
            std::size_t size;
            std::uint64_t hash;
            // Direct calls other plugins may repoint without changing the
            // function (offsets of their E8 opcodes), and the hash with every
            // one of those rel32 displacements zeroed. Empty: strict only.
            std::span<const std::uint16_t> redirectableCalls{};
            std::uint64_t callMaskedHash = 0;
        };
        struct RuntimeContract
        {
            REL::Version version;
            bool vr;
            FunctionContract create, select, clear, destroy, reset;
            std::uintptr_t selectionCall, multiboundCall, sharedCall, sceneRoot;
            std::size_t setAtSlot;
        };

        // Main::PerformGameReset is only MinHooked at its entry, so a body whose
        // direct calls were repointed is still the right function. Buffout 4's
        // FixToggleScriptsCommand does exactly that, write_call'ing the
        // GameVM::EndSaveLoad call (OG +0x32F, VR +0x347, AE +0x310). These
        // are every E8 call in each body (Combined Ghidra bytes, capstone).
        constexpr std::uint16_t kResetCallsOG[] = {
            0x24, 0x30, 0x46, 0x5D, 0x69, 0x75, 0x7A, 0x86, 0xA7, 0xB7,
            0xC5, 0xE4, 0xF0, 0xFC, 0x11A, 0x15F, 0x1A4, 0x1B0, 0x1E0, 0x1F1,
            0x1FD, 0x209, 0x256, 0x25F, 0x266, 0x274, 0x29B, 0x2A7, 0x2B3, 0x2BF,
            0x2CB, 0x2E1, 0x2ED, 0x32F, 0x33B, 0x351, 0x364, 0x369, 0x379, 0x37E,
            0x386, 0x38E, 0x398, 0x39D, 0x3A8, 0x3AF, 0x3BB, 0x3C0, 0x3CC, 0x3D1,
            0x3FB, 0x402, 0x41D, 0x439, 0x44B, 0x47D, 0x493, 0x4A6, 0x4CD, 0x4E5,
            0x4FF, 0x50B, 0x517, 0x51C, 0x521, 0x526, 0x52B, 0x543, 0x54D, 0x55E,
            0x563, 0x568, 0x57D, 0x589, 0x58E, 0x596, 0x59B, 0x5A9, 0x5B0, 0x5B5,
            0x5BA, 0x5F0, 0x5F5, 0x602, 0x60F, 0x625, 0x631, 0x65A, 0x678, 0x697,
            0x6A3, 0x6AF, 0x6B7,
        };
        constexpr std::uint16_t kResetCallsVR[] = {
            0x24, 0x30, 0x46, 0x5D, 0x69, 0x75, 0x7A, 0x86, 0x92, 0x9E,
            0xBF, 0xCF, 0xDD, 0xFC, 0x108, 0x114, 0x132, 0x177, 0x1BC, 0x1C8,
            0x1F8, 0x209, 0x215, 0x221, 0x26E, 0x277, 0x27E, 0x28C, 0x2B3, 0x2BF,
            0x2CB, 0x2D7, 0x2E3, 0x2F9, 0x305, 0x347, 0x353, 0x369, 0x37C, 0x381,
            0x391, 0x396, 0x39E, 0x3A6, 0x3B0, 0x3B5, 0x3C0, 0x3C7, 0x3D3, 0x3D8,
            0x3E4, 0x3E9, 0x413, 0x41A, 0x435, 0x451, 0x463, 0x495, 0x4AB, 0x4BE,
            0x4E5, 0x4FD, 0x517, 0x523, 0x52F, 0x534, 0x539, 0x53E, 0x543, 0x55B,
            0x565, 0x576, 0x587, 0x58C, 0x591, 0x5A6, 0x5B2, 0x5B7, 0x5BF, 0x5C4,
            0x5D2, 0x5D9, 0x5DE, 0x5E3, 0x619, 0x61E, 0x62B, 0x638, 0x64E, 0x65A,
            0x683, 0x6A1, 0x6C0, 0x6CC, 0x6D8, 0x6E0,
        };
        constexpr std::uint16_t kResetCallsNG[] = {
            0x28, 0x34, 0x4A, 0x61, 0x6D, 0x79, 0x7E, 0x8A, 0xAB, 0xBB,
            0xC9, 0xCE, 0xD6, 0xF4, 0x139, 0x17E, 0x18A, 0x1BA, 0x1CB, 0x1D7,
            0x1E3, 0x22E, 0x235, 0x23C, 0x24A, 0x264, 0x276, 0x282, 0x28E, 0x29A,
            0x2A6, 0x2BC, 0x2C8, 0x310,
        };

        // Combined decompilation + complete, contiguous machine-code contracts.
        // See docs/ISSUE_2_INVESTIGATION_2026-09-26.md. Only the two scene SetAt
        // calls are suppressed during preparation; all constructors, map
        // sentinels, allocator choices and ownership transfers remain native.
        const std::array kContracts{
            RuntimeContract{
                { 1, 10, 163, 0 }, false,
                { 0x4949D0, 875, 0xD4D998F6D8DACBFFULL },
                { 0xF7A90, 683, 0x94B9ADE868DCEF96ULL },
                { 0x490910, 367, 0x1708135A9B851480ULL }, {},
                { 0xD3B800, 1756, 0x8E40DEFB72526097ULL, kResetCallsOG, 0x8AFD4663D12C6192ULL },
                0xF7ADA, 0x494C20, 0x494CDE, 0x6721B70, 0x208 / 8 },
            RuntimeContract{
                { 1, 2, 72, 0 }, true,
                { 0x47DB10, 875, 0x0BFC591F500CDF96ULL },
                { 0xF7B30, 671, 0x9B117BC8D9C0D774ULL },
                { 0x479A50, 367, 0x3A12862DF55F37C6ULL }, {},
                { 0xD86670, 1797, 0xD765A25222B51B44ULL, kResetCallsVR, 0x5CD584442FFC2C66ULL },
                0xF7B7A, 0x47DD60, 0x47DE1E, 0x6879520, 0x220 / 8 },
            RuntimeContract{
                { 1, 11, 221, 0 }, false,
                { 0x575580, 908, 0x044BA10680E7BFA5ULL },
                { 0x2D0110, 683, 0xF58D3EC83E67B28DULL },
                { 0x571230, 310, 0x1FF16CFAAB48EF30ULL },
                { 0x570AB0, 1525, 0xEECBD68A7867C32DULL },
                { 0xC36850, 827, 0xE71FF0F16548804EULL, kResetCallsNG, 0x084EFB694F5FCB48ULL },
                0x2D015A, 0x5757E4, 0x5758A9, 0x3E47620, 0x208 / 8 },
            RuntimeContract{
                { 1, 11, 240, 0 }, false,
                { 0x5758A0, 908, 0xDB1CE5C909B2C121ULL },
                { 0x2D0430, 683, 0xCA5804950FF7CC06ULL },
                { 0x571550, 310, 0x4C8E8931FCC1336CULL },
                { 0x570DD0, 1525, 0x6342CC239ABF9931ULL },
                { 0xC36BE0, 827, 0xF1798F62B90BB4FAULL, kResetCallsNG, 0xA39F31E2F4CEC6F4ULL },
                0x2D047A, 0x575B04, 0x575BC9, 0x3E5DF60, 0x208 / 8 }
        };

        static_assert(offsetof(World, portalGraph) == 0x160);
        static_assert(offsetof(World, multiboundRefMap) == 0x168);
        static_assert(offsetof(World, refMultiboundMap) == 0x170);
        static_assert(offsetof(World, multiboundNode) == 0x178);
        static_assert(offsetof(World, portalSharedNode) == 0x180);

        std::recursive_mutex s_mutex;
        Policy::PreparedWorldspaces<World, Graph> s_worlds;
        // The door poller retries at ~8 Hz; a failed world waits this long.
        constexpr std::uint64_t kPrepareFailureBackoffMs = 10000;
        Policy::PreparationBackoff<World> s_prepareBackoff;
        std::atomic<bool> s_installed{};
        CreateGraph s_create{};
        ClearWorld s_clear{}, s_destroy{};
        ResetGame s_reset{};
        std::atomic<bool> s_resetting{};
        RE::NiNode** s_sceneRoot{};
        std::size_t s_setAtSlot{};
        thread_local bool s_detachedInitialization{};
        // Keep installed executable thunks alive for the entire process.
        F4SE::Trampoline* s_trampoline{};

        enum class ContractMatch
        {
            kMismatch,
            kExact,
            kRedirectedCalls
        };

        ContractMatch MatchFunctionResult(std::uintptr_t a_base, const FunctionContract& a_contract) noexcept
        {
            if (!a_contract.rva || !a_contract.size) {
                return ContractMatch::kMismatch;
            }
            __try {
                const auto* bytes = reinterpret_cast<const std::uint8_t*>(a_base + a_contract.rva);
                std::uint64_t hash = 14695981039346656037ULL;
                for (std::size_t i = 0; i < a_contract.size; ++i) {
                    hash = (hash ^ bytes[i]) * 1099511628211ULL;
                }
                if (hash == a_contract.hash) {
                    return ContractMatch::kExact;
                }
                if (a_contract.redirectableCalls.empty()) {
                    return ContractMatch::kMismatch;
                }
                // Same bytes, except that each listed call must still be a
                // direct call and its rel32 target is not compared.
                std::size_t nextCall = 0;
                hash = 14695981039346656037ULL;
                for (std::size_t i = 0; i < a_contract.size; ++i) {
                    std::uint8_t value = bytes[i];
                    if (nextCall < a_contract.redirectableCalls.size()) {
                        const std::size_t call = a_contract.redirectableCalls[nextCall];
                        if (i == call && value != 0xE8) {
                            return ContractMatch::kMismatch;
                        }
                        if (i > call && i <= call + 4) {
                            value = 0;
                            if (i == call + 4) {
                                ++nextCall;
                            }
                        }
                    }
                    hash = (hash ^ value) * 1099511628211ULL;
                }
                return hash == a_contract.callMaskedHash ?
                    ContractMatch::kRedirectedCalls : ContractMatch::kMismatch;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return ContractMatch::kMismatch;
            }
        }

        bool MatchFunction(std::uintptr_t a_base, const FunctionContract& a_contract) noexcept
        {
            return MatchFunctionResult(a_base, a_contract) != ContractMatch::kMismatch;
        }

        void NativeSetAt(RE::NiNode* a_root, std::uint32_t a_index, RE::NiNode* a_child)
        {
            // Use the verified three-argument vtable slot. CommonLib's flat
            // SetAt overload labels do not agree with this native callsite.
            const auto vtable = *reinterpret_cast<SetSceneChild**>(a_root);
            vtable[s_setAtSlot](a_root, a_index, a_child);
        }

        void SceneChildHook(RE::NiNode* a_root, std::uint32_t a_index, RE::NiNode* a_child)
        {
            if (!s_detachedInitialization) {
                NativeSetAt(a_root, a_index, a_child);
            }
        }

        struct Backend
        {
            Graph* GraphOf(World* a_world) const
            {
                return reinterpret_cast<Graph*>(a_world->portalGraph.get());
            }
            bool Ready(World* a_world) const
            {
                auto* graph = GraphOf(a_world);
                return graph && a_world->multiboundRefMap && a_world->refMultiboundMap &&
                    a_world->multiboundNode && a_world->portalSharedNode &&
                    *reinterpret_cast<RE::NiNode**>(reinterpret_cast<std::byte*>(graph) + 0x70) ==
                        a_world->portalSharedNode.get();
            }
            void InitializeDetached(World* a_world) const
            {
                struct Scope
                {
                    bool previous{ std::exchange(s_detachedInitialization, true) };
                    ~Scope() { s_detachedInitialization = previous; }
                } scope;
                s_create(a_world);
            }
            void Retain(Graph* a_graph) const { a_graph->IncRefCount(); }
            void Release(Graph* a_graph) const { a_graph->DecRefCount(); }
            void AttachToScene(World* a_world) const
            {
                auto* root = s_sceneRoot ? *s_sceneRoot : nullptr;
                if (root) {
                    NativeSetAt(root, 8, a_world->multiboundNode.get());
                    NativeSetAt(root, 9, a_world->portalSharedNode.get());
                    logger::info("WorldspacePreload: native world selection attached world={:08X}",
                        a_world->GetFormID());
                }
            }
        };

        // This replaces only TES::SetWorldSpace's direct CreatePortalGraph call.
        // The late CreatePortalGraph call on a cell-loader thread cannot bind a
        // prepared foreign world to the current scene: its graph already exists.
        Graph* WorldSelectionHook(World* a_world)
        {
            std::lock_guard lock(s_mutex);
            auto* graph = s_create(a_world);
            Backend backend;
            s_worlds.OnNativeWorldSelection(a_world, backend);
            return graph;
        }

        void ClearDataHook(World* a_world)
        {
            std::lock_guard lock(s_mutex);
            Backend backend;
            s_prepareBackoff.Forget(a_world);
            if (s_worlds.BeforeNativeClearData(a_world, backend)) {
                logger::info("WorldspacePreload: lease retired by native ClearData world={:08X}",
                    a_world->GetFormID());
            }
            s_clear(a_world);
        }

        void DestroyHook(World* a_world)
        {
            std::lock_guard lock(s_mutex);
            Backend backend;
            // AE inlines map/node teardown in the destructor. OG and VR call
            // ClearData instead, so their contract needs only ClearDataHook.
            s_prepareBackoff.Forget(a_world);
            if (s_worlds.BeforeNativeClearData(a_world, backend)) {
                logger::info("WorldspacePreload: lease retired by native destructor world={:08X}",
                    a_world->GetFormID());
            }
            s_destroy(a_world);
        }

        void ResetHook(void* a_main, void* a_context)
        {
            // Publish before the native reset starts draining priority-5 work.
            // Menu notifications happen later and cannot protect this boundary.
            s_resetting.store(true, std::memory_order_release);
            DoorPrefetch::FlushQueuedLoads(true);
            DoorPrefetch::SetGameSessionActive(false);
            {
                std::lock_guard drain(s_mutex);
                s_prepareBackoff.Clear();
            }
            // SetGameSessionActive(false) never reports session loss. Hand the
            // reset to the lifecycle owner, outside every plugin lock and before
            // the native body, to classify as main-menu return or save load.
            DoorPrefetch::NotifyEngineReset();
            logger::info("WorldspacePreload: native reset barrier entered before loader drain");
            s_reset(a_main, a_context);
            s_resetting.store(false, std::memory_order_release);
            logger::info("WorldspacePreload: native reset completed; prediction awaits a loaded game session");
        }
    }

    bool Install()
    {
        std::lock_guard lock(s_mutex);
        if (s_installed.load(std::memory_order_acquire)) {
            return true;
        }
        const auto& module = REL::Module::get();
        const auto base = module.base();
        const RuntimeContract* contract = nullptr;
        for (const auto& candidate : kContracts) {
            if (candidate.version == module.version() && candidate.vr == REL::Module::IsVR()) {
                contract = &candidate;
                break;
            }
        }
        if (!contract) {
            logger::error("WorldspacePreload: no native contract for this runtime; exterior submissions unavailable");
            return false;
        }
        const auto resetMatch = MatchFunctionResult(base, contract->reset);
        const char* mismatch =
            !MatchFunction(base, contract->create) ? "TESWorldSpace::CreatePortalGraph" :
            !MatchFunction(base, contract->select) ? "TES::SetWorldSpace" :
            !MatchFunction(base, contract->clear) ? "TESWorldSpace::ClearData" :
            resetMatch == ContractMatch::kMismatch ? "Main::PerformGameReset" :
            contract->destroy.rva && !MatchFunction(base, contract->destroy) ?
                "TESWorldSpace destructor" : nullptr;
        if (mismatch) {
            // Usually another plugin patched inside this function.
            logger::error(
                "WorldspacePreload: native contract mismatch in {} (RVA check against "
                "the RE'd body failed); exterior submissions unavailable",
                mismatch);
            return false;
        }
        if (resetMatch == ContractMatch::kRedirectedCalls) {
            logger::info(
                "WorldspacePreload: Main::PerformGameReset has redirected direct "
                "call(s) (for example Buffout 4 FixToggleScriptsCommand); accepted "
                "by the call-masked contract");
        }

        const auto init = MH_Initialize();
        if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
            return false;
        }
        auto* clearTarget = reinterpret_cast<void*>(base + contract->clear.rva);
        auto* destroyTarget = contract->destroy.rva ?
            reinterpret_cast<void*>(base + contract->destroy.rva) : nullptr;
        auto* resetTarget = reinterpret_cast<void*>(base + contract->reset.rva);
        if (MH_CreateHook(clearTarget, reinterpret_cast<void*>(&ClearDataHook),
                reinterpret_cast<void**>(&s_clear)) != MH_OK) {
            logger::error("WorldspacePreload: could not install native ClearData lifetime hook");
            return false;
        }
        if (destroyTarget && MH_CreateHook(destroyTarget, reinterpret_cast<void*>(&DestroyHook),
                reinterpret_cast<void**>(&s_destroy)) != MH_OK) {
            MH_RemoveHook(clearTarget);
            logger::error("WorldspacePreload: could not install native destructor lifetime hook");
            return false;
        }

        if (MH_CreateHook(resetTarget, reinterpret_cast<void*>(&ResetHook),
                reinterpret_cast<void**>(&s_reset)) != MH_OK) {
            MH_RemoveHook(clearTarget);
            if (destroyTarget) MH_RemoveHook(destroyTarget);
            logger::error("WorldspacePreload: could not install native reset barrier");
            return false;
        }

        const std::array sites{
            base + contract->selectionCall, base + contract->multiboundCall, base + contract->sharedCall
        };
        const std::array<std::size_t, 3> sizes{ 5, 6, 6 };
        std::array<std::array<std::uint8_t, 6>, 3> original{};
        for (std::size_t i = 0; i < sites.size(); ++i) {
            std::memcpy(original[i].data(), reinterpret_cast<const void*>(sites[i]), sizes[i]);
        }
        s_create = reinterpret_cast<CreateGraph>(base + contract->create.rva);
        s_sceneRoot = reinterpret_cast<RE::NiNode**>(base + contract->sceneRoot);
        s_setAtSlot = contract->setAtSlot;
        bool patched = false;
        try {
            if (!s_trampoline) {
                s_trampoline = new F4SE::Trampoline("WorldspacePreload");
                s_trampoline->create(128);
            }
            patched = true;
            s_trampoline->write_call<5>(sites[0], &WorldSelectionHook);
            s_trampoline->write_call<6>(sites[1], &SceneChildHook);
            s_trampoline->write_call<6>(sites[2], &SceneChildHook);
            FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
            if (MH_EnableHook(clearTarget) == MH_OK &&
                (!destroyTarget || MH_EnableHook(destroyTarget) == MH_OK) &&
                MH_EnableHook(resetTarget) == MH_OK) {
                s_installed.store(true, std::memory_order_release);
                logger::info("WorldspacePreload: native detached initialization + world-selection handoff + form-lifetime leases installed (runtime={}, maxWorlds=128)",
                    module.version().string());
                return true;
            }
        } catch (const std::exception& error) {
            logger::error("WorldspacePreload: installation failed: {}", error.what());
        }

        // A partial installation never authorizes a submission. Restore exactly
        // the three owned callsites and leave other plugins' hooks untouched.
        if (patched) {
            for (std::size_t i = 0; i < sites.size(); ++i) {
                REL::safe_write(sites[i], original[i].data(), sizes[i]);
            }
            FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
        }
        MH_DisableHook(clearTarget);
        MH_RemoveHook(clearTarget);
        if (destroyTarget) {
            MH_DisableHook(destroyTarget);
            MH_RemoveHook(destroyTarget);
        }
        MH_DisableHook(resetTarget);
        MH_RemoveHook(resetTarget);
        logger::error("WorldspacePreload: rolled back incomplete installation; exterior submissions unavailable");
        return false;
    }

    bool Prepare(World* a_world)
    {
        if (!s_installed.load(std::memory_order_acquire) || !a_world) {
            return false;
        }
        std::lock_guard lock(s_mutex);
        const auto now = static_cast<std::uint64_t>(GetTickCount64());
        if (s_prepareBackoff.Deferred(a_world, now)) {
            return false;
        }
        Backend backend;
        const auto result = s_worlds.Prepare(a_world, backend);
        const bool ready = result == Policy::WorldspacePreparation::kReady ||
            result == Policy::WorldspacePreparation::kInitialized;
        const bool changed =
            s_prepareBackoff.Record(a_world, result, now, kPrepareFailureBackoffMs);
        if (result == Policy::WorldspacePreparation::kInitialized || changed) {
            logger::info("WorldspacePreload: prepare world={:08X} ready={} result={} graph={:p} maps=({:p},{:p}) retainedWorlds={} ownership=engine/form-lifetime",
                a_world->GetFormID(), ready, static_cast<int>(result),
                static_cast<void*>(backend.GraphOf(a_world)),
                static_cast<void*>(a_world->multiboundRefMap),
                static_cast<void*>(a_world->refMultiboundMap), s_worlds.Size());
        }
        return ready;
    }

    // Addressable in the linker map for probes of the exact release boundary.
    __declspec(noinline) bool Submit(void* a_tes, World* a_world,
        int a_x, int a_y, PreloadWorldFn a_preload)
    {
        if (!a_tes || !a_preload || s_resetting.load(std::memory_order_acquire)) return false;
        std::lock_guard lock(s_mutex);
        if (s_resetting.load(std::memory_order_acquire) || !Prepare(a_world)) return false;
        a_preload(a_tes, a_world, a_x, a_y, true);
        return true;
    }
}
