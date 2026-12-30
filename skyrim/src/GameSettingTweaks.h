#pragma once

namespace FasterLoadscreens
{
    // Applies the INI-setting levers that shorten every load by a fixed amount: the fade durations (fMinSecondsForLoadFadeIn, fLoadGameFadeSecs, door/fast-travel fades).
    // fPostLoadUpdateTimeMS:Papyrus (post-load script catch-up) is optional and off by default for script-heavy modlists.
    // Values are read live from the Setting objects so runtime writes take effect on the next load, and config values < 0 leave the vanilla setting untouched.
    class GameSettingTweaks
    {
    public:
        // Call at kDataLoaded (collections exist) and again after loads to re-assert fades/Papyrus against other mods resetting values.
        static void Apply();
    };
}
