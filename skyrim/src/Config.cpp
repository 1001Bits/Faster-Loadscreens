#include "PCH.h"
#include "Config.h"

#include <Windows.h>

#include <cerrno>
#include <filesystem>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>

namespace FasterLoadscreens
{
    namespace
    {
        constexpr const wchar_t* INI_REL_PATH = L"Data\\SKSE\\Plugins\\FasterLoadscreens.ini";
        // MCM Helper writes only the keys the user changed here; each key read prefers this file and falls back to the SKSE/Plugins INI. MCM enums are 0-based, so iLoopMode from this file needs a -1 offset.
        constexpr const wchar_t* MCM_INI_REL_PATH = L"Data\\MCM\\Settings\\FasterLoadscreens.ini";

        // Config::Load runs on the game thread; serving/poller threads take snapshots
        // under this lock. The lock is never acquired in a per-frame hook.
        std::mutex s_configMutex;

        std::string TrimStr(const std::string& s)
        {
            const size_t a = s.find_first_not_of(" \t\r\n");
            if (a == std::string::npos) {
                return {};
            }
            const size_t b = s.find_last_not_of(" \t\r\n");
            return s.substr(a, b - a + 1);
        }

        std::string MakeIniKey(std::string_view a_section, std::string_view a_key)
        {
            std::string result;
            result.reserve(a_section.size() + a_key.size() + 1);
            auto appendLower = [&](std::string_view a_text) {
                for (const unsigned char c : a_text) {
                    result.push_back(static_cast<char>(std::tolower(c)));
                }
            };
            appendLower(a_section);
            result.push_back('\x1f');
            appendLower(a_key);
            return result;
        }

        struct ParsedIni
        {
            std::unordered_map<std::string, std::string> values;
            bool present = false;
        };

        // Parse once per reload. The old per-key reader reopened and reparsed each
        // file for every setting (roughly one hundred synchronous opens with MCM).
        ParsedIni ParseIni(const std::filesystem::path& a_path)
        {
            ParsedIni result;
            std::ifstream f(a_path, std::ios::binary);
            if (!f) {
                return result;
            }
            result.present = true;
            std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            if (content.size() >= 3 && static_cast<unsigned char>(content[0]) == 0xEF &&
                static_cast<unsigned char>(content[1]) == 0xBB && static_cast<unsigned char>(content[2]) == 0xBF) {
                content.erase(0, 3);  // strip UTF-8 BOM
            }
            std::istringstream ss(content);
            std::string line, cur;
            while (std::getline(ss, line)) {
                const std::string t = TrimStr(line);
                if (t.empty() || t.front() == ';' || t.front() == '#') {
                    continue;
                }
                if (t.front() == '[') {
                    const auto e = t.find(']');
                    if (e != std::string::npos) {
                        cur = t.substr(1, e - 1);
                    }
                    continue;
                }
                const auto eq = t.find('=');
                if (eq == std::string::npos) {
                    continue;
                }
                const std::string key = TrimStr(t.substr(0, eq));
                if (key.empty()) {
                    continue;
                }
                std::string val = t.substr(eq + 1);
                const auto c = val.find(';');  // strip inline comment
                if (c != std::string::npos) {
                    val = val.substr(0, c);
                }
                // Last definition wins, matching normal INI behavior.
                result.values[MakeIniKey(cur, key)] = TrimStr(val);
            }
            return result;
        }

        // Both config files. MCM Helper writes only the keys the user changed, so it must LAYER over the SKSE INI (per-key overlay), not replace it — else the first MCM write silently drops every SKSE-INI-only key to the compile-time default.
        struct IniSources
        {
            ParsedIni mcm;
            ParsedIni skse;
            bool haveMcm = false;
        };

        IniSources GetIniSources()
        {
            // Relative to the CWD (game root) through the wide-path file APIs, so a game folder
            // outside the ANSI code page still resolves. Avoid GetPrivateProfile*, which resolves
            // relative paths against the Windows directory.
            IniSources s;
            s.skse = ParseIni(INI_REL_PATH);
            s.mcm = ParseIni(MCM_INI_REL_PATH);
            s.haveMcm = s.mcm.present;
            return s;
        }

        std::string ReadIniValue(const ParsedIni& a_ini, const char* a_section, const char* a_key)
        {
            const auto it = a_ini.values.find(MakeIniKey(a_section, a_key));
            return it != a_ini.values.end() ? it->second : std::string{};
        }

        // Per-key layered read: the MCM value wins when the key is present there; otherwise the SKSE INI value. a_fromMcm reports which file supplied it (needed for the MCM 0-based-enum offset on iLoopMode).
        std::string ReadLayered(const IniSources& s, const char* section, const char* key, bool& a_fromMcm)
        {
            if (s.haveMcm) {
                std::string v = ReadIniValue(s.mcm, section, key);
                if (!v.empty()) {
                    a_fromMcm = true;
                    return v;
                }
            }
            a_fromMcm = false;
            return ReadIniValue(s.skse, section, key);
        }

        int RInt(const IniSources& s, const char* section, const char* key, int def)
        {
            bool fromMcm = false;
            const std::string v = ReadLayered(s, section, key, fromMcm);
            if (v.empty()) {
                return def;
            }
            errno = 0;
            char* end = nullptr;
            const long n = std::strtol(v.c_str(), &end, 10);
            if (end == v.c_str() || *end != '\0' || errno == ERANGE ||
                n < std::numeric_limits<int>::min() || n > std::numeric_limits<int>::max()) {
                logger::warn("Invalid integer [{}] {}='{}'; using {}", section, key, v, def);
                return def;
            }
            return static_cast<int>(n);
        }

        bool RBool(const IniSources& s, const char* section, const char* key, bool def)
        {
            return RInt(s, section, key, def ? 1 : 0) != 0;
        }

        float RFloat(const IniSources& s, const char* section, const char* key, float def)
        {
            bool fromMcm = false;
            const std::string v = ReadLayered(s, section, key, fromMcm);
            if (v.empty()) {
                return def;
            }
            errno = 0;
            char* end = nullptr;
            const float f = std::strtof(v.c_str(), &end);
            if (end == v.c_str() || *end != '\0' || errno == ERANGE || !std::isfinite(f)) {
                logger::warn("Invalid float [{}] {}='{}'; using {}", section, key, v, def);
                return def;
            }
            return f;
        }
    }

    Config Config::Snapshot() const
    {
        std::lock_guard lock(s_configMutex);
        return *this;
    }

    void Config::Load()
    {
        // Always start from compile-time defaults: deleting a key should reset it, not
        // preserve the value from a previous reload. Publish only the fully clamped copy.
        Config next{};

        const IniSources s = GetIniSources();
        logger::info("Config source: {}", s.haveMcm ? "MCM (Data/MCM/Settings) layered over SKSE/Plugins INI"
                                                     : "SKSE/Plugins INI");

        next.benchmarkMode = RInt(s, "Benchmark", "iMode", next.benchmarkMode);
        if (next.benchmarkMode != 0) next.benchmarkMode = 1;
        next.fpsMeasureWindowMs = RInt(s, "Benchmark", "iFpsMeasureWindowMs", next.fpsMeasureWindowMs);
        if (next.fpsMeasureWindowMs < 0) next.fpsMeasureWindowMs = 0;
        if (next.fpsMeasureWindowMs > 60000) next.fpsMeasureWindowMs = 60000;

        // iLoopMode: -1/absent = auto (resolved below). MCM stores a 0-based enum;
        // shift it back only for MCM input (Auto=0, Off=1, Throttle=2, Freeze=3).
        {
            bool loopFromMcm = false;
            const std::string raw = ReadLayered(s, "LoadingScreen", "iLoopMode", loopFromMcm);
            next.loopMode = -1;
            if (!raw.empty()) {
                errno = 0;
                char* end = nullptr;
                const long n = std::strtol(raw.c_str(), &end, 10);
                if (end != raw.c_str() && *end == '\0' && errno != ERANGE &&
                    n >= std::numeric_limits<int>::min() && n <= std::numeric_limits<int>::max()) {
                    next.loopMode = static_cast<int>(n);
                } else {
                    logger::warn("Invalid integer [LoadingScreen] iLoopMode='{}'; using Auto", raw);
                }
            }
            if (loopFromMcm && next.loopMode >= 0) next.loopMode -= 1;
        }
        next.throttleMs = RInt(s, "LoadingScreen", "iThrottleMs", next.throttleMs);
        next.throttleMsVR = RInt(s, "LoadingScreen", "iThrottleMsVR", next.throttleMsVR);
        next.freezeAfterFrames = RInt(s, "LoadingScreen", "iFreezeAfterFrames", next.freezeAfterFrames);
        next.skipStartupScreen = RBool(s, "LoadingScreen", "bSkipStartupScreen", next.skipStartupScreen);
        next.displayTweaksMode = RInt(s, "LoadingScreen", "iDisplayTweaksMode", next.displayTweaksMode);
        next.upscalerAutoDisable = RBool(s, "LoadingScreen", "bUpscalerAutoDisable", next.upscalerAutoDisable);
        next.communityShadersCompileGuard = RBool(s, "LoadingScreen", "bCommunityShadersCompileGuard", next.communityShadersCompileGuard);
        next.inputManagerAutoDisable = RBool(s, "LoadingScreen", "bInputManagerAutoDisable", next.inputManagerAutoDisable);

        next.boostPriority = RBool(s, "Boost", "bBoostPriority", next.boostPriority);

        next.overrideFades = RBool(s, "Fades", "bOverrideFades", next.overrideFades);
        next.minSecondsForLoadFadeIn = RFloat(s, "Fades", "fMinSecondsForLoadFadeIn", next.minSecondsForLoadFadeIn);
        next.loadGameFadeSecs = RFloat(s, "Fades", "fLoadGameFadeSecs", next.loadGameFadeSecs);
        next.fadeToBlackFadeSeconds = RFloat(s, "Fades", "fFadeToBlackFadeSeconds", next.fadeToBlackFadeSeconds);
        next.fastTravelFadeSecs = RFloat(s, "Fades", "fFastTravelFadeSecs", next.fastTravelFadeSecs);
        next.autoDoorFadeSecs = RFloat(s, "Fades", "fAutoDoorFadeSecs", next.autoDoorFadeSecs);
        next.normalDoorFadeSecs = RFloat(s, "Fades", "fNormalDoorFadeSecs", next.normalDoorFadeSecs);
        next.normalDoorFadeWait = RFloat(s, "Fades", "fNormalDoorFadeWait", next.normalDoorFadeWait);

        next.postLoadUpdateTimeMS =
            RFloat(s, "Papyrus", "fPostLoadUpdateTimeMS", next.postLoadUpdateTimeMS);

        const bool legacyInteriorPrefetch =
            RBool(s, "Prefetch", "bPrefetchCellOnCrosshairDoor", next.prefetchCellOnCrosshairDoor);
        next.prefetchPollMs = RInt(s, "Prefetch", "iPrefetchPollMs", next.prefetchPollMs);
        next.prefetchDoorCooldownMs = RInt(s, "Prefetch", "iPrefetchDoorCooldownMs", next.prefetchDoorCooldownMs);
        // No longer MCM controls: a value saved by an old MCM must not override the INI key forever.
        IniSources skseOnly;
        skseOnly.skse = s.skse;
        next.prefetchDoorMaxDistance = RFloat(skseOnly, "Prefetch", "fPrefetchDoorMaxDistance", next.prefetchDoorMaxDistance);
        const bool legacySelectiveAttach =
            RBool(s, "Prefetch", "bPrefetchSelectiveAttach", next.prefetchSelectiveAttach);
        next.prefetchExteriorCells = RBool(s, "Prefetch", "bPrefetchExteriorCells", next.prefetchExteriorCells);
        next.prefetchInteriorModels = RBool(s, "Prefetch", "bPrefetchInteriorModels", next.prefetchInteriorModels);
        next.prefetchIgnoreDisplayTweaks = RBool(s, "Prefetch", "bPrefetchIgnoreDisplayTweaks", next.prefetchIgnoreDisplayTweaks);
        next.prefetchGridRadius = RInt(s, "Prefetch", "iPrefetchGridRadius", next.prefetchGridRadius);
        if (next.prefetchGridRadius < 0) next.prefetchGridRadius = 0;
        if (next.prefetchGridRadius > 2) next.prefetchGridRadius = 2;
        next.prefetchExteriorAbandonMs = RInt(s, "Prefetch", "iPrefetchExteriorAbandonMs", next.prefetchExteriorAbandonMs);
        if (next.prefetchExteriorAbandonMs < 0) next.prefetchExteriorAbandonMs = 0;
        next.prefetchGateProximity = RBool(s, "Prefetch", "bPrefetchGateProximity", next.prefetchGateProximity);
        next.prefetchGateDistance = RFloat(s, "Prefetch", "fPrefetchGateDistance", next.prefetchGateDistance);
        if (next.prefetchGateDistance < 0.0f) next.prefetchGateDistance = 0.0f;
        if (next.prefetchGateDistance > 16384.0f) next.prefetchGateDistance = 16384.0f;
        const bool legacyLinkedInteriors =
            RBool(s, "Prefetch", "bPreloadLinkedInteriors", next.preloadLinkedInteriors);
        next.prefetchLogOnly = RBool(skseOnly, "Prefetch", "bPrefetchLogOnly", next.prefetchLogOnly);
        next.debugEngineDoorProbe = RBool(s, "Prefetch", "bDebugEngineDoorProbe", next.debugEngineDoorProbe);
        next.prefetchInteriorDwellPolls = RInt(s, "Prefetch", "iPrefetchInteriorDwellPolls", next.prefetchInteriorDwellPolls);
        next.prefetchExtendedRay = RBool(s, "Prefetch", "bPrefetchExtendedRay", next.prefetchExtendedRay);
        next.prefetchRangeMult = RFloat(s, "Prefetch", "fPrefetchRangeMult", next.prefetchRangeMult);

        // These settings remain readable so existing INIs and MCM state do not become parse
        // errors, but both custom and native interior preloading reproduce a post-transition
        // render-list cycle. Publish an inert state and never let a live reload re-arm either path.
        next.prefetchCellOnCrosshairDoor = false;
        next.prefetchSelectiveAttach = false;
        next.preloadLinkedInteriors = false;
        static std::once_flag legacyInteriorWarning;
        std::call_once(legacyInteriorWarning, [&] {
            logger::warn(
                "Config safety: retired interior preload settings are ignored "
                "(bPrefetchCellOnCrosshairDoor={}, bPrefetchSelectiveAttach={}, "
                "bPreloadLinkedInteriors={}). Faster Loadscreens will not queue interior cells "
                "and will force bPreloadLinkedInteriors off; exterior gate prefetch remains available{}.",
                legacyInteriorPrefetch, legacySelectiveAttach, legacyLinkedInteriors,
                next.prefetchExtendedRay ? " (extended ray is exterior-only)" : "");
        });

        // Clamp to sane ranges (all on `next`, published atomically below).
        // loopMode -1/absent = auto: throttle on flat, OFF on VR (throttling the compositor-fed VR loop only judders).
        if (next.loopMode < 0) next.loopMode = REL::Module::IsVR() ? 0 : 1;
        else if (next.loopMode > 2) next.loopMode = 1;
        if (next.throttleMs < 1) next.throttleMs = 1;
        if (next.throttleMs > 1000) next.throttleMs = 1000;
        if (next.throttleMsVR < 0) next.throttleMsVR = 0;
        if (next.throttleMsVR > 100) next.throttleMsVR = 100;
        if (next.freezeAfterFrames < 1) next.freezeAfterFrames = 1;
        if (next.displayTweaksMode < 0 || next.displayTweaksMode > 2) next.displayTweaksMode = 2;

        if (next.overrideFades) {
            const auto avoidZero = [](float& value, const char* name) {
                if (value >= 0.0f && value < 0.0001f) {
                    logger::warn("Config: {}={} would be an exact zero; using 0.0001", name, value);
                    value = 0.0001f;
                }
            };

            avoidZero(next.minSecondsForLoadFadeIn, "fMinSecondsForLoadFadeIn");
            avoidZero(next.loadGameFadeSecs, "fLoadGameFadeSecs");
            avoidZero(next.fadeToBlackFadeSeconds, "fFadeToBlackFadeSeconds");
            avoidZero(next.fastTravelFadeSecs, "fFastTravelFadeSecs");
            avoidZero(next.autoDoorFadeSecs, "fAutoDoorFadeSecs");
            avoidZero(next.normalDoorFadeSecs, "fNormalDoorFadeSecs");
            avoidZero(next.normalDoorFadeWait, "fNormalDoorFadeWait");
        }

        if (next.prefetchPollMs < 16) next.prefetchPollMs = 16;
        if (next.prefetchPollMs > 2000) next.prefetchPollMs = 2000;
        if (next.prefetchDoorCooldownMs < 0) next.prefetchDoorCooldownMs = 0;
        if (next.prefetchDoorMaxDistance < 0.0f) next.prefetchDoorMaxDistance = 0.0f;  // 0 = no gate (widest); larger values not capped
        if (next.prefetchInteriorDwellPolls < 0) next.prefetchInteriorDwellPolls = 0;
        if (next.prefetchInteriorDwellPolls > 50) next.prefetchInteriorDwellPolls = 50;
        if (next.prefetchRangeMult <= 0.0f) {
            next.prefetchRangeMult = REL::Module::IsVR() ? 4.0f : 22.0f;  // 0 = auto: short on VR (re-stream visible in-headset); 22 flat = ~4000u, FO4's own door-preload distance (validated)
        } else if (next.prefetchRangeMult < 1.0f) {
            next.prefetchRangeMult = 1.0f;                                // never shorter than vanilla reach
        } else if (next.prefetchRangeMult > 64.0f) {
            next.prefetchRangeMult = 64.0f;
        }
        // Publish under the same lock used by worker-thread snapshots.
        {
            std::lock_guard lock(s_configMutex);
            *this = next;
        }

        logger::info("Config: benchmarkMode={} ({})", benchmarkMode,
            benchmarkMode == 0 ? "BASELINE — no speedups" : "full");
        logger::info("Config: loopMode={} throttleMs={} throttleMsVR={} "
                     "skipStartup={} dtMode={} boostPriority={} fpsMeasureWindowMs={}",
            loopMode, throttleMs, throttleMsVR,
            skipStartupScreen, displayTweaksMode, boostPriority, fpsMeasureWindowMs);
        logger::info("Config fades: override={} minLoadFadeIn={:.4f} loadGame={:.2f} fadeToBlack={:.2f} "
                     "fastTravel={:.2f} autoDoor={:.2f} door={:.2f} doorWait={:.2f} postLoadMS={:.1f}",
            overrideFades, minSecondsForLoadFadeIn, loadGameFadeSecs, fadeToBlackFadeSeconds,
            fastTravelFadeSecs, autoDoorFadeSecs, normalDoorFadeSecs, normalDoorFadeWait,
            postLoadUpdateTimeMS);
        logger::info("Config prefetch: interiorModels={} interior={} selective={} exterior={} gateProximity={} "
                     "gridRadius={} abandonMs={} linkedInteriors={} extendedRay={} logOnly={}",
            prefetchInteriorModels, prefetchCellOnCrosshairDoor, prefetchSelectiveAttach, prefetchExteriorCells,
            prefetchGateProximity, prefetchGridRadius, prefetchExteriorAbandonMs,
            preloadLinkedInteriors, prefetchExtendedRay, prefetchLogOnly);
    }
}
