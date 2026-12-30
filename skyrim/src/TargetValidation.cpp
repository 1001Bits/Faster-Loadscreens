#include "PCH.h"
#include "TargetValidation.h"

#include <Windows.h>
#include <MinHook.h>

#include <string>

namespace FasterLoadscreens::TargetValidation
{
    namespace
    {
        std::uintptr_t GameBase() noexcept
        {
            return reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr));
        }

        bool IsExecutable(std::uintptr_t a_address, std::size_t a_byteCount) noexcept
        {
            MEMORY_BASIC_INFORMATION memory{};
            if (::VirtualQuery(reinterpret_cast<const void*>(a_address), &memory, sizeof(memory)) != sizeof(memory) ||
                memory.State != MEM_COMMIT || (memory.Protect & PAGE_GUARD) != 0) {
                return false;
            }
            const auto protection = memory.Protect & 0xFFu;
            const bool executable = protection == PAGE_EXECUTE || protection == PAGE_EXECUTE_READ ||
                protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY;
            const auto regionStart = reinterpret_cast<std::uintptr_t>(memory.BaseAddress);
            if (!executable || a_address < regionStart) {
                return false;
            }
            const auto offset = a_address - regionStart;
            return offset <= memory.RegionSize && a_byteCount <= memory.RegionSize - offset;
        }

        // The address a patched instruction transfers to, or 0 when the byte is not a patch.
        std::uintptr_t PatchTarget(const std::uint8_t* a_code) noexcept
        {
            if (a_code[0] == 0xE8 || a_code[0] == 0xE9) {
                const auto displacement = *reinterpret_cast<const std::int32_t*>(a_code + 1);
                return reinterpret_cast<std::uintptr_t>(a_code) + 5 + displacement;
            }
            if (a_code[0] == 0xFF && a_code[1] == 0x25) {
                const auto displacement = *reinterpret_cast<const std::int32_t*>(a_code + 2);
                const auto slot = reinterpret_cast<std::uintptr_t>(a_code) + 6 + displacement;
                MEMORY_BASIC_INFORMATION memory{};
                if (::VirtualQuery(reinterpret_cast<const void*>(slot), &memory, sizeof(memory)) == sizeof(memory) &&
                    memory.State == MEM_COMMIT) {
                    return *reinterpret_cast<const std::uintptr_t*>(slot);
                }
            }
            return 0;
        }

        std::string DescribeOwner(std::uintptr_t a_address)
        {
            HMODULE module = nullptr;
            if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    reinterpret_cast<LPCWSTR>(a_address), &module) || !module) {
                return "runtime trampoline";
            }
            wchar_t path[MAX_PATH]{};
            const DWORD length = ::GetModuleFileNameW(module, path, MAX_PATH);
            if (!length) {
                return "unknown module";
            }
            std::wstring name(path, length);
            if (const auto slash = name.find_last_of(L"\\/"); slash != std::wstring::npos) {
                name.erase(0, slash + 1);
            }
            return SKSE::stl::utf16_to_utf8(name).value_or("unknown module");
        }
    }

    Result Check(std::uintptr_t a_address, Signature a_signature, const char* a_tag)
    {
        if (!IsExecutable(a_address, a_signature.size())) {
            logger::warn("{}: target is not executable code; feature disabled (fail-closed)", a_tag);
            return Result::kMismatch;
        }

        const auto* code = reinterpret_cast<const std::uint8_t*>(a_address);
        for (std::size_t i = 0; i < a_signature.size(); ++i) {
            if (a_signature[i] < 0 || code[i] == static_cast<std::uint8_t>(a_signature[i])) {
                continue;
            }
            // First differing byte. A jump or call here that lands outside the game image is
            // another mod's patch: the function is still the right one, so MinHook can chain it.
            if (const auto target = PatchTarget(code + i); target != 0) {
                const auto base = GameBase();
                const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
                    base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
                const bool insideGame = target >= base && target < base + nt->OptionalHeader.SizeOfImage;
                if (!insideGame) {
                    logger::warn("{}: already patched by {} (byte +{}); chaining through it", a_tag,
                        DescribeOwner(target), i);
                    return Result::kForeignHook;
                }
            }
            logger::warn("{}: unexpected code at byte +{} ({:02X}, expected {:02X}); unsupported or modified "
                         "build, feature disabled (fail-closed)",
                a_tag, i, code[i], static_cast<std::uint8_t>(a_signature[i]));
            return Result::kMismatch;
        }
        return Result::kMatch;
    }

    bool IsImageData(std::uintptr_t a_address, std::size_t a_byteCount) noexcept
    {
        MEMORY_BASIC_INFORMATION memory{};
        if (!a_address || ::VirtualQuery(reinterpret_cast<const void*>(a_address), &memory, sizeof(memory)) != sizeof(memory) ||
            memory.State != MEM_COMMIT || memory.Type != MEM_IMAGE ||
            reinterpret_cast<std::uintptr_t>(memory.AllocationBase) != GameBase() ||
            (memory.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
            return false;
        }
        const auto regionStart = reinterpret_cast<std::uintptr_t>(memory.BaseAddress);
        if (a_address < regionStart) {
            return false;
        }
        const auto offset = a_address - regionStart;
        return offset <= memory.RegionSize && a_byteCount <= memory.RegionSize - offset;
    }

    bool InstallHook(std::uintptr_t a_target, void* a_detour, void** a_original, const char* a_tag)
    {
        const MH_STATUS init = MH_Initialize();
        if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
            logger::error("{}: MinHook init failed ({})", a_tag, static_cast<int>(init));
            return false;
        }
        const MH_STATUS create = MH_CreateHook(reinterpret_cast<void*>(a_target), a_detour, a_original);
        if (create != MH_OK) {
            logger::error("{}: MH_CreateHook failed ({})", a_tag, static_cast<int>(create));
            return false;
        }
        const MH_STATUS enable = MH_EnableHook(reinterpret_cast<void*>(a_target));
        if (enable != MH_OK) {
            logger::error("{}: MH_EnableHook failed ({})", a_tag, static_cast<int>(enable));
            MH_RemoveHook(reinterpret_cast<void*>(a_target));
            return false;
        }
        return true;
    }

    bool InstallHookBatch(std::span<const HookSpec> a_hooks)
    {
        if (a_hooks.empty()) {
            return true;
        }
        const MH_STATUS init = MH_Initialize();
        if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
            logger::error("{}: MinHook init failed ({})", a_hooks[0].tag, static_cast<int>(init));
            return false;
        }

        std::size_t created = 0;
        for (const auto& hook : a_hooks) {
            const MH_STATUS create = MH_CreateHook(reinterpret_cast<void*>(hook.target), hook.detour, hook.original);
            if (create != MH_OK) {
                logger::error("{}: MH_CreateHook failed ({})", hook.tag, static_cast<int>(create));
                for (std::size_t i = 0; i < created; ++i) {
                    MH_RemoveHook(reinterpret_cast<void*>(a_hooks[i].target));
                }
                return false;
            }
            const MH_STATUS queue = MH_QueueEnableHook(reinterpret_cast<void*>(hook.target));
            if (queue != MH_OK) {
                logger::error("{}: MH_QueueEnableHook failed ({})", hook.tag, static_cast<int>(queue));
                for (std::size_t i = 0; i <= created; ++i) {
                    MH_RemoveHook(reinterpret_cast<void*>(a_hooks[i].target));
                }
                return false;
            }
            ++created;
        }

        const MH_STATUS apply = MH_ApplyQueued();
        if (apply != MH_OK) {
            logger::error("{}: MH_ApplyQueued failed ({})", a_hooks[0].tag, static_cast<int>(apply));
            for (const auto& hook : a_hooks) {
                MH_RemoveHook(reinterpret_cast<void*>(hook.target));
            }
            return false;
        }
        return true;
    }
}
