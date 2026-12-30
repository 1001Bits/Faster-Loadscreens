#pragma once

namespace FasterLoadscreens
{
    // Guards a latent vanilla crash shared with Fallout 4. UnloadCell ends by unregistering the cell
    // from its worldspace. That function's only check compares the world it was given with the one
    // it reads back from the cell, so an exterior cell with no worldspace passes (null == null) and
    // the next instruction dereferences null + 0x250. Returning at entry is equivalent to the
    // engine's own bail-out path. Installed on every runtime, independent of all optional features.
    class CellWorldspaceGuard
    {
    public:
        static bool Install();
    };
}
