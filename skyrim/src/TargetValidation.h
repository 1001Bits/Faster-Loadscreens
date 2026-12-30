#pragma once

#include <cstdint>
#include <span>

namespace FasterLoadscreens::TargetValidation
{
    // A code signature: each entry is a byte value, or -1 for a byte that may differ (rel32 fields).
    using Signature = std::span<const std::int16_t>;

    enum class Result
    {
        kMatch,        // the expected engine code
        kForeignHook,  // another mod patched this function; it is still the right function
        kMismatch      // not the expected code: unsupported or modified build, fail closed
    };

    // Checks a_address against a_signature and logs the outcome when it is not a clean match. A
    // foreign patch is reported with the module that owns its target, because a feature switching
    // off with a misleading message is the expensive kind of failure to diagnose.
    [[nodiscard]] Result Check(std::uintptr_t a_address, Signature a_signature, const char* a_tag);

    [[nodiscard]] inline bool Usable(Result a_result) noexcept { return a_result != Result::kMismatch; }

    // True when the range is committed, inside the game image, and readable.
    [[nodiscard]] bool IsImageData(std::uintptr_t a_address, std::size_t a_byteCount) noexcept;

    // Creates and enables a MinHook detour, initialising MinHook on first use.
    [[nodiscard]] bool InstallHook(std::uintptr_t a_target, void* a_detour, void** a_original, const char* a_tag);

    struct HookSpec
    {
        std::uintptr_t target;
        void* detour;
        void** original;
        const char* tag;
    };

    // Creates every detour in a_hooks and enables them in one MinHook queue pass so all threads are
    // frozen at most once. Rolls back any created hooks if any step fails.
    [[nodiscard]] bool InstallHookBatch(std::span<const HookSpec> a_hooks);
}
