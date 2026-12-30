#pragma once

namespace FasterLoadscreens
{
    struct Config
    {
        // [Benchmark] 0 = baseline (measure load times, no speedups), 1 = full (default).
        int benchmarkMode = 1;
        // Post-load frametime logging window in ms (0 = off); logs avg fps, worst frame and hitch counts for this long after each load close.
        int fpsMeasureWindowMs = 0;  // diagnostic instrumentation; opt-in in the INI

        // [LoadingScreen]
        // 0 = off, 1 = throttle render loop, 2 = freeze after a few frames (flat only).
        int loopMode = 1;
        int throttleMs = 50;
        int throttleMsVR = 15;
        int freezeAfterFrames = 3;
        // Leave the initial startup loading screen before the main menu unthrottled so D3D/Upscaler/MainMenu init cannot race it.
        bool skipStartupScreen = true;
        // SSE Display Tweaks coexistence (flat only): 0 = off, 1 = force-freeze,
        // 2 = neutralize (keep animated, drop the serving thread to LOWEST priority so DT yields) [default].
        int displayTweaksMode = 2;

        // When Input Manager is detected, force the loop OFF: the throttle triggers a crash in its present hook (false = keep the throttle).
        bool inputManagerAutoDisable = true;

        // When PureDark's Skyrim Upscaler is detected, force the loop OFF so we never touch its present stream (false = reproduce the raw interaction).
        bool upscalerAutoDisable = true;

        // When Community Shaders has to compile its shader cache (first run / after a CS update), force the loop OFF for the startup screen and first load so its compilation isn't disrupted.
        bool communityShadersCompileGuard = true;

        // [Boost]
        bool boostPriority = false;

        // [Fades] — negative = leave vanilla
        // false = don't touch any fade durations (keep vanilla / the user's other mods); the values below are then ignored.
        bool overrideFades = false;
        float minSecondsForLoadFadeIn = 1.5f;
        float loadGameFadeSecs = 0.1f;
        float fadeToBlackFadeSeconds = 0.1f;
        float fastTravelFadeSecs = 0.1f;
        float autoDoorFadeSecs = 0.1f;
        float normalDoorFadeSecs = 0.1f;
        float normalDoorFadeWait = 0.01f;

        // [Papyrus] — negative leaves the engine/modlist value untouched.
        float postLoadUpdateTimeMS = -1.0f;

        // [Prefetch]
        // Retired interior-preload compatibility keys. They are still parsed so old INIs/MCM
        // settings migrate safely, but Config::Load always publishes them as false.
        bool prefetchCellOnCrosshairDoor = false;
        int prefetchPollMs = 100;          // crosshair poll cadence
        int prefetchDoorCooldownMs = 8000; // don't re-fire same cell within this
        float prefetchDoorMaxDistance = 0.0f; // crosshair door: 0 = fire at any crosshair reach; >0 = only within N game units
        bool prefetchSelectiveAttach = false;

        // Exterior (gate) destination preload: cross-worldspace destinations only (Tamriel<->city
        // worldspaces), through a private ExteriorCellLoader so tasks never mix with the engine's,
        // and kept out of the live cell buffer until their worldspace is current (see
        // DoorPrefetchHook.cpp). Same-worldspace exteriors are always skipped. Local AE A/B: gates ~57% faster.
        bool prefetchExteriorCells = false;  // experimental, off unless the player turns it on
        // Load the models of the interior behind the door the player approaches or aims at, without loading the interior.
        bool prefetchInteriorModels = false;  // experimental, off unless the player turns it on
        // Preload alongside SSE Display Tweaks. On by default; 0 turns exterior preloading off when DT is present.
        bool prefetchIgnoreDisplayTweaks = true;
        // Arrival-grid radius around the destination cell; 2 = full uGrids window (the measured -60%), 0 = destination cell only (little benefit).
        int prefetchGridRadius = 2;
        // Unload preloaded cells this many ms after the player was last near their gate. 0 = keep them until the next load.
        int prefetchExteriorAbandonMs = 30000;
        // Proximity gate trigger (FO4 fTeleportPreloadDistance backport): fire the gate grid when the
        // player is within fPrefetchGateDistance of a cross-worldspace load door, no aim required —
        // occluded approaches (curved walkways, recessed gates) still preload. Exterior-only.
        bool prefetchGateProximity = true;
        float prefetchGateDistance = 4096.0f;  // FO4's default: one exterior cell width

        // Retired engine-linked interior override. Parsed for compatibility, always published
        // false, and forced off in the live game setting by the safety override.
        bool preloadLinkedInteriors = false;

        // Diagnostic (INI-only, AE 1.6.1170): ~1 Hz dump of the engine's linked-interior door-tracking
        // list and the TES interior-preload ring, for investigating bPreloadLinkedInteriors behavior.
        bool debugEngineDoorProbe = false;

        // Dry-run: run the full trigger chain (dwell, cooldown, resident/distance checks) and log a would-fire line, but never call the engine preload. Lets a CTD-prone modlist soak with the mechanism provably inert.
        bool prefetchLogOnly = false;
        // Dwell gate: destination cell must stay under the crosshair for this many consecutive polls before a preload fires (0/1 = fire on first hit). Kills accidental pan-fires; interior needs ~1s head start so a couple hundred ms of dwell costs nothing.
        int prefetchInteriorDwellPolls = 2;

        // Extended exterior-gate detection: an independent preload-only camera pick at a multiple
        // of the activation pick length, without changing actual activation reach. Interior
        // destinations are always ignored.
        bool prefetchExtendedRay = false;
        // Detection distance = fActivatePickLength * this; 0 = auto (22 flat = FO4 parity, 4 VR), or 1-64 to force.
        float prefetchRangeMult = 0.0f;

        void Load();

        // Worker/serving threads must read a stable copy. Load() publishes under the
        // same lock, avoiding a data race when the MCM is closed during gameplay.
        [[nodiscard]] Config Snapshot() const;

        static Config& Get()
        {
            static Config instance;
            return instance;
        }
    };
}
