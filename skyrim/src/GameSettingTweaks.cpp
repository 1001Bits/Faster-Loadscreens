#include "PCH.h"
#include "GameSettingTweaks.h"
#include "Config.h"

#include <mutex>
#include <string>
#include <unordered_map>

namespace FasterLoadscreens
{
    namespace
    {
        RE::Setting* FindSetting(const char* a_name)
        {
            if (auto* ini = RE::INISettingCollection::GetSingleton()) {
                if (auto* setting = ini->GetSetting(a_name)) {
                    return setting;
                }
            }
            if (auto* pref = RE::INIPrefSettingCollection::GetSingleton()) {
                if (auto* setting = pref->GetSetting(a_name)) {
                    return setting;
                }
            }
            return nullptr;
        }

        // The value each setting had before our first write, so turning a tweak off really restores
        // it mid-session instead of leaving our last value in place until a restart. Guarded by a
        // mutex because Apply() runs from both kDataLoaded (InitTESThread) and MenuWatcher (main thread).
        std::mutex s_tweaksMutex;
        std::unordered_map<std::string, float> s_originalValues;

        void RestoreFloat(const char* a_name)
        {
            const auto it = s_originalValues.find(a_name);
            if (it == s_originalValues.end()) {
                return;
            }
            if (auto* setting = FindSetting(a_name)) {
                logger::info("  {} : {:.4f} -> {:.4f} (restored)", a_name, setting->data.f, it->second);
                setting->data.f = it->second;
            }
            s_originalValues.erase(it);
        }

        void SetFloat(const char* a_name, float a_value)
        {
            if (a_value < 0.0f) {
                RestoreFloat(a_name);  // configured to leave vanilla
                return;
            }
            if (auto* setting = FindSetting(a_name)) {
                const float old = setting->data.f;
                if (old == a_value) {
                    return;
                }
                s_originalValues.try_emplace(a_name, old);
                setting->data.f = a_value;
                logger::info("  {} : {:.4f} -> {:.4f}", a_name, old, a_value);
            } else {
                logger::warn("  {} : setting not found", a_name);
            }
        }

        constexpr const char* kFadeSettings[] = {
            "fMinSecondsForLoadFadeIn:Interface", "fLoadGameFadeSecs:General", "fFadeToBlackFadeSeconds:Interface",
            "fFastTravelFadeSecs:General", "fAutoDoorFadeSecs:General", "fNormalDoorFadeSecs:General",
            "fNormalDoorFadeWait:General"
        };

        void ForceFalse(const char* a_name)
        {
            if (auto* setting = FindSetting(a_name)) {
                if (setting->GetBool()) {
                    setting->SetBool(false);
                    logger::warn("  {} : true -> false (interior preload safety override)", a_name);
                }
            } else {
                logger::warn("  {} : setting not found; interior preload safety override unavailable", a_name);
            }
        }

    }

    void GameSettingTweaks::Apply()
    {
        std::lock_guard lock(s_tweaksMutex);
        const Config cfg = Config::Get().Snapshot();
        // This is a safety invariant, not a speed tweak: both native and custom interior preload
        // reproduced the same post-transition render-list cycle. Keep it enforced even in baseline.
        ForceFalse("bPreloadLinkedInteriors:General");
        if (cfg.benchmarkMode == 0) {
            for (const auto* name : kFadeSettings) {
                RestoreFloat(name);
            }
            RestoreFloat("fPostLoadUpdateTimeMS:Papyrus");
            logger::info("Baseline mode: game setting tweaks NOT applied");
            return;
        }
        logger::debug("Applying game setting tweaks");

        // Fade durations are gated on bOverrideFades so users on heavy modlists can keep their own
        // fades (set it off) instead of being pinned to ours. Off = we never touch any fade setting.
        if (cfg.overrideFades) {
            SetFloat("fMinSecondsForLoadFadeIn:Interface", cfg.minSecondsForLoadFadeIn);
            SetFloat("fLoadGameFadeSecs:General", cfg.loadGameFadeSecs);
            SetFloat("fFadeToBlackFadeSeconds:Interface", cfg.fadeToBlackFadeSeconds);
            SetFloat("fFastTravelFadeSecs:General", cfg.fastTravelFadeSecs);
            SetFloat("fAutoDoorFadeSecs:General", cfg.autoDoorFadeSecs);
            SetFloat("fNormalDoorFadeSecs:General", cfg.normalDoorFadeSecs);
            SetFloat("fNormalDoorFadeWait:General", cfg.normalDoorFadeWait);
        } else {
            for (const auto* name : kFadeSettings) {
                RestoreFloat(name);
            }
            logger::info("  fade overrides OFF (bOverrideFades=0) — leaving vanilla/modlist fade durations");
        }

        SetFloat("fPostLoadUpdateTimeMS:Papyrus", cfg.postLoadUpdateTimeMS);
    }
}
