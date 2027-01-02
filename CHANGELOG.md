# Changelog

## V 0.1.0 (2026/09/05)

- [new] First release.

## V 0.1.1 (2026/09/06)

- [new] In-headset FPS counter shows whether frame generation is active.

## V 0.2.0 (2026/09/07)

- [fix] Steadier SteamVR frame delivery under heavy GPU load.
- [fix] Improved compatibility with UEVR and Luke Ross mods.
- [fix] More reliable recentering, resolution changes and session cleanup.

## V 0.2.1 (2026/09/15)

- [new] Visual diagnostic for checking whether generated frames reach the headset.
- [changed] Improved support for UEVR AFR, UEVR Native Stereo and Luke Ross mods.
- [fix] More stable SteamVR pacing at high headset resolutions.
- [fix] Improved compatibility with games running as administrator.
- [fix] More reliable activation, shutdown and cleanup after earlier versions.

## V 0.3.0 (2026/10/25)

- [new] In-game settings and on-the-fly changes (**F10**)
- [new] Added Djules' OFXR 0.2.13 route
- [new] New OFXR 0.3.0 route
- [new] Added Elliottate's vector-based Hybrid route (requires DLSS)
- [new] New FSR 3.1 Frame Generation route (requires DLSS)
- [new] Added Elliottate's DLSS Frame Generation integration
- [new] Added Elliottate's on-screen display
- [new] AFW support for selected Luke Ross games
- [new] Optional **DLSS 5 Neural Rendering**, applied before Super Resolution (**pre-SR**)
- [new] Latency meters
- [new] Automated benchmarks
- [new] New unified SteamVR Director
- [changed] Improved OFXR 0.2.1 route
- [fix] Countless minor fixes

## V 0.3.1 (2026/10/26)

- [new] Added Luke Ross AFW support for Spider-Man and Miles Morales
- [new] Added Luke Ross AFW Support for Dead Space
- [new] Added Luke Ross AFW Support for GTA5E (not fully working yet)
- [changed] improved VDXR route, it now maintains steadier fps once you reach headset refresh
- [fix] fixed an issue that may kill performance on almost all games with some configurations

## V 0.3.2 (2026/11/02)

- [new] **Star Citizen support:** OFXR's files are now digitally signed, so Easy Anti-Cheat lets OFXR load. Optical flow, Hybrid and DLSS-G work, with SteamVR and VDXR. Use at your own risk; see the README.
- [new] **More Luke Ross games:** fixed Grand Theft Auto V Enhanced support and added support for Cyberpunk 2077, Avatar: Frontiers of Pandora, The Last of Us Part I, and Uncharted: Legacy of Thieves Collection (Uncharted 4 and The Lost Legacy).
- [new] **New OSR option for Luke Ross:** OFXR Stereo Reconstruction replaces AFW as the default, with less ghosting and better performance. AFW remains available as **AFW (legacy)**.
- [new] **Motion-vector support for Ready or Not.**
- [new] **Motion-vector support for Microsoft Flight Simulator 2024 with foveated rendering.**
- [new] **Compatibility with Cheeky Foveated DLSS**, except in Luke Ross games, which still need a corresponding fix on the Cheeky Foveated DLSS side.
- [new] **Motion-vector support for Vulkan games.**
- [new] **AutoFPS support** through the optional `status.json` export.
- [new] **OpenKneeboard support**, including interpolation of compatible OpenXR panel images and poses.
- [changed] **Improved performance** with Luke Ross OSR and AFW.
- [changed] **Lower VRAM usage.**
- [fix] **Fixed Neural Rendering when using a reduced working resolution.**

## V 0.3.3 (2026/11/11)

- [new] RIFE frame generation.
- [new] New user interface.
- [new] Configurable keybinds.
- [new] 3X and 4X frame generation on selected routes.
- [new] CPU usage meter.
- [new] Individual game profile selection.
- [new] Added Red Dead Redemption 2 compatibility.
- [changed] Improved benchmarks.
- [fix] GTA V Enhanced now works correctly.
- [fix] Improved OSR visuals and compatibility in almost all games.
- [fix] Several SteamVR pacing improvements.
- [fix] Fixed swapchain allocation errors in UEVR.
- [fix] Fixed Neural Rendering in MSFS 2024, including foveated rendering.
- [fix] Fixed vector-based frame generation in MSFS 2024 with foveated rendering.
- [fix] Several other minor fixes.

## Nightly V984 (2026/11/12)

- [fix] 3X and 4X frame generation now activate on compatible native OpenXR sessions, including VDXR and Pimax OpenXR.
- [fix] Compatible Luke Ross OSR/AFW sessions publish every generated frame at 3X and 4X.
- [fix] Pimax OpenXR delivery no longer queues ready generated frames behind later game rendering.
- [fix] Small DLSS output-alignment differences no longer reject otherwise matching packed stereo guides.
- [fix] `status.json` reports the effective frame-generation multiplier, including OSR and fallback.

## Nightly V985 (2026/11/12)

- [fix] RIFE installation retries temporary file locks and provides clearer diagnostics when another program prevents activation.

## Nightly V986 (2026/11/13)

- [fix] Reduced output-buffer VRAM use for native OpenXR OFXR/Hybrid 3X and 4X, including Pimax OpenXR and VDXR, while retaining batch overlap and the existing pacing rules. SteamVR keeps its existing allocation path.

## Nightly V987 (2026/11/13)

- [fix] Neural Rendering accepts padded DLSS output textures, including DetNoir with UEVR.

## V 0.4.0 (2026/12/01)

- [new] Added support for Pimax OpenXR.
- [new] Added OSR support for UEVR games that use alternating-eye rendering.
- [new] Added OSR support for Days Gone with the Luke Ross mod.
- [new] AMD Radeon players can use Hybrid and FSR 3.1 frame generation through OptiScaler in compatible games. RIFE also has experimental Radeon support.
- [new] Added 4X AER frame generation for smoother motion in supported alternate-eye games.
- [new] Selected Luke Ross games can now match the headset resolution in SteamVR. This option is experimental.
- [changed] Unified frame pacing adjusts automatically for smoother play and lower latency.
- [changed] Hybrid frame generation shows less ghosting in fast motion and runs faster at 3X and 4X.
- [changed] 3X and 4X frame generation use less video memory on supported setups.
- [changed] Simplified frame generation settings and made the in-headset status labels clearer.
- [fix] Fixed DLSS-G with ReShade in Microsoft Flight Simulator 2024 and made Neural Rendering more reliable when ReShade is active.
- [fix] Fixed cases where 3X or 4X frame generation would not activate on VDXR.

## V 0.5.0 (2026/12/10)

- [new] Built-in Fixed and eye-tracked **Foveated rendering** with **Foveated DLSS** and **Foveated Neural Rendering** (cutting DLSS 5 GPU cost by ~65–75%)—usable with any frame generator or with frame generation off.
- [new] **DLSS 5 Neural Rendering now works in non-DLSS OpenXR games** via the new default **Post-tonemap** stage, with VR-ready **Side by side / Wipe** compare, optional custom Pass 2 settings for `2x NR`, and **HDR exposure** controls.
- [new] **Auto** adaptive frame-generation multiplier for Independent pacing.
- [new] **Pacing Priority** (**Low Latency** or **Smooth CPU**) to reduce CPU stutters in multi-threaded games such as MSFS 2024.
- [new] **HUD fix** strength and edge margin controls for sharper cockpit and daylight HUDs (such as Star Citizen and DCS).
- [new] **Stock REFramework AFR** full OSR reconstruction support.
- [new] **Fovea-only DLSS support in Hybrid** for Quad-View / foveated-inset DLSS setups, seamlessly falling back to OpticalFlow around the edges.
- [new] **Mouse lock to game window** automatically keeps the cursor inside the game while using the F10 menu, with an optional toggle under **Overlay** for gameplay as well.
- [new] 10-bit and 16-bit HDR OpenXR swapchain support, plus restored 32-bit OpenXR and Vulkan layer support.
- [changed] **Hybrid** is now the recommended default frame generator (with automatic OpticalFlow fallback and an orange fallback overlay indicator), OpticalFlow defaults to **FidelityFX** at **25%** flow resolution, and `status.json` export is enabled by default.
- [changed] Clearer **AER Frame Gen** modes (**Stereo only (1X FPS)** and **Stereo + 2X FPS**), active multiplier and per-eye OpenXR resolution shown in the overlay, and UEVR setup warnings in the overlay and tray.
- [changed] Lower VRAM usage across D3D12, D3D11, Vulkan, OSR, Neural Rendering, and Foveated rendering, with automatic memory release when features are disabled.
- [fix] Numerous stability, pacing, D3D11/Vulkan, UEVR, Luke Ross, and Neural Rendering fixes (late GPU fence recovery, SteamVR/OpenComposite startup, canted-lens alignment, per-eye guide tracking, and INI persistence).

## V 0.5.1 (2026/12/16)

- [new] **5X and 6X frame generation** on **Hybrid** and **OpticalFlow** (including **Auto** scaling up to 6X; default max stays 4X).
- [new] **Mouse cursor fix** for **Hybrid**—smoothly interpolates in-game VR mouse cursors (such as MSFS 2024) at full headset refresh rate.
- [new] **Hosted FP8 and INT8 Pass-in-one Neural Rendering models** (RTX 30/40/50)—replicate 2x or 3x NR in a single pass using user-supplied `nvfp4` model packs from [wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass](https://github.com/wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass/releases), with no `nvngx_dlssnr.dll` required.
- [changed] **Synthetic pose interpolation** is now on by default for smoother head turns and less lateral stepping (toggleable under **Frame generation → Advanced** alongside **Advance pose prediction**).
- [changed] **F7** now toggles frame generation on/off live, and turning all effects off uses a faster, lower-overhead passthrough path.
- [changed] Renamed NVIDIA Neural Rendering presets to **A / B / C** and added a Luke Ross overlay warning when the mod is not set to **Legacy AER**.
- [fix] Fixed wireless stuttering on **Steam Link / Steam Frame** and session errors on strict third-party OpenXR runtimes (such as **Somnium VR1** and **Pimax**).
- [fix] Fixed Post-tonemap Neural Rendering ghosting in **Luke Ross** games and frame drops / Bypass flashes when **Foveated NR** is off.
- [fix] Fixed stereo Neural Rendering stalls, peripheral head-motion border artifacts with NVIDIA Optical Flow, ReShade D3D12/D3D11 guide capture, and false red/orange FPS overlay flashes.

## V 0.5.2 (2027/01/02)

- [new] **Built-in in-process NVIDIA RIFE (AirFrameXR CUDA):** RIFE 4.4 runs natively on RTX 30/40/50 GPUs with zero Python or TensorRT setup—using AirFrameXR v2.0.7 FP8 on RTX 40/50 (`sm_89`/`sm_120`, with automatic fallback) and v2.0.6 FP16 on RTX 30 (`sm_86`).
- [new] **RIFE 5X & 6X + single-inference multi-frame:** 2X–6X support (including Auto up to 6X) running one RIFE inference per game frame across 3X–6X via flow and mask re-timing.
- [new] **RIFE Anti-shimmer & HUD fix:** three-way **Anti-shimmer** (**Off / Standard / Guided [DLSS]**, default **Guided [DLSS]** across native stereo, Luke/UEVR AER, and Luke OSR + FG) to stabilize grids and fences, plus **HUD fix** for RIFE at 3X+.
- [changed] **Major VRAM reductions & leak fixes:** unified bridge color textures, direct D3D12 history publishing, rolling synthetic rings with a DXGI 90% budget guard, shared NVIDIA Optical Flow handle, and VR-session-exit retention leak fixes.
- [changed] **Unified Independent pacing** across SteamVR, VDXR, Pimax, Meta Link, and StrandXR, plus adaptive FOV-scaled **Mouse cursor fix** sizing and ghost self-collision fixes.
- [changed] **`nvngx_dlssnr.dll` AppData lookup:** NVIDIA NGX Neural Rendering now checks `%LOCALAPPDATA%\ofxr-bridge\nvngx_dlssnr.dll` first (shared across OFXR updates, with an **Open folder** button in desktop Settings and live off/on reload), matching Hosted FP8/INT8 models.
- [fix] Fixed Luke Ross OSR + FG stuck at 2X, global D3D12 command queue leak, and cross-queue `ERROR_BUSY` exits on AFW startup fallback.
- [fix] Fixed AMD Radeon `E_OUTOFMEMORY` shader/PSO crashes (e.g. Assetto Corsa EVO), Steam Frame (`driver_vrlink.dll`) pacing and FG-OFF + NR passthrough backlog, and D3D11 bridge teardown and fence handling.
