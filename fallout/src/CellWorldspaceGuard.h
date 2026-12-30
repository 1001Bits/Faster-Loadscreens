#pragma once

namespace VRLoadingScreens
{
    // Guard for a latent vanilla Fallout 4 VR crash on worldspace transitions
    // (reproduced at the Diamond City exit gate; two byte-identical Buffout
    // logs, Fallout4VR.exe+0x35BFA5, "mov r8, [r15+0x58]", read of 0x2B0).
    //
    // The engine's own call chain, every link a verified direct call:
    //
    //   0xD83DE0 Main per-frame update
    //     -> 0xF03BD0 queued-teleport processor
    //       -> 0xF2BC20 MoveTo
    //         -> 0xF063E0 detach actor from world
    //           -> 0xF6990  TES purge
    //             -> 0x100880 attached-cell purge loop  (no filters at all)
    //               -> 0x11B800 TESDataHandler::UnloadCell     <-- hooked here
    //                 -> 0x47B9B0 worldspace cell-unregister   <-- hooked here
    //                   -> 0x35BF10 hashmap probe              <-- faults
    //
    // A TESObjectCELL in TES->attachedCells (TES+0x68) had cellFlags(+0x40)==0
    // and worldSpace(+0xC8)==0. 0x47B9B0 receives that null worldspace in rcx,
    // keeps it in rbp, and its ONLY guard re-derives the same field from the
    // cell and compares it to itself:
    //
    //   0x47B9FD  mov rax, [rdx+0xC8]     ; cell->worldSpace  (NULL)
    //   0x47BA04  cmp rax, rbp            ; NULL == NULL
    //   0x47BA07  jne bail                ; not taken
    //   0x47BA09  lea rcx, [rbp+0x258]    ; 0x258
    //   0x47BA10  call 0x35BF10           ; -> mov r8,[r15+0x58] -> read 0x2B0
    //
    // so the check can never fire for the one case that matters. R15 = 0x258
    // and the 0x2B0 fault address in the crash log are that arithmetic exactly.
    //
    // The guard below performs the null check the engine omits here and applies
    // elsewhere on the same field (0x2042C4). On null it takes the engine's own
    // guard-failure path: return without doing anything. That path (0x47BA6E)
    // is a pure epilogue, and the function's only side effect before the fault
    // is an allocator tag written at 0x47B9E8 — after our hook point — so
    // returning at entry is exactly equivalent and cannot leak engine state.
    //
    // That guard alone is not enough for the only case seen in the field: a
    // "cell" whose vtable was a heap address, i.e. recycled/freed memory.
    // TESDataHandler::UnloadCell (0x11B800) performs ALL of its writes to the
    // cell before it calls 0x47B9B0 (Detach, cellState = kUnloading,
    // ClearReference3D, UnLoadAllTempData, Clear3D, ...); afterwards it only
    // restores TLS. TES::FreeExteriorBuffer (0x100880) then records the cell,
    // nulls the buffer slot and calls UnloadCell on it a SECOND time. So a
    // second hook on 0x11B800 skips the whole unload when the cell reads as
    // exterior (cellFlags bit 0 clear), has a null worldspace AND its vtable
    // is outside the module's .rdata. No live TESObjectCELL matches that, and
    // anything whose fields cannot be read is passed to the engine untouched.
    //
    // This cannot change any case that works today: both hooks only intercept
    // cells the engine would otherwise fault on or scribble through. A
    // recycled block is never written to (the caller still drops its buffer
    // slot); a live cell registered without a worldspace is unloaded normally
    // except for the unregister step, which has no worldspace to act on. Each
    // intercept logs the offending cell, which is also the diagnostic that
    // tells us where the bad cell came from:
    //   vtable 0 or outside .rdata -> recycled/freed memory (UnloadCell skip)
    //   real vtable, real FormID   -> an initialisation-order bug (unregister)
    class CellWorldspaceGuard
    {
    public:
        // VR 1.2.72 only. Idempotent; safe to call more than once. Each hook
        // verifies its own prologue and installs independently; returns true
        // only when both are installed.
        static bool Install();
        // Number of null-worldspace cells intercepted this session by either
        // hook (skipped unloads plus blocked unregisters).
        static int InterceptCount();
    };
}
