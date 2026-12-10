#pragma once

namespace D3DHook
{
    // Call once from a scheduler step (not DllMain — D3D11CreateDevice loads DLLs internally).
    // Returns true when the hook is installed; subsequent calls are no-ops.
    bool TryInit();

    void Shutdown();
}
