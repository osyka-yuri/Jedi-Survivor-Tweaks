# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/),
and this project adheres to [Semantic Versioning](https://semver.org/).

## [Unreleased]

## [1.7.0] - 2026-12-23

### Added

- **DualSense Edge support** — added opt-in `[DualSenseEdgeFix] Enabled` (off by default, takes effect on launch) for native DualSense Edge support without Steam Input. Connect via USB with Steam Input disabled for adaptive triggers and haptics.

### Changed

- **Self-contained release builds** — release downloads no longer require external Visual C++ runtime DLLs, improving compatibility on Windows systems with older runtimes and under Wine/Proton.

### Fixed

- **ReShade overlay labels** — fixed unsafe handling of empty or non-terminated UI text labels.
- **Pattern scanning** — fixed a case where shorter patterns near the end of a search region could be skipped.
- **Shutdown and error handling** — improved hook rollback cleanup and fallback error logging during shutdown.

## [1.6.0] - 2026-09-27

### Added

- **Depth of Field and Motion Blur** — added `[DepthOfField] Enabled` and `[MotionBlur] Enabled` settings and ReShade switches. Both are on by default.
- **Film Grain** — added `[FilmGrain] Enabled` and a ReShade switch. It is off by default. Vignette must be on for Film Grain to take effect; the chosen Film Grain setting is remembered while Vignette is off. Some scenes may still show no visible grain.

### Fixed

- **ReShade graphics controls** — a change that fails immediately no longer affects subsequent edits.

## [1.5.2] - 2026-09-07

### Added

- **ReShade overlay log export** — added a **Copy Log to Clipboard** button and log status indicator in the overlay footer, making it easy to capture diagnostics even when disk access is restricted.

### Fixed

- **Startup in write-protected game directories** — failing to create `JediSurvivorTweaks.log` (e.g. when installed in `C:\Program Files` without administrator rights) no longer prevents the mod from loading. All tweaks and hooks now initialize normally using fallback in-memory logging.

## [1.5.1] - 2026-08-12

### Fixed

- **Streaming Pool Auto** now locks the exact pool size selected by the game. If the value cannot be read or is invalid, Auto uses a **2.00 GiB** fallback for the current session without changing the saved setting or switching to Manual.
- Graphics and performance settings applied at startup are restored if the game overrides them during the first 15 seconds.

## [1.5.0] - 2026-08-03

### Added

- **Max FPS control** — an optional frame-rate limit from 0 to 300, configurable in the INI and ReShade panel. A value of 0 removes the limit.
- The ReShade panel now shows when a setting is still being applied or could not be applied.

### Changed

- **Console variables are now updated through Unreal Engine's `IConsoleVariable` interface** instead of being written directly to memory.
- **Console-variable settings now wait until the game finishes loading its own settings**, preventing late startup initialization from overwriting the mod's values.
- **Interpolated Rendering is now opt-in** and disabled by default. When disabled at startup, it leaves the game's existing setting untouched.
- **Streaming Pool Auto** now waits for the game to select its pool size before locking the final safe value.
- Configuration loading and saving are more robust: invalid values fall back to documented defaults without risking the existing INI.
- Version-dependent settings remain disabled on unsupported game builds instead of being applied unsafely.

### Fixed

- Rejected live changes are no longer saved to the INI.
- Dedicated tweak settings now take precedence over duplicate `[CVars]` entries without blocking unrelated custom variables.

## [1.4.2] - 2026-07-24

### Fixed
- **ReShade overlay:** checkboxes for disabled tweaks (`Enabled = false` in the INI) no longer appear checked on launch.

## [1.4.1] - 2026-07-15

### Fixed
- **StreamingPoolFix Auto** now reliably prefers a valid `r.Streaming.PoolSize` whether enabled at startup or later, then a safe streaming-path sample or VRAM-capped fallback.
- Adapter identity churn and implausibly small dedicated-memory reports no longer collapse the safe streaming-pool limit.

## [1.4.0] - 2026-07-15

### Added
- **StreamingPoolFix Auto mode** — single key `PoolSizeGB`:
  - **`auto`** (shipped default) freezes the pool at the first valid engine size (exact engine MiB and/or streaming-path bytes). Timeout (~30 s) falls back to **2.0 GiB**, capped by the active GPU policy.
  - **Number** (e.g. `2.0`) locks manually. All locks use a dynamic maximum of **70% of the physical dedicated VRAM** of the GPU selected by the game (24 GiB → 16.8 GiB). The existing `PoolSizeGB` key/UI label remains compatible; internal conversions are exact MiB/GiB.
  - Overlay: **Auto** checkbox persists `PoolSizeGB=auto` / a number; slider when manual. Returning to manual during the same session restores the prior manual size.
  - GPU-aware policy follows the adapter selected by the game. ReShade reports it from the current D3D12 device; ASI adds an early normal/delay-import observer for `D3D12CreateDevice`, including later device recreation. A late-loaded ReShade add-on recovers the current device on the next present.
  - DXGI probing is asynchronous and retries transient failures. Unknown, UMA, and software adapters retain the legacy **12.0 GiB** ceiling rather than guessing another GPU.

### Changed
- **StreamingPoolFix is enabled by default** (was opt-in). Set `Enabled = false` to turn it off.
- **StreamingPoolFix internals** now use a single typed policy/controller state and a named C++/MASM payload. Engine CVar observation uses move-only RAII subscriptions, and runtime-control persistence/reset is loader-neutral.

### Fixed
- **Deferred CVar writes**: if either the primary or shadow memory write fails after resolution, the target remains pending and is retried without rescanning instead of being treated as resolved.
- **Initial CVar scan**: a temporarily unavailable game module no longer causes queued scan work to be lost.

## [1.3.0] - 2026-07-09

### Fixed
- **AspectRatioUIFix now scales the in-game HUD and 3D map markers on 16:10 displays.** Previous releases only patched the menu UI code path; the HUD lived in a separate function and stayed oversized — health bars, prompts, minimap overlays, and world markers were unaffected. This release adds a dedicated HUD hook that multiplies the render value before it is stored, alongside the existing menu hook. Both sites share the same `Multiplier` from `[AspectRatioUIFix]`; no new INI keys.

### Added
- **Overlay slider steps.** Runtime sliders now snap to a fixed grid while you drag them, not only after you release the mouse. Multiplier sliders (GameplayFOV, CameraDistance, AspectRatioUIFix), **Sharpening Strength**, and **Pool Size (GB)** step by **0.1**; pool minimum lowered to **0.5 GB** (was 1.0).

### Changed
- **Internals only — no user-facing INI or behaviour changes beyond the fixes above.** Hook engine rebuilt on Zydis 4.1.1 (replacing HDE64) with transactional group install/rollback, gateway allocation within `rel32` range, and a `slots.def` registry that generates MASM slot constants. `AspectRatioUIFix` is now a two-site hook group (Hud + Menu); `StreamingPoolFix` slot index moved accordingly. Unit tests added for the hook engine and slider utilities.

## [1.2.0] - 2026-06-24
### Added
- **StreamingPoolFix** — locks the streaming pool size to a configured number of gigabytes (`PoolSizeGB`, 1.0–12.0; default 2.0) to prevent the unbounded VRAM growth the game can exhibit. Opt-in (disabled by default).

## [1.1.4] - 2026-06-20
### Fixed
- **AspectRatioUIFix now works on every 16:10 resolution.** The hooked value is a height-based UI scale (~ height/1440), not a fixed aspect constant, so forcing it to an absolute number only matched one resolution and zoomed the rest. The hook now multiplies that scale by `Multiplier`: a single `0.9` (= 9/10) maps any 16:10 mode onto its 16:9 equivalent (1920x1200, 2560x1600, ...), and `1.0` is an exact no-op.

### Changed
- `AspectRatioUIFix` default `Multiplier` is now `0.9` (the 16:10 fix); range `0.5-1.5`.
- Resolution-independent: the same `0.9` works at every 16:10 resolution. Opt-in (disabled by default); on 16:9 leave it off or at `1.0`.

## [1.1.3] - 2026-06-19
### Fixed
- **AspectRatioUIFix now reliably affects the UI on 16:10 displays.** Previously the hook only kicked in when the game emitted the exact 16:10 aspect constant (10/9 ~= 1.111); on setups where the game passed a slightly different value the tweak silently did nothing. While enabled, the configured `Multiplier` is now applied unconditionally to the UI-scale numerator.

### Changed
- **Wider `Multiplier` range** for AspectRatioUIFix: `0.9-1.2` (was `1.0-1.111`), so UI scale can be tuned both ways. Default stays `1.0`.
- **Overlay feedback:** moving a multiplier slider (GameplayFOV / CameraDistance / AspectRatioUIFix) now logs the new value to `JediSurvivorTweaks.log`.

## [1.1.2] - 2026-05-31
### Fixed
- **CVar resolution: more variables now found reliably.** Variables that previously failed to resolve (especially those registered via `FAutoConsoleVariableRef` static initializers) are now found correctly:
  - **Wider scan coverage**: scanner now also walks static registration tables in addition to the existing `.rdata`/`.text` reference pass — catches CVar patterns the old approach missed.
  - **Cross-DLL vtable validation**: `ValidateCVarObject` previously rejected objects whose vtable lived outside the main game module. Engine DLLs (renderer, audio, etc.) are loaded at separate addresses, so their vtables were incorrectly invalidated — fixed by checking committed memory instead of module bounds.
  - **`respawn.InterpolatedRendering` override**: this CVar uses a non-standard memory layout (value at offset `0x50` instead of the usual `0x48`); it now has a dedicated override entry so it is written correctly every time.
  - **Idle CPU fix**: pump thread now waits indefinitely when no CVars are pending, instead of polling on a fixed timer.
  - **Fast rejection**: CVars not present in the binary are dropped immediately on the first scan pass (no 30 s wait).

### Changed
- **Internals refactored.** CVarSystem split into focused subsystems (`cvar_scanner`, `cvar_resolver`, `cvar_layout`, `cvar_overrides`) — no user-visible behaviour change beyond the fixes above.

## [1.1.1] - 2026-05-26
### Fixed
- **UI Overlay**: fixed ImGui ID collisions that prevented multiple checkboxes within the same tweak section (e.g. Chromatic Aberration and Vignette in Graphical Tweaks) from being toggled interactively.

## [1.1.0] - 2026-05-26
### Added
- **ReShade Addon variant.** Loads as `JediSurvivorTweaks.addon64`. Registers an **Add-ons → JediSurvivorTweaks** panel inside the ReShade overlay (default key: **Home**).
  - Per tweak, the panel shows:
    - A **status dot** (green = loaded, red = disabled in INI or failed to install).
    - A **"Load on launch"** checkbox that writes `[Section] Enabled` to the INI for the next launch.
    - **Live runtime controls** that take effect instantly:
      - Multiplier sliders (GameplayFOV, CameraDistance, AspectRatioUIFix).
      - Sharpening on/off + strength slider; chromatic aberration / vignette / interpolated rendering toggles.
    - A per-tweak **Reset** button; a global **Reset to Defaults** at the bottom.
  - Changes autosave to `JediSurvivorTweaks.ini` after a 500 ms debounce (no Save button needed).
- New loader-agnostic core (`src/main_app.{hpp,cpp}`). ASI and ReShade entry points are minimal `DllMain` wrappers over `BootstrapAsync`.

### Changed
- `Config` now has two save policies (`PreserveComments` for the ASI variant; `Deterministic` for the ReShade autosave hot path).
- Various reliability fixes: bootstrap latch hardened to `std::atomic_flag`; `.tmp` orphan cleanup on Save failure; case-insensitive bool parsing in `ini_helpers`.
- The ASI variant is fully backwards-compatible — no INI key changes, same exports, same behaviour. Both variants now share the same `JediSurvivorTweaks.ini` schema.

## [1.0.1] - 2026-05-25
### Fixed
- **LetterboxPillarboxFix**: corrected hook offset; aspect ratio constraint flag is now cleared in game memory for all code paths; fixed resume address alignment.

## [1.0.0] - 2026-05-25
### Added
- Initial release of Jedi Survivor Tweaks.
  - `JediSurvivorTweaks.asi`
  - `JediSurvivorTweaks.ini`
