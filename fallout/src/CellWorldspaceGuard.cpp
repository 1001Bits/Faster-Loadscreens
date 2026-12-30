#include "PCH.h"
#include "CellWorldspaceGuard.h"

#include <MinHook.h>

#include <atomic>
#include <cstdint>

namespace VRLoadingScreens
{
    namespace
    {
        // TESWorldSpace::UnregisterCell-ish. See the header for the full
        // provenance of this address and why the null check belongs here.
        constexpr std::uintptr_t kCellUnregister_Offset_VR = 0x47B9B0;
        // TESDataHandler::UnloadCell, the only code caller of the above. See
        // the header for why a recycled cell is stopped here instead.
        constexpr std::uintptr_t kUnloadCell_Offset_VR = 0x11B800;

        // TESObjectCELL fields, confirmed against the CommonLibF4 this builds
        // against (TESForms.h) and against three inlined GetWorldSpace idioms
        // in the binary (0x47B9F3, 0x1008FE, 0xF04533).
        constexpr std::uintptr_t kCellFlags = 0x40;   // u16, bit 0 = interior
        constexpr std::uintptr_t kCellState = 0x44;   // u8
        constexpr std::uintptr_t kCellWorldSpace = 0xC8;  // union w/ tempDataOffset

        using CellUnregister_t = void(__fastcall*)(void*, void*);
        using UnloadCell_t = void(__fastcall*)(void*, void*);
        CellUnregister_t s_original = nullptr;
        UnloadCell_t s_originalUnload = nullptr;
        bool s_unregisterInstalled = false;
        bool s_unloadInstalled = false;
        // Shared by both hooks, so the log cap bounds their combined output.
        std::atomic<int> s_intercepts{ 0 };
        constexpr int kMaxLoggedCells = 5;

        // The cell is by definition suspect here, so every read of it is
        // guarded. A guard that crashes while reporting a crash is worthless.
        [[nodiscard]] bool TryReadPointer(
            const void* a_at, std::uintptr_t& a_out) noexcept
        {
            __try {
                a_out = *reinterpret_cast<const std::uintptr_t*>(a_at);
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        [[nodiscard]] bool TryReadU16(
            const void* a_at, std::uint16_t& a_out) noexcept
        {
            __try {
                a_out = *reinterpret_cast<const std::uint16_t*>(a_at);
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        [[nodiscard]] bool TryReadU8(
            const void* a_at, std::uint8_t& a_out) noexcept
        {
            __try {
                a_out = *reinterpret_cast<const std::uint8_t*>(a_at);
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        // A real TESObjectCELL vtable lives in the Fallout4VR.exe image, and
        // .rdata is where MSVC emits vtables, so this is a tighter and more
        // meaningful test than "somewhere in the module".
        [[nodiscard]] bool IsImageVtable(std::uintptr_t a_vtable)
        {
            const auto rdata = REL::Module::get().segment(REL::Segment::rdata);
            const auto rdataStart = rdata.address();
            const auto rdataEnd = rdataStart + rdata.size();
            return rdataStart != 0 &&
                a_vtable >= rdataStart && a_vtable < rdataEnd;
        }

        void LogOffendingCell(
            void* a_cell, const char* a_blocked, const char* a_outcome)
        {
            const auto* base = static_cast<const std::uint8_t*>(a_cell);
            std::uintptr_t vtable = 0;
            std::uintptr_t worldSpace = 0;
            std::uint16_t flags = 0;
            std::uint8_t state = 0;
            const bool vtableOk = a_cell && TryReadPointer(base, vtable);
            const bool wsOk =
                a_cell && TryReadPointer(base + kCellWorldSpace, worldSpace);
            const bool flagsOk =
                a_cell && TryReadU16(base + kCellFlags, flags);
            const bool stateOk =
                a_cell && TryReadU8(base + kCellState, state);
            logger::error(
                "CellWorldspaceGuard: blocked null-worldspace {} "
                "(cell={}, vtable={}, flags={}, state={}, worldSpace={}) "
                "- {}",
                a_blocked,
                fmt::ptr(a_cell),
                vtableOk ? fmt::format("{:#x}", vtable) : "unreadable",
                flagsOk ? fmt::format("{:#x}", flags) : "unreadable",
                stateOk ? fmt::format("{:#x}", state) : "unreadable",
                wsOk ? fmt::format("{:#x}", worldSpace) : "unreadable",
                a_outcome);
            // Classify by WHERE the vtable points, not merely whether it is
            // non-null. A real TESObjectCELL vtable lives in the Fallout4VR.exe
            // image; a heap address there means the block is recycled or
            // uninitialised memory that merely happens to be non-zero. The
            // first field capture showed vtable=0x273adf95100 for a cell at
            // 0x273adf95600 - a heap pointer 0x500 bytes below the object, i.e.
            // adjacent heap data, not a vtable at all. An earlier version of
            // this message called that "a live object" and was wrong.
            if (vtableOk) {
                const bool inImage = IsImageVtable(vtable);
                logger::error(
                    "CellWorldspaceGuard: vtable {:#x} is {} -> {}",
                    vtable,
                    vtable == 0 ? "NULL"
                        : inImage ? "in .rdata (a real vtable)"
                                  : "a HEAP address (not a vtable)",
                    (vtable == 0 || !inImage)
                        ? "recycled/uninitialised memory - this is not a live "
                          "cell; TES->attachedCells holds a stale or freed slot"
                        : "a live object registered without a worldspace "
                          "(initialisation-order bug)");
            }
        }

        void __fastcall HookedCellUnregister(void* a_worldSpace, void* a_cell)
        {
            if (!a_worldSpace) {
                // Exactly what the engine does at its own guard-failure label
                // (0x47BA6E): nothing. Unregistering a cell from a worldspace
                // it was never in has no work to do.
                const int seen =
                    s_intercepts.fetch_add(1, std::memory_order_relaxed);
                if (seen < kMaxLoggedCells) {
                    LogOffendingCell(a_cell, "unregister", "crash averted");
                }
                return;
            }
            if (s_original) {
                s_original(a_worldSpace, a_cell);
            }
        }

        // TESDataHandler::UnloadCell finishes every write to the cell
        // (Detach, cellState = kUnloading, ClearReference3D,
        // UnLoadAllTempData, Clear3D) before it calls 0x47B9B0, and
        // TES::FreeExteriorBuffer runs it twice per purged slot. For a
        // recycled block that is two passes of writes into freed memory, so
        // the whole unload is skipped for exactly that signature: exterior
        // flags, null worldspace, vtable outside .rdata. Every other cell,
        // and any cell whose fields cannot be read, goes to the engine.
        void __fastcall HookedUnloadCell(void* a_dataHandler, void* a_cell)
        {
            if (a_cell) {
                const auto* base = static_cast<const std::uint8_t*>(a_cell);
                std::uintptr_t vtable = 0;
                std::uintptr_t worldSpace = 0;
                std::uint16_t flags = 0;
                if (TryReadPointer(base, vtable) &&
                    TryReadU16(base + kCellFlags, flags) &&
                    TryReadPointer(base + kCellWorldSpace, worldSpace) &&
                    (flags & 1) == 0 && worldSpace == 0 &&
                    !IsImageVtable(vtable)) {
                    const int seen =
                        s_intercepts.fetch_add(1, std::memory_order_relaxed);
                    if (seen < kMaxLoggedCells) {
                        LogOffendingCell(
                            a_cell, "UnloadCell",
                            "whole unload skipped, no writes to freed memory");
                    }
                    return;
                }
            }
            if (s_originalUnload) {
                s_originalUnload(a_dataHandler, a_cell);
            }
        }

        // Verify the first bytes match the function we analysed before
        // redirecting it. A wrong address here would corrupt cell teardown,
        // which is far worse than the crash being guarded.
        [[nodiscard]] bool HookVerified(
            std::uintptr_t a_offset,
            const std::uint8_t* a_expected,
            std::size_t a_size,
            void* a_detour,
            void** a_original,
            const char* a_name)
        {
            REL::Relocation<void*> target{ REL::Offset(a_offset) };
            void* targetAddr = reinterpret_cast<void*>(target.address());

            const auto* actual = static_cast<const std::uint8_t*>(targetAddr);
            for (std::size_t i = 0; i < a_size; ++i) {
                if (actual[i] != a_expected[i]) {
                    logger::error(
                        "CellWorldspaceGuard: {} prologue mismatch at {:x} "
                        "(byte {} = {:#x}, expected {:#x}); NOT hooking",
                        a_name, target.address(), i, actual[i], a_expected[i]);
                    return false;
                }
            }

            MH_STATUS st = MH_CreateHook(targetAddr, a_detour, a_original);
            if (st != MH_OK) {
                logger::error(
                    "CellWorldspaceGuard: {} MH_CreateHook failed: {}",
                    a_name, int(st));
                return false;
            }
            if (!*a_original) {
                logger::error(
                    "CellWorldspaceGuard: {} no original trampoline returned",
                    a_name);
                MH_RemoveHook(targetAddr);
                return false;
            }
            st = MH_EnableHook(targetAddr);
            if (st != MH_OK) {
                logger::error(
                    "CellWorldspaceGuard: {} MH_EnableHook failed: {}",
                    a_name, int(st));
                MH_RemoveHook(targetAddr);
                *a_original = nullptr;
                return false;
            }
            logger::info(
                "CellWorldspaceGuard: {} hooked at {:x}",
                a_name, target.address());
            return true;
        }
    }

    int CellWorldspaceGuard::InterceptCount()
    {
        return s_intercepts.load(std::memory_order_relaxed);
    }

    bool CellWorldspaceGuard::Install()
    {
        if (s_unregisterInstalled && s_unloadInstalled) return true;
        // VR-only: the addresses are hard 1.2.72 offsets. Flat builds resolve
        // different functions here and must never be patched with them.
        if (!REL::Module::IsVR()) {
            return false;
        }

        const MH_STATUS initSt = MH_Initialize();
        if (initSt != MH_OK && initSt != MH_ERROR_ALREADY_INITIALIZED) {
            logger::error(
                "CellWorldspaceGuard: MH_Initialize failed: {}", int(initSt));
            return false;
        }

        //   0x47B9B0  mov [rsp+8], rbx    48 89 5C 24 08
        //   0x47B9B5  mov [rsp+10h], rbp  48 89 6C 24 10
        static constexpr std::uint8_t kUnregisterExpected[] = {
            0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10
        };
        // The je displacement pins this exact 1.2.72 function layout.
        //   0x11B800  test rdx, rdx       48 85 D2
        //   0x11B803  je   0x11B9F9       0F 84 F0 01 00 00
        //   0x11B809  push rdi            57
        //   0x11B80A  sub  rsp, 40h       48 83 EC 40
        static constexpr std::uint8_t kUnloadExpected[] = {
            0x48, 0x85, 0xD2, 0x0F, 0x84, 0xF0, 0x01, 0x00, 0x00,
            0x57, 0x48, 0x83, 0xEC, 0x40
        };

        if (!s_unregisterInstalled) {
            s_unregisterInstalled = HookVerified(
                kCellUnregister_Offset_VR,
                kUnregisterExpected,
                sizeof(kUnregisterExpected),
                reinterpret_cast<void*>(&HookedCellUnregister),
                reinterpret_cast<void**>(&s_original),
                "TESWorldSpace::UnLoadCell");
        }
        if (!s_unloadInstalled) {
            s_unloadInstalled = HookVerified(
                kUnloadCell_Offset_VR,
                kUnloadExpected,
                sizeof(kUnloadExpected),
                reinterpret_cast<void*>(&HookedUnloadCell),
                reinterpret_cast<void**>(&s_originalUnload),
                "TESDataHandler::UnloadCell");
        }

        logger::info(
            "CellWorldspaceGuard: null-worldspace unregister guard={}, "
            "recycled-cell unload guard={} (guards the vanilla VR "
            "worldspace-transition CTD)",
            s_unregisterInstalled ? "installed" : "unavailable",
            s_unloadInstalled ? "installed" : "unavailable");
        return s_unregisterInstalled && s_unloadInstalled;
    }
}
