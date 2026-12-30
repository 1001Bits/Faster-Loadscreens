#include "PCH.h"
#include "CellWorldspaceGuard.h"
#include "RuntimeTargets.h"
#include "TargetValidation.h"

#include <Windows.h>

namespace FasterLoadscreens
{
    namespace
    {
        using UnregisterCellFn = void (*)(RE::TESWorldSpace*, RE::TESObjectCELL*);
        UnregisterCellFn s_origUnregisterCell = nullptr;

        // Identical on every supported runtime (Ghidra).
        constexpr std::int16_t kUnregisterCellSig[] = {
            0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
            0x89, 0x5C, 0x24, 0x40, 0x48, 0x89, 0x6C, 0x24, 0x50, 0x48, 0x89, 0x74, 0x24, 0x58, 0x48, 0x8B
        };

        // The cell may be recycled memory in exactly this situation, so read its form ID defensively.
        std::uint32_t ReadFormIDGuarded(const RE::TESObjectCELL* a_cell) noexcept
        {
            __try {
                return a_cell ? a_cell->formID : 0;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }

        void HookedUnregisterCell(RE::TESWorldSpace* a_world, RE::TESObjectCELL* a_cell)
        {
            if (!a_world) {
                logger::warn("CellWorldspaceGuard: blocked unregister of cell {:08X} with no worldspace (would have crashed)",
                    ReadFormIDGuarded(a_cell));
                return;
            }
            s_origUnregisterCell(a_world, a_cell);
        }
    }

    bool CellWorldspaceGuard::Install()
    {
        const auto ver = REL::Module::get().version();
        const auto* targets = RuntimeTargets::Find(RuntimeTargets::kCellTargets, ver[0], ver[1], ver[2]);
        if (!targets) {
            logger::info("CellWorldspaceGuard: unknown runtime {}.{}.{}, not installed", ver[0], ver[1], ver[2]);
            return false;
        }

        const auto address = reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr)) + targets->unregisterCell;
        if (!TargetValidation::Usable(TargetValidation::Check(address, kUnregisterCellSig, "CellWorldspaceGuard"))) {
            return false;
        }
        if (!TargetValidation::InstallHook(address, reinterpret_cast<void*>(&HookedUnregisterCell),
                reinterpret_cast<void**>(&s_origUnregisterCell), "CellWorldspaceGuard")) {
            return false;
        }
        logger::info("CellWorldspaceGuard: installed");
        return true;
    }
}
