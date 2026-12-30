#pragma once

#include <atomic>
#include <mutex>

namespace VRLoadingScreens
{
    class VRCompositorHelper
    {
    public:
        static bool Initialize();
        static void SuspendRendering(bool suspend);
        static void ClearSkybox();
        static bool IsInitialized() { return s_initialized.load(std::memory_order_acquire); }
        static bool IsVR() { return s_isVR; }
        static void* GetCompositor() { return s_compositor; }
        static void* GetD3D11Device() { return s_device.load(std::memory_order_acquire); }
        static void* GetVRSystem() { return s_vrSystem; }
        static void* GetBlackTexture() { return s_blackTexture; }
        // Publishes a renderer device and tears down every helper-owned object
        // tied to a replaced device. Returns true only for a real replacement
        // (an initial null->device publication is not a loss event).
        static bool SetDevice(REX::W32::ID3D11Device* dev);

        // DDS texture loading. Flat mode preserves BC1/BC3 compression and all
        // complete declared mips. VR normalizes the top mip to bounded,
        // overlay-safe RGBA8 on the below-normal background worker.
        // The 128-byte header is validated (VR also applies the decode size
        // caps) before any payload is read, and VR reads only the top mip.
        // shouldDefer is checked before opening/reading the file and immediately
        // before GPU resource creation, and is also polled during VR decode.
        // Returning true aborts this attempt without beginning the next expensive
        // phase, allowing LoadingMenu to take priority without waiting for it.
        using DDSWorkShouldDefer = bool(*)(void*);
        using DDSUploadTryBegin = bool(*)(void*);
        using DDSUploadEnd = void(*)(void*);
        static void* LoadDDSTexture(const std::string& filePath,
            DDSWorkShouldDefer shouldDefer = nullptr, void* deferContext = nullptr,
            DDSUploadTryBegin tryBeginUpload = nullptr,
            DDSUploadEnd endUpload = nullptr);
        static void ReleaseTexture(void* texture);

        // IVROverlay for background image + tip text
        static bool InitializeOverlay();
        // Opens the only interval in which Show* may publish custom loading
        // pixels. Native CLOSE closes this latch under the same mutex as every
        // publish, so a stale render update cannot re-show art.
        static void BeginLoadingPresentation();
        // Immediate black overlay to hide game content. Magenta instead while
        // [Diagnostics] bVRPresentationProbe is on, so its presence on screen
        // can be judged by eye.
        static bool ShowBlockerOverlay();
        // overlayMode: 0=HMD-relative, 1=World-locked, 2=Cinema
        static bool ShowBackgroundOverlay(void* d3dTexture, int overlayMode = 0, float alpha = 0.5f);
        // Replace only the texture/bounds of an already-visible background.
        // The accepted transform, width, alpha and visibility remain untouched.
        // forcePublish resends even an unchanged texture handle. OpenVR can
        // drop the submitted image across Fallout's synthetic self-MoveTo
        // LoadingMenu while our COM ownership remains valid.
        static bool UpdateBackgroundOverlayTexture(
            void* d3dTexture, bool forcePublish = false);
        static bool HideBackgroundOverlay();
        static bool HideBlockerOverlay();
        // Synchronously remove every custom overlay and skybox. Any failed Hide
        // is followed by Destroy and forgotten so custom pixels can never be
        // intentionally retained past Bethesda's boundary. Abort/fallback paths
        // use an instant scene-fade clear. The March-compatible normal reveal
        // also calls this once from the game thread after native rendering has
        // advanced underneath the retained artwork.
        // a_forceClearSceneFade=false clears the scene fade only if this helper
        // applied it (s_sceneFadeHeld), so an abort/fallback path cannot cancel
        // a FadeToColor that the engine itself issued.
        static void EndLoadingPresentationNow(
            float a_sceneFadeSeconds = 0.0f,
            bool a_reassertSceneFade = true,
            bool a_forceClearSceneFade = true);
        // Seal the publication latch (no further Show* publishes) while
        // leaving the currently shown overlays untouched. The manager owns the
        // bounded post-close hold and ends it with EndLoadingPresentationNow.
        static void SealLoadingPresentation();
        // SteamVR's grid-room alpha, or -1 if unreadable. Non-zero at a release
        // boundary means the compositor is still showing its app-hang
        // environment and whatever we uncover will be that, not the world.
        static float CurrentGridAlpha();

        // Compositor-level SCENE blackout (IVRCompositor::FadeToColor,
        // vtable[12]). This masks only the app-submitted scene layer; VR
        // overlays composite ABOVE it and stay fully visible - the original VR
        // build held this at alpha 1.0 for entire loads with its loading art on
        // screen.
        //
        // Restored from the original/committed v1.5 path after the later 2.x
        // refactor lost its effective use. It is the reason that path never
        // showed the end-of-load stale frame, and its absence is why fixes that
        // only moved overlay timing/ordering/sort-order could not work: hiding
        // an overlay is a binary reveal, and nothing about WHEN you flip it
        // changes WHAT is underneath at the instant you do.
        static bool ApplySceneFade(bool a_log = true);
        static void ClearSceneFade(float a_seconds);
        // Legacy fallback entry point. It now performs the same synchronous
        // removal as EndLoadingPresentationNow; no retained-eye handoff remains.
        static void BeginPostLoadingHandoff();
        static void CancelPostLoadingHandoff();

        // Overlay sort orders. Relative order (blocker behind bg behind tips)
        // is what our own compositing needs; the absolute magnitude is what
        // keeps the game's own title-screen overlays from drawing over the
        // black cover once the art is gone. Keep all three far above any
        // plausible game value.
        static constexpr std::uint32_t kBlockerSortOrder = 10000;
        static constexpr std::uint32_t kBgSortOrder = 10010;
        static constexpr std::uint32_t kTipsSortOrder = 10020;

        // Pixel-truth diagnostic for the release boundary (opt-in through
        // [Diagnostics] bVRPresentationProbe). EndLoadingPresentationNow
        // requests a cover-release burst whenever it retires custom overlays;
        // the Submit hook consumes it and samples the submitted eyes. The
        // one-step release has no separate art stage, so kEyeSampleArtRelease
        // is only decoded, never requested. Single-slot: a request that is
        // never consumed (the game stopped submitting) is overwritten by the
        // next one and costs nothing.
        static constexpr int kEyeSampleArtRelease = 1;
        static constexpr int kEyeSampleCoverRelease = 2;
        // Frames sampled from the reveal onward. Covers a 1-3 frame artifact
        // plus the settled frame to compare it against.
        static constexpr int kEyeSampleBurstFrames = 5;
        static void RequestEyeSample(int a_tag);
        static int ConsumeEyeSampleRequest();
        // Non-consuming read, for the LEFT eye: the right eye completes the
        // pair and consumes, so both halves of the same frame carry the same
        // tag and can be compared against each other.
        static int PeekEyeSampleRequest();
        // Main-loop world-lock keepalive. Re-sends the stored absolute pose
        // only after a failed send or once per kBgWorldPoseResendMs, not on
        // every tick.
        static void UpdateBackgroundOverlay();

        // Tips overlay. Nothing publishes it any more (mode 3 bakes the tips
        // into the background texture); the handle is still created and
        // hidden so a stale overlay can never outlive a load.
        static bool HideTipsOverlay();
        static bool IsTipsOverlayActive() { return s_tipsOverlayActive.load(std::memory_order_acquire); }
        static bool IsBackgroundOverlayActive() { return s_bgOverlayActive.load(std::memory_order_acquire); }
        static void UpdateLastKnownPose();    // cache HMD pose each frame (before loading)
        static bool GetCurrentPose(float outPose[3][4]); // get freshest HMD pose for Submit
        static bool IsOverlayInitialized() { return s_overlayInitialized.load(std::memory_order_acquire); }

        // MCM-configurable overlay settings
        static void SetBackgroundWidth(float width)
        {
            s_bgWidthSetting.store(width, std::memory_order_release);
        }

    private:
        // OpenVR Texture_t (matches openvr.h layout)
        struct VRTexture
        {
            void* handle;
            int   eType;       // 0 = TextureType_DirectX
            int   eColorSpace; // 1 = ColorSpace_Gamma
        };

        // OpenVR HmdMatrix34_t
        struct HmdMatrix34
        {
            float m[3][4];
        };

        // OpenVR TrackedDevicePose_t (matches openvr.h layout)
        struct TrackedDevicePose
        {
            HmdMatrix34 mDeviceToAbsoluteTracking;
            float vVelocity[3];
            float vAngularVelocity[3];
            int eTrackingResult;
            bool bPoseIsValid;
            bool bDeviceIsConnected;
        };

        // IVRCompositor vtable function pointer types (x64)
        using GetTrackingSpaceFn = int(*)(void*);
        using GetLastPosesFn = int(*)(void*, TrackedDevicePose*, std::uint32_t, TrackedDevicePose*, std::uint32_t);
        using SuspendRenderingFn = void(*)(void*, bool);
        using SetSkyboxOverrideFn = int(*)(void*, const VRTexture*, unsigned int);
        using ClearSkyboxOverrideFn = void(*)(void*);
        // IVRCompositor::GetCurrentGridAlpha, vtable[15]. Read-only.
        using GetGridAlphaFn = float(*)(void*);
        // IVRCompositor::FadeToColor, vtable[12]. Signature taken verbatim from
        // the original VR release (924a5f79 src/VRCompositorHelper.h:71).
        using FadeToColorFn =
            void(*)(void*, float, float, float, float, float, bool);

        // IVRSystem vtable function pointer type (x64)
        // void GetDeviceToAbsoluteTrackingPose(ETrackingUniverseOrigin, float, TrackedDevicePose*, uint32_t)
        using GetDeviceToAbsTrackingPoseFn = void(*)(void*, int, float, TrackedDevicePose*, std::uint32_t);

        // IVRSystem vtable[2]: GetProjectionRaw(EVREye, float*, float*, float*, float*)
        using GetProjectionRawFn = void(*)(void*, int, float*, float*, float*, float*);

        // IVRSystem vtable[4]: HmdMatrix34_t GetEyeToHeadTransform(EVREye)
        // x64 MSVC ABI for a MEMBER function returning a struct by value:
        // `this` stays in RCX and the hidden return pointer goes in RDX (it
        // is first only for free functions); RAX returns that pointer.
        // Effective signature: HmdMatrix34*(void* this, HmdMatrix34* ret, int eye)
        using GetEyeToHeadTransformFn = HmdMatrix34*(*)(void* self, HmdMatrix34* ret, int eye);

        // IVROverlay_018 vtable function pointer types (x64)
        // vtable[0]: FindOverlay(const char* key, VROverlayHandle_t* handle)
        using OVR_FindOverlayFn = int(*)(void*, const char*, std::uint64_t*);
        using OVR_CreateOverlayFn = int(*)(void*, const char*, const char*, std::uint64_t*);
        using OVR_DestroyOverlayFn = int(*)(void*, std::uint64_t);
        using OVR_SetAlphaFn = int(*)(void*, std::uint64_t, float);
        using OVR_SetSortOrderFn = int(*)(void*, std::uint64_t, std::uint32_t);
        using OVR_SetWidthFn = int(*)(void*, std::uint64_t, float);
        using OVR_SetTransformAbsFn = int(*)(void*, std::uint64_t, int, const HmdMatrix34*);
        using OVR_SetTransformDevRelFn = int(*)(void*, std::uint64_t, std::uint32_t, const HmdMatrix34*);
        using OVR_ShowFn = int(*)(void*, std::uint64_t);
        using OVR_HideFn = int(*)(void*, std::uint64_t);
        using OVR_SetTextureFn = int(*)(void*, std::uint64_t, const VRTexture*);
        using OVR_SetTextureBoundsFn = int(*)(void*, std::uint64_t, const float*);  // float[4]: uMin,vMin,uMax,vMax
        using OVR_SetOverlayFlagFn = int(*)(void*, std::uint64_t, int, bool);       // (handle, VROverlayFlags, enabled)
        using OVR_SetTexelAspectFn = int(*)(void*, std::uint64_t, float);           // (handle, aspect) — width/height ratio per texel

        // HMD pose helper (prefers IVRSystem non-blocking, falls back to IVRCompositor)
        static bool GetHMDPose(HmdMatrix34& outPose);
        static bool CreateBlackTextureLocked();
        static void DestroyOverlayHandlesLocked(bool destroy);
        // CreateOverlay that recovers a handle orphaned by an earlier failed
        // Hide+Destroy: our handle was forgotten but OpenVR still owns the key,
        // so a plain create would fail with KeyInUse forever.
        static int CreateOrRecoverOverlayLocked(
            const char* key, const char* name, std::uint64_t& handle);

        // Runtime detection
        static inline bool s_isVR = false;

        // Compositor state
        static inline std::atomic<bool> s_initialized{ false };
        static inline std::mutex s_initializeMutex;
        static inline void* s_compositor = nullptr;
        static inline GetTrackingSpaceFn s_getTrackingSpace = nullptr;
        static inline GetLastPosesFn s_getLastPoses = nullptr;
        static inline SuspendRenderingFn s_suspendRendering = nullptr;
        static inline SetSkyboxOverrideFn s_setSkyboxOverride = nullptr;
        static inline ClearSkyboxOverrideFn s_clearSkyboxOverride = nullptr;
        static inline GetGridAlphaFn s_getGridAlpha = nullptr;
        static inline FadeToColorFn s_fadeToColor = nullptr;
        // Set only by ApplySceneFade, cleared only by ClearSceneFade. Its one
        // job is to guarantee the scene can never be left permanently black.
        static inline std::atomic<bool> s_sceneFadeHeld{ false };

        // IVRSystem state (for non-blocking pose queries)
        // NOTE: we deliberately do NOT bind or call GetProjectionRaw /
        // GetEyeToHeadTransform (see the note in Initialize()).
        static inline void* s_vrSystem = nullptr;
        static inline GetDeviceToAbsTrackingPoseFn s_getDeviceToAbsTrackingPose = nullptr;

        static inline std::mutex s_poseMutex;           // cached HMD pose

        // D3D11 device (stored during Initialize for texture creation)
        // The renderer owns the device. Atomic publication makes the lazy flat-mode
        // handoff race-free; LoadDDSTexture takes a temporary COM reference before
        // doing asynchronous file I/O / resource creation.
        static inline std::atomic<REX::W32::ID3D11Device*> s_device{ nullptr };
        static inline std::mutex s_deviceMutex;

        // Black D3D11 texture for skybox fallback
        static inline void* s_blackTexture = nullptr;
        // Magenta twin of s_blackTexture, published on the blocker only while
        // the diagnostic probe is enabled. Makes "is the cover on screen"
        // answerable by eye, which black never can be.
        static inline void* s_debugCoverTexture = nullptr;

        // IVROverlay state
        static inline std::atomic<bool> s_overlayInitialized{ false };
        static inline std::recursive_mutex s_overlayMutex;
        static inline bool s_loadingPresentationOpen = false; // under s_overlayMutex
        static inline void* s_overlay = nullptr;
        static inline std::uint64_t s_bgOverlayHandle = 0;
        static inline std::uint64_t s_blockerOverlayHandle = 0;
        static inline std::uint64_t s_tipsOverlayHandle = 0;
        static inline std::atomic<bool> s_blockerOverlayActive{ false };
        // Pending pre-scrub eye samples (see RequestEyeSample). A burst, not a
        // single shot: the first attempt sampled one frame and landed 41 ms
        // (roughly four frames) after the release, because the request is only
        // consumed on the next right-eye submit. A flash is one to three
        // frames, so a single late sample can report the settled world and
        // miss the artifact entirely.
        static inline std::atomic<int> s_eyeSampleRequest{ 0 };
        static inline std::atomic<int> s_eyeSampleRemaining{ 0 };
        // Displayed-texture ownership (both under s_overlayMutex). OpenVR takes
        // no reference on a texture handed to SetOverlayTexture, and the
        // post-close hold keeps an overlay visible after the manager has already
        // retired its own copy, so the helper holds one reference on whatever it
        // has published until that overlay is actually hidden.
        static inline void* s_bgShownTexture = nullptr;
        static inline void* s_tipsShownTexture = nullptr;
        static void RetainShownTexture(void*& slot, void* texture);
        static inline std::atomic<bool> s_tipsOverlayActive{ false };

        // World-locked overlay state
        static inline std::atomic<bool> s_bgOverlayActive{ false };
        static inline std::atomic<bool> s_bgWorldPoseValid{ false };
        static inline std::atomic<int> s_overlayMode{ 0 };
        static inline int s_updateLogCounter = 0;
        static inline HmdMatrix34 s_bgWorldPose = {};       // background world-space pose
        // steady_clock tick at which UpdateBackgroundOverlay next re-sends
        // s_bgWorldPose; 0 = at the next tick (never sent, or the last send
        // failed). Every accepted send pushes it out by kBgWorldPoseResendMs.
        // Read lock-free so an idle main-loop tick skips s_overlayMutex.
        static inline std::atomic<std::int64_t> s_bgWorldPoseResendAtTicks{ 0 };
        static constexpr int kBgWorldPoseResendMs = 500;

        // Cached pre-loading HMD pose (updated every frame, used when loading starts)
        static inline HmdMatrix34 s_lastKnownPose = {};
        static inline std::atomic<bool> s_hasLastKnownPose{ false };

        // MCM-configurable overlay settings
        static inline std::atomic<float> s_bgWidthSetting{ 10.0f };

        // IVROverlay_018 function pointers
        static inline OVR_FindOverlayFn s_ovrFindOverlay = nullptr;
        static inline OVR_CreateOverlayFn s_ovrCreateOverlay = nullptr;
        static inline OVR_DestroyOverlayFn s_ovrDestroyOverlay = nullptr;
        static inline OVR_SetAlphaFn s_ovrSetAlpha = nullptr;
        static inline OVR_SetSortOrderFn s_ovrSetSortOrder = nullptr;
        static inline OVR_SetWidthFn s_ovrSetWidth = nullptr;
        static inline OVR_SetTransformAbsFn s_ovrSetTransformAbs = nullptr;
        static inline OVR_SetTransformDevRelFn s_ovrSetTransformDevRel = nullptr;
        static inline OVR_ShowFn s_ovrShow = nullptr;
        static inline OVR_HideFn s_ovrHide = nullptr;
        static inline OVR_SetTextureFn s_ovrSetTexture = nullptr;
        static inline OVR_SetTextureBoundsFn s_ovrSetTextureBounds = nullptr;
        static inline OVR_SetOverlayFlagFn s_ovrSetOverlayFlag = nullptr;
        static inline OVR_SetTexelAspectFn s_ovrSetTexelAspect = nullptr;
    };
}
