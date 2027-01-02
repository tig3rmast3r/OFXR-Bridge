# RIFE frame generation

## NVIDIA

Built-in in-process **AirFrameXR CUDA** ([jfbobier/AirFrameXR](https://github.com/jfbobier/AirFrameXR))
runs RIFE 4.4 natively by default on **RTX 30 series and newer** (SM 8.6+):
- **RTX 40 / 50 series (`sm_89` / `sm_120`):** runs **AirFrameXR v2.0.7 FP8**
  (with automatic fallback to FP16 if needed).
- **RTX 30 series (`sm_86`):** runs **AirFrameXR v2.0.6 FP16**.

Keep the bundled `airframe` folder next to the tray. No Python installation or
TensorRT compilation is needed. The Advanced option **Legacy RIFE fallback**
uses a retained NVIDIA Python runtime for that game and enables its model picker.
Basic mode returns to AirFrameXR. Older cards need the legacy runtime.

On NVIDIA the tray skips automatic runtime updates. The previous Python
worker stays available to other applications that depend on it.

Choose **No** at first launch to keep the runtime for fallback or older builds.
Cleanup considers only `%LOCALAPPDATA%\ofxr-bridge\RIFE\runtime` with an NVIDIA
receipt and recognized TensorRT files in `%LOCALAPPDATA%\ofxr-bridge\RIFECache`.
Custom paths, Vulkan, game records and settings remain. Close games and
compilers before cleanup. This release has no NVIDIA installer.

## AMD Radeon

Close the game. Use **RIFE > Check RIFE** in the tray, accept the experimental
Vulkan installation and check again after setup. Keep 2 GB free, plus space
for per-game caches. **Reinstall RIFE** and **Prepare Vulkan for found games**
are also available on Radeon. See [Radeon setup](RIFE_VULKAN.md).

## Quality and multipliers
Start with **Medium** Quality and **2X**, then compare the Quality presets and
supported multipliers in your game.

**Quality** offers **Potato**, **Low**, **Medium**, **High**, **Very high**,
**Ultra** and **Godlike**, with **Medium** as the default. It controls the resolution used to
estimate motion. Higher settings cost more GPU time and can improve fine-edge
and occlusion precision. Compare them in the same scene. Older intermediate
settings map to the closest available preset.

The generated colour output remains at the original image resolution. RIFE
predicts displacement and blending fields at the chosen Quality; OFXR then
uses them to sample the original full-resolution colour images. It does not
enlarge a low-resolution generated RGB frame. In ordinary frame generation, real frames remain unchanged.

**2X** is the default. Ordinary frame generation supports **2X–6X** (including
**Auto** scaling up to **6X**) in compatible sessions, using **single-inference
multi-frame** at **3X–6X** (one RIFE inference per real frame with flow and
mask re-timing for lower GPU cost). **AER Frame Gen** supports **2X** and, on
compatible setups, **4X**. Speed, image quality and achievable headset frame
rate depend on the game, GPU, resolution and other enabled features.

## Anti-shimmer and HUD fix

- **Anti-shimmer** stabilizes repeating patterns such as grids and fences:
  - **Off:** standard RIFE output.
  - **Standard:** anti-aliased input prefilter with head-turn stability and a
    flow outlier guard (low GPU cost, no extra VRAM, works in all games).
  - **Guided [DLSS]** *(default)*: adds DLSS motion-vector disambiguation to
    keep translating fences and grids steady during fast lateral movement
    (works on native stereo, Luke/UEVR AER, and Luke OSR + FG; falls back to
    **Standard** automatically if DLSS motion vectors are unavailable).
- **HUD fix** detects static cockpit and on-screen HUD elements and holds them
  steady across generated frames, especially helpful at **3X** and above.

## Legacy NVIDIA fallback only

For model **4.4**, the runtime can build an FP16 TensorRT engine for the current
GPU, image dimensions and eye count. The information meter shows **Optimizing,
please wait** with the compiler phase and elapsed time against a seven-minute
limit. A separate process builds the engine. Optimized PyTorch generation
continues during compilation; a missing compiled engine is not an installation
failure.

Engines are reused from
**`%LOCALAPPDATA%\ofxr-bridge\RIFECache`**. Changing Quality, image dimensions or
model code can require a new engine or CUDA graph warm-up. First use can take
longer than later launches. TensorRT unavailability, a failed compilation or
an invalid engine cache leaves the PyTorch fallback available. A valid AppData runtime can use the
PyTorch fallback.

The two eyes share model weights while retaining separate image histories.
Reusing a runtime or cache does not mix the eyes or game sessions. Cache files
are not bundled with a release and are not automatically deleted on upgrade.

## Updating and troubleshooting

Close the old game and tray before switching OFXR builds, and keep the tray and
bridge files from the same archive together. On Radeon, run **Check RIFE** after moving or
updating a package if RIFE cannot start.

Radeon setup verifies a staged installation before replacing the active runtime. If a
worker is using it, replacement reports busy instead of terminating the game.
Interrupted activation retains or restores the previous installation. The
installer removes its own default download cache after success; optimization
caches are separate.

If a route stays on **Applying settings**, check that the requested multiplier
is supported on that route, then collect an OFXR diagnostic log and the RIFE
check result. For CUDA or device errors, include the GPU and driver version.
If TensorRT is still optimizing, allow compilation to finish before comparing
performance; repeatedly reinstalling the runtime does not create the engine.

## Reproducible runtime and modified RIFE code

The package uses fixed dependency versions, download URLs, byte counts and
SHA-256 hashes from [`runtime-lock.json`](../python/rife/runtime-lock.json):

| Component | Pinned version |
| --- | --- |
| Python | 3.12.10 |
| PyTorch | 2.9.1+cu128 |
| CUDA Python bindings | 12.9.10 |
| TensorRT | 10.14.1.48 |

Model code derives from [HolyWu/vs-rife](https://github.com/HolyWu/vs-rife) at
revision `3488617283db7c428a83ba4a19382285da698b6a`. Setup first downloads and
verifies that exact upstream source, then applies **all 17 modified OFXR
overlay files shipped with this package** over it. The accompanying overlay
manifest verifies the resulting files. Original model weights are unchanged;
model code retains its MIT license. Newer upstream releases are not substituted.

Release packages also include the pinned app-local Microsoft CRT files and
their license. The converted AirFrameXR weights ship with OFXR. Python
environments, downloaded wheels, legacy weights and generated engines remain
separate.

For building and assembling a complete package, see
[`BUILDING_RIFE.md`](BUILDING_RIFE.md). For general OFXR setup and diagnostic
logging, see the [README](../README.md).
