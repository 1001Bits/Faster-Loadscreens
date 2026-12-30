#pragma once

namespace FasterLoadscreens
{
    // Optional cross-worldspace gate prefetch. Interior preloading is intentionally retired;
    // every remaining raw engine entry point is version-gated and fails closed.
    class DoorPrefetchHook
    {
    public:
        // Records the main thread. Call from SKSEPluginLoad: kDataLoaded arrives on a different thread.
        static void SetMainThread();

        // Starts the main-thread poller when an exterior-loader or diagnostic backend is verified.
        static bool Install();

        // Wake the poller so live MCM changes take effect without a restart.
        static void NotifyConfigChanged();

        // Suppress speculative work across a load and stop this plugin's tasks before it starts.
        static void NotifyLoadStart();
        // Keep suppression active while the loading menu is verifiably still open.
        static void RearmLoadSuppression();
        static void NotifyLoadComplete();
        // A save load is about to reset the world: release every cell this plugin still holds.
        static void NotifyPreLoadGame();
        // A save load or new game has entered the world on the main thread; preload hooks may
        // now be installed if a preload option is enabled.
        static void NotifyWorldEntered();
    };
}
