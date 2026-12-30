#pragma once

namespace FasterLoadscreens
{
    // Hooks the engine's loading-screen render loop (ServingThread's DisplayLoadingScreen), which re-renders as fast as vsync allows and holds the renderer lock the loader needs.
    // We hook DisplayLoadingScreen (mark + time the serving thread) and the ServingThread
    // state-check (throttle or freeze the cosmetic loop to free the lock + CPU).
    // Both targets use hardcoded per-runtime RVAs (SE 1.5.97 / AE 1.6.1170 / GOG 1.6.1179 / AE 1.7.99 / AE 1.7.104 / VR 1.4.15), so unknown runtimes degrade to "feature off" instead of crashing.
    class LoadingLoopHook
    {
    public:
        // Call once at plugin load; returns true when the timing wrapper installed.
        // Loop intervention can still fail closed independently and is logged.
        static bool Install();

        // Call once the startup loading screen closes and the main menu is up.
        static void NotifyStartupComplete();
    };
}
