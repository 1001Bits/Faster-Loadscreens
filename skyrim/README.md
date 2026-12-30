# Faster Loadscreens (Skyrim SE / AE / VR)

Current release: **1.6.3**

Faster Loadscreens is an SKSE plugin that reduces CPU contention from Skyrim's
cosmetic loading-screen render loop. Version 1.0.5 adds Skyrim 1.7.99 support
and fixes a reproduced post-load renderer freeze; version 1.0.5.1 adds Skyrim
1.7.104. Version 1.6.0 makes city-gate preloading safe and lets it work the first
time a gate is approached. Version 1.6.1 stops preloading from opening extra copies
of plugin files, which exhausted file handles on large load orders, and turns
both preloads off by default. Version 1.6.2 installs the preload hooks only once a preload is switched on, so startup and the main menu are left untouched otherwise. Version 1.6.3 hardens startup and main-menu stability by leaving the initial startup loading screen unthrottled by default, installing lazy preload hooks only on the main thread after entering a game world, expanding PureDark Skyrim Upscaler AIO/FG detection, and synchronizing game-setting writes. The 1.0.5 fix is deliberately narrow: unsupported interior-cell
preloading is retired, while loading-loop modes, fade controls, the priority
option, and the separate exterior-gate preloader remain available.

The single CommonLibSSE-NG DLL supports:

| Runtime | Version | Notes |
|---|---|---|
| Skyrim SE | 1.5.97 | Steam, pre-Anniversary runtime |
| Skyrim AE | 1.6.1170 | Steam |
| Skyrim AE | 1.6.1179 | GOG |
| Skyrim AE | 1.7.99 | Steam; loading-loop and exterior-preload support implemented, live smoke test still pending |
| Skyrim AE | 1.7.104 | Steam; loading-loop hooks and the exterior-gate preloader verified in game on the retail runtime |
| Skyrim VR | 1.4.15 | Loading-loop mode defaults to Off |

SKSE matching the installed game runtime is required: SKSE64 2.3.0 for Skyrim
1.7.99 and SKSE64 2.3.1 for 1.7.104. The plugin validates every runtime-specific
hook target before installing it, and an unrecognized or repacked build simply
leaves the feature off. The Address Library file matching the runtime is
required on every runtime, because CommonLibSSE-NG loads it during plugin
initialization; if it is missing the plugin logs that and stays off. All hook
targets are hardcoded per runtime and checked against their expected instruction
bytes. A target another mod has already patched is reported in the log with that
mod's name and chained.

## What it does

While a load runs, Skyrim has a serving thread repeatedly render the animated
loading screen. That cosmetic work competes with the loader for CPU time and the
renderer lock used to upload streamed assets. Faster Loadscreens can yield that
serving thread after each cosmetic frame, leaving the screen animated while
giving the loader more opportunity to run.

The supported loading-loop choices are:

- **Auto** — Throttle on flat Skyrim and Off on Skyrim VR. Recommended.
- **Off** — do not alter the loading-screen loop.
- **Throttle** — keep the loading screen animated while yielding its serving
  thread.
- **Freeze** — on flat Skyrim, stop the cosmetic render loop after a few frames.
  This is the fastest/static-screen option; VR retains throttled behavior.

The former crosshair interior preloader and Skyrim's
`bPreloadLinkedInteriors` override are retired in 1.0.5. Both custom interior
variants and the native linked-interior setting independently reproduced the
same Riften Prison post-load freeze. Legacy interior values are accepted for
migration but ignored, and the native setting is forced off.

Exterior city-gate preloading and the interior model warm-up are experimental
options. Both are supported on all supported runtimes, are **off in the packaged
profile** since 1.6.1, and can be turned on from the Preloading MCM page. Its tasks
run in a private loader so they can never block or be mistaken for the engine's
own cell loads, and finished cells stay out of the live cell buffer until their
worldspace is the current one. The worldspace is set up before any of its cells
load, and only the nearest gate in range is preloaded. Scripts are not told about
a held cell: its `OnLoad` and `OnCellLoad` events are delivered when the player
arrives, and dropped if the player never does. Cells that end up unused are
unloaded after the player leaves the gate, or at the next load.

Fade overrides remain optional and are **off in the packaged profile**. Enabling
them applies the following fast profile:

| Setting | Fast profile | Compatibility value |
|---|---:|---:|
| Minimum load fade-in | 1.50 s | 1.50 s |
| Load-game fade | 0.10 s | 0.50 s |
| Fade to black | 0.10 s | 0.50 s |
| Fast-travel fade | 0.10 s | 0.50 s |
| Auto-door fade | 0.10 s | 0.25 s |
| Normal-door fade | 0.10 s | 0.50 s |
| Normal-door wait | 0.01 s | 0.05 s |

The slower values are a compatibility profile for mods that change equipment,
models, or conditions across load doors. They are not required to fix the
Riften renderer loop reproduced during this investigation.

The Papyrus post-load setting remains available. Its packaged value is `-1`,
which leaves Skyrim or another mod's value untouched. Skyrim's normal value is
500 ms; values such as 1 ms are advanced tuning and may expose timing-sensitive
scripts.

An optional process-priority boost remains off by default. Every load is timed
in:

```text
Documents\My Games\Skyrim Special Edition\SKSE\FasterLoadscreens.log
```

Skyrim VR uses its corresponding `My Games\Skyrim VR` directory, and GOG uses
`My Games\Skyrim Special Edition GOG`.

## Install

Install the release ZIP with a mod manager. For a manual installation, place the
six game files at these Data-relative paths:

```text
Data\FasterLoadscreens.esp
Data\MCM\Config\FasterLoadscreens\config.json
Data\MCM\Config\FasterLoadscreens\settings.ini
Data\SEQ\FasterLoadscreens.seq
Data\SKSE\Plugins\FasterLoadscreens.dll
Data\SKSE\Plugins\FasterLoadscreens.ini
```

`SEQ\FasterLoadscreens.seq` is required so `FLS_ConfigMenuQuest` starts when the
plugin is first installed and the MCM can register. The archive also includes
`LICENSE` and `THIRD_PARTY_NOTICES.md` as documentation.

Requirements:

- SKSE/SKSEVR matching the game runtime (SKSE64 2.3.0 for Skyrim 1.7.99,
  SKSE64 2.3.1 for Skyrim 1.7.104).
- Address Library matching the game runtime (for example
  `versionlib-1-7-104-0.bin` on Skyrim 1.7.104).
- MCM Helper only if configuration through the in-game MCM is desired.

## Updating from 1.0.4 or 1.0.4.1

Version 1.0.4.1 was the SEQ-only packaging hotfix. Version 1.0.5 changes runtime
support and retires interior-cell preloading. Version 1.0.5.1 adds Skyrim
1.7.104 support and ships as a complete standalone archive containing the ESP,
SEQ, MCM files, DLL and INI. It can be installed fresh or over an older release.

MCM Helper stores user choices separately in
`Data\MCM\Settings\FasterLoadscreens.ini`. Those saved choices can survive a mod
upgrade and override packaged INI values. After installing 1.0.5:

1. Open the Faster Loadscreens MCM and select **Auto**, **Off**, **Throttle**, or
   **Freeze**. Freeze is for users who prefer the fastest static loading screen.
2. Old crosshair/selective interior values are ignored. The plugin also forces
   Skyrim's `bPreloadLinkedInteriors` setting off. Exterior city-gate preloading
   remains available as a separate experimental option.
3. Leave the Papyrus post-load value at `-1` unless deliberately tuning it.
4. Use the compatibility fade values above if a transition-time outfit or model
   swap mod is unstable.
5. Fully exit Skyrim to the desktop and launch it again.

Turning the fade override off restores the game's original fade values at the
next Journal close or load. Obsolete prefetch keys left in an older MCM
settings file cannot re-enable the retired interior code path.

## Freeze or crash troubleshooting

For a screen freeze, door-transition crash, or sound-continuing visual stall:

1. Confirm that version 1.0.5 and the matching Address Library are installed.
2. Confirm the log reports interior preload retired and shows the expected
   exterior-gate status.
3. For further isolation, turn exterior city-gate preloading, fade overrides,
   Freeze, and process-priority boost off; leave Papyrus post-load timing at
   `-1`.
4. Fully exit Skyrim and restart before retesting the same door.
5. If the issue remains, provide `FasterLoadscreens.log`, the crash log or hang
   dump, the exact game runtime, and the affected door/location.

The reproduced Riften Prison freeze was a renderer busy-loop, not a script
backlog. A full hang dump showed a 27-node circular `BSRenderPass` list made from
the jail's room geometry. Controlled tests held Throttle, 0.1-second fades, a
1 ms Papyrus value, and priority-off constant: no prefetch passed; both custom
interior preload modes froze; native linked-interior preload froze; and
exterior-only prefetch passed the repeated intended-gate transition test. Freeze
mode was not active in the failing runs. Exterior preloading is retained as a
separate experimental feature; the short gate test does not establish every
walk-away, fast-travel, save-load, or VR circumstance.

This establishes the cause for the reproduced setup, not every user CTD.
Changing only a packaged INI may also appear ineffective because MCM Helper's
`Data\MCM\Settings\FasterLoadscreens.ini` overrides it per key. Version 1.0.5
ignores persisted interior-preload keys in code.

Mods that change equipment during load-door transitions may need more visual
transition time. Disable fade overrides or use the compatibility values above;
that is a separate timing workaround, not the cause of the reproduced renderer
cycle.

## Compatibility

- **SSE Display Tweaks:** supported through the animated neutralize behavior;
  the serving thread can yield without changing the in-game FPS limit. Exterior
  gate preloading works alongside it; `bPrefetchIgnoreDisplayTweaks=0` turns
  gate preloading off when Display Tweaks is installed.
- **Input Manager:** the loading-loop intervention is disabled when it is
  detected, because the throttle triggers a crash in it;
  `bInputManagerAutoDisable=0` overrides that.
- **Disk Cache Enabler / Faster Decompression / Faster Cell Lookup:**
  complementary; those mods primarily affect I/O or lookup work.
- **Skyrim Upscaler:** loading-loop manipulation is disabled when a known
  incompatible upscaler module is detected.
- **Community Shaders:** a cold shader-cache guard leaves the loop untouched
  for the startup screen and the first load.

## Building

```powershell
$env:VCPKG_ROOT = "C:\vcpkg"
cmake -B build -S . -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
python -B tools/validate_addrlib_mappings.py
```

The CTest regressions verify that the pinned CommonLib classifies every 1.7
build as AE, and that the audited stable IDs resolve to the expected offsets in
the 1.7.99 and 1.7.104 databases. The Python validator parses the real 1.6.1170
format-2 and the 1.7.99/1.7.104 format-5 Address Library files in
tests/fixtures and asserts all audited stable-ID/RVA pairs.

The DLL is produced at `build\Release\FasterLoadscreens.dll`. After the DLL has
been staged into `package`, build the validated release archive with:

```powershell
pwsh -File tools\Build-Release.ps1
```

The release builder refuses to overwrite an existing `release\<version>` directory
and includes the pinned dependency license/source notices.

## License

Faster Loadscreens' own mod code is MIT licensed. CommonLibSSE-NG 6.6.3 is
GPL-3.0-or-later with modding/linking exceptions that permit the mod code to
retain its own license. Third-party source, exceptions, and license information
are recorded in `THIRD_PARTY_NOTICES.md` and shipped with the release.
