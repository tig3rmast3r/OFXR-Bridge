# OFXR-BRIDGE

**Smoother VR with the graphics card you already have.**

OFXR-BRIDGE adds extra frames between the ones your game draws, helping VR feel
smoother when your game runs below the headset refresh rate. Frame delivery
adjusts automatically. Version 0.5.1 supports SteamVR, VDXR, Pimax OpenXR and
other OpenXR runtimes.

OFXR Stereo Reconstruction (OSR) fills in the eye the game skips each frame in
compatible Luke Ross R.E.A.L. VR and UEVR games. See the setup for [Luke Ross
mods](docs/GAMES_AND_MODS.md#luke-ross-usage) or [UEVR](docs/GAMES_AND_MODS.md#uevr).

It runs from a tray icon: turn it on before you start the game and it works
quietly in the background, without changing any game files. It works with
OpenXR games only (see below).

Download it from [GitHub Releases](https://github.com/tig3rmast3r/OFXR-Bridge/releases).

A complete list of changes is available in the [changelog](CHANGELOG.md).

Not working, or not feeling smoother? See [Troubleshooting](#troubleshooting).

## Quick start

1. **Download and extract** the ZIP from [GitHub Releases](https://github.com/tig3rmast3r/OFXR-Bridge/releases) (use the **signed** ZIP for Easy Anti-Cheat games).
2. **Double-click `OFXRBridgeTray.exe`** — OFXR enables automatically in the system tray.
3. **Launch your VR game in OpenXR** with the default settings (**Hybrid** is selected by default; turn off your VR software's own Motion Smoothing / ASW / SSW).
4. **Press F10 in the headset** (or open **Settings...** from the tray) to adjust settings live.

**Next steps:**
- Adjust your **Multiplier** (**Auto**, **2X–4X**, or **5X–6X** on **Hybrid** and **OpticalFlow**) in the **Frame generation** tab.
- Enable [**Foveated rendering**](docs/FOVEATED.md) for extra GPU headroom (works with or without eye tracking).
- Try [**Neural Rendering (DLSS 5)**](docs/NEURAL_RENDERING.md) for sharper detail and lighting (add `nvngx_dlssnr.dll`, or hosted FP8/INT8 `nvfp4` Pass-in-one models, first).
- Playing with **Luke Ross**, **UEVR**, **REFramework**, **MSFS 2024**, or **Star Citizen**? See the [**Game and mod guides**](docs/GAMES_AND_MODS.md).

## Quick links

- [Features](#features)
- [Installation](#installation) ([AMD Radeon with OptiScaler](#amd-radeon-with-optiscaler) · [RIFE](#rife-installation) · [Neural Rendering](#neural-rendering-installation))
- [Usage](#usage)
- [**Foveated rendering**](docs/FOVEATED.md) (Fixed & eye-tracked DLSS, Neural Rendering, Hybrid & OSR)
- [**Neural Rendering (DLSS 5)**](docs/NEURAL_RENDERING.md) (works with and without DLSS)
- [**Game and mod guides**](docs/GAMES_AND_MODS.md) (Luke Ross, UEVR, REFramework, MUTAR, MSFS 2024, Star Citizen, Assetto Corsa)
- [Troubleshooting](docs/TROUBLESHOOTING.md) · [Known issues](#known-issues) · [Reporting problems](#reporting-problems)
- [Changelog](CHANGELOG.md)

> [!WARNING]
> This is a beta release. It may not work with your game, VR mod, GPU or OpenXR
> runtime. It may produce visual artifacts, fail to activate, freeze the game or
> cause a crash. Use it at your own risk.

> [!IMPORTANT]
> **OpenXR games only.** OFXR works with games that use OpenXR, whatever your
> headset or VR software. OpenVR games can run through OpenXR with
> [OpenComposite](https://gitlab.com/znixian/OpenOVR). With UEVR, choose its
> OpenXR option.

> [!IMPORTANT]
> **What needs what:**
> - **OpticalFlow** works with the **FidelityFX** engine on AMD and NVIDIA cards.
>   The **NVIDIA** engine uses the optical flow hardware on RTX cards and the GTX 1660.
> - **Hybrid** is the recommended default: it uses the game's DLSS motion and
>   depth data when available, and falls back to OpticalFlow automatically if
>   DLSS is unavailable. **FSR 3.1 Frame Generation** requires DLSS (or
>   OptiScaler on Radeon). See [AMD Radeon with OptiScaler](#amd-radeon-with-optiscaler).
> - **DLSS-G** requires a supported NVIDIA RTX 40 or 50-series card and DLSS
>   in the game. Available multipliers depend on the GPU.
> - **RIFE** works from the game image on NVIDIA and, experimentally, on AMD
>   Radeon. Set it up from the tray before selecting it in game.
>   See [RIFE installation](#rife-installation).
> - **AER framegen:** requires **plain alternate-eye rendering**, without the
>   mod's additional AER reconstruction or interpolation fixes. In UEVR this
>   rendering method is called **Alternating / AFR**. Use ordinary frame
>   generation for native stereo.
> - **OSR** works with compatible [Luke Ross mods](docs/GAMES_AND_MODS.md#luke-ross-usage),
>   [UEVR](docs/GAMES_AND_MODS.md#uevr), and stock
>   [REFramework](docs/GAMES_AND_MODS.md#reframework-and-mutar) AFR games with
>   DLSS enabled. **AFW** is an alternative for compatible Luke Ross games.
> - **Foveated rendering:** built-in Fixed and eye-tracked **Foveated DLSS**,
>   **Foveated Neural Rendering**, and **Foveated Hybrid / OSR**; see
>   [Foveated rendering](docs/FOVEATED.md). Disable external foveated DLSS mods
>   when using OFXR's built-in Foveated DLSS.
> - **DLSS 5 Neural Rendering:** requires an **NVIDIA GPU** and works on both
>   DLSS and non-DLSS OpenXR games (via Post-tonemap by default). Supports
>   NVIDIA's `nvngx_dlssnr.dll` **or** hosted FP8/INT8 Pass-in-one models on
>   RTX 30/40/50 GPUs (using user-supplied `nvfp4` files from
>   [wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass](https://github.com/wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass/releases),
>   no `nvngx_dlssnr.dll` required). Neither is included in the ZIP; see
>   [Neural Rendering installation](#neural-rendering-installation) and the
>   [Neural Rendering guide](docs/NEURAL_RENDERING.md).
> - The [Microsoft Visual C++ Redistributable x64](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist).

## Features

**Frame generation**

- Automatic frame pacing for steadier delivery and lower latency, with
  **Pacing Priority** (**Low Latency** or **Smooth CPU** for CPU-heavy games
  such as MSFS 2024).
- **Hybrid** *(recommended default)* combines optical flow with the game's
  motion data for cleaner moving objects and automatic OpticalFlow fallback.
- **OpticalFlow** with **NVIDIA** or **FidelityFX** (defaulting to FidelityFX
  at 25% flow resolution).
- **RIFE** frame generation on NVIDIA and experimental support on Radeon.
- **FSR 3.1** and **DLSS-G** frame generation in compatible games.
- **Auto** and **2X–6X** multipliers (**5X** and **6X** on **Hybrid** and
  **OpticalFlow**; **Auto** can scale up to 6X on those routes, defaulting to 4X
  max), with lower video memory use at higher multipliers.
- **Smooth head movement** with synthetic pose interpolation enabled by default
  (configurable under **Frame generation → Advanced**).
- **Mouse cursor fix** *(Hybrid)* keeps in-game VR mouse cursors (such as MSFS
  2024) moving smoothly at full refresh rate.
- **HUD fix** (with adjustable strength and edge margin) to keep cockpit and
  on-screen HUDs steady at higher multipliers.
- **AER Frame Gen** fills in the missing eye in alternate-eye games. Choose
  **Stereo only (1X FPS)** to fill in the missing eye at native FPS, or
  **Stereo + 2X FPS** to also add an extra stereo frame between pairs on
  supported setups.

**Foveated rendering**

- Built-in **Fixed** and eye-tracked **Dynamic** [Foveated rendering](docs/FOVEATED.md),
  usable even when frame generation is off.
- **Foveated DLSS** (including Ray Reconstruction) across DirectX 12,
  DirectX 11, Vulkan, and OptiScaler, with live GPU/FPS savings telemetry.
- **Foveated Neural Rendering** (cuts DLSS 5 GPU cost by roughly 65–75%) and
  **Foveated Hybrid / OSR** edge optimization.

**Stereo reconstruction**

- **OSR** for compatible Luke Ross games (including **Days Gone**), UEVR games
  using **Alternating / AFR**, and stock **REFramework** AFR.
- **AFW** as an alternative for compatible Luke Ross games.
- **Frame Reconstruction only** for setups that only need stereo reconstruction.
- Experimental headset-matched resolution for selected Luke Ross games on
  SteamVR. See [Headset-matched resolution](docs/GAMES_AND_MODS.md#headset-matched-resolution).

**Games and platforms**

- SteamVR, VDXR and Pimax OpenXR runtime support.
- Compatible DirectX 11, DirectX 12 and Vulkan games (64-bit and 32-bit).
- UEVR, REFramework, MUTAR and Luke Ross mods, plus OpenComposite.
- Built-in **Foveated DLSS** (disable external foveated DLSS mods such as
  Cheeky Foveated DLSS when using it).
- **Star Citizen:** use the **signed** build for Easy Anti-Cheat. Other games
  using Easy Anti-Cheat may also work; see [Star Citizen](docs/GAMES_AND_MODS.md#star-citizen-easy-anti-cheat).
- **OpenKneeboard** and other OpenXR panels are interpolated with the game.

**Tray and overlay**

- Per-game settings, changed in the headset (**F10**) or through the desktop
  profile drop-down.
- Adjustable **Font size** in desktop Settings and **Confine mouse to game window**
  under **Overlay**.
- An in-headset FPS counter and information overlay showing the active
  multiplier and per-eye resolution, placed in a corner, at the bottom of your
  view, or on a controller.
- Reconfigurable keyboard shortcuts through **Configure keybinds...** in the tray.
- Optional [DLSS 5 Neural Rendering](docs/NEURAL_RENDERING.md) for both DLSS and
  non-DLSS OpenXR games (model DLL supplied separately).
- A `status.json` export enabled by default for tools such as MSFS AutoFPS.

## Installation

1. Extract the complete archive to a writable folder. For an Easy Anti-Cheat
   game, choose the **signed** ZIP from the release assets.
2. If you want DLSS 5 Neural Rendering on NVIDIA, add `nvngx_dlssnr.dll` (in
   `ofxr` or the game folder) or the hosted `nvfp4` model pack as described
   below.
3. Run `OFXRBridgeTray.exe` and select **Enable**. To use RIFE, complete
   [RIFE installation](#rife-installation) before starting the game.
4. Optional: select **Configure keybinds...** in the tray to change the shortcuts.
5. Start the game. With injectors such as UEVR, leave OFXR enabled while the
   mod is injected.
6. Open the settings with **F10** (or your configured shortcut) in the headset,
   or **Settings...** in the tray. Most changes apply while playing; options
   marked **restart game** apply on the next launch.
7. When finished, close the game, then select **Disable** or exit the tray.

### AMD Radeon with OptiScaler

For optical-flow frame generation on Radeon, select **Frame generation → OpticalFlow**
and choose **FidelityFX**. To use **Hybrid** or **FSR 3.1** frame generation in
compatible D3D12 games, set up OptiScaler first.

1. Install the complete OptiScaler package in the game folder. The setup was
   tested with the [OptiScaler build from November 12](https://github.com/optiscaler/OptiScaler-nightly/releases/tag/nightly-20261112).
   Use an available loader filename, use `winmm.dll` if `dxgi.dll` is already
   in use (eg: Luke Ross), else use `dxgi.dll`.
2. Back up your current `OptiScaler.ini`, then copy the one supplied with OFXR
   into the game folder.
3. Enable OFXR in the tray and launch the game. Select **DLSS** in the game
   and **FSR 3.1** as the upscaler in OptiScaler. Leave OptiScaler's frame
   generation off.
4. Open OFXR **Frame generation** and choose **Hybrid** with **FidelityFX** or
   **FSR 3.1**.

### RIFE installation

RIFE is installed in **`%LOCALAPPDATA%\ofxr-bridge\RIFE\runtime`** and is shared
by your OFXR installations. Allow about **8 GB** for the installed NVIDIA runtime
and at least **14 GB free** during setup. Optimization caches need additional space.
The experimental Radeon setup needs at least **2 GB free**, plus space for its
game caches.

1. Close the game and open **RIFE -> Check RIFE...** in the tray.
2. If RIFE is missing, accept the installation prompt. To repair an existing
   installation, choose **RIFE -> Reinstall RIFE...**.
3. In **Install RIFE**, select **NVIDIA (CUDA / TensorRT)** for NVIDIA cards or
   **AMD Radeon - Vulkan (experimental)** for Radeon cards, then click **Install**.
4. Wait for the PowerShell installation window to finish. It shows download
   and setup progress and needs no further input.
5. Run **RIFE -> Check RIFE...** again and confirm that the runtime is ready.
   If it reports a problem, follow its message and check the reported log or
   consult the [RIFE guide](docs/RIFE.md) before selecting RIFE.
6. Start the game, select **RIFE** under Frame generation and begin with
   **Medium** Quality and **2X**.

The first use of a new resolution or Quality can take longer while RIFE prepares
it. On NVIDIA, the information overlay shows **Optimizing, please wait** and
reports progress while the TensorRT engine builds.
Optimizing can take several minutes or fail while in game, you can use 
**Precompile TensorRT for found games...** from the tray icon while the game is
closed to speed-up compiling time.
For further installation and cache guidance, see the [RIFE guide](docs/RIFE.md).

### Neural Rendering installation

You can use either NVIDIA's standard model DLL or the hosted FP8 / INT8
Pass-in-one alternative (neither is included in the ZIP):

- **NVIDIA NGX (`nvngx_dlssnr.dll`):** Place your own **`nvngx_dlssnr.dll`** in
  the extracted package's **`ofxr`** folder **before opening OFXR**, **or** in
  the **game folder** (next to the game's `.exe`). It is different from the
  included **`nvngx.dll_dlssnr.dll`** forwarder; keep that file in place.
- **Hosted FP8 / INT8 Pass-in-one models (RTX 30/40/50, no `nvngx_dlssnr.dll`
  required):** Download the **`nvfp4`** model pack from
  [wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass](https://github.com/wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass/releases)
  and copy the `nvfp4` folder into **`%LOCALAPPDATA%\ofxr-bridge\nvfp4`**
  *(recommended)* or into **`ofxr\nvfp4`**, then choose an **FP8** or **INT8**
  option under **Neural Rendering → Model**.

Turn on Neural Rendering in Settings when you want to use it. See the
[Neural Rendering guide](docs/NEURAL_RENDERING.md) for how the hosted
Pass-in-one models work, full setup details, non-DLSS game support, and
[Foveated NR](docs/FOVEATED.md) performance tips.

## Usage

### Global usage

The best settings depend on the game, mod, GPU, headset resolution and OpenXR
runtime. Compare options in the same representative scene and aim for a stable
headset refresh rate before increasing image quality.

Turn off your VR software's own frame interpolation, such as SteamVR Motion
Smoothing, Meta ASW, Virtual Desktop SSW, Pimax Smart Smoothing or Pico Frame
Interpolation, while using OFXR. Pick **Auto** under **Multiplier** to let OFXR
adjust automatically, or choose a fixed multiplier your game and generator can
sustain (2X needs roughly half the headset refresh rate, 3X a third, 4X a
quarter; **5X** and **6X** are also available on **Hybrid** and
**OpticalFlow**). AER framegen has a different role; see the [Game and mod
guides](docs/GAMES_AND_MODS.md).

If a multi-threaded game (such as MSFS 2024) has CPU stutters, try switching
**Pacing Priority** to **Smooth CPU**. If you accidentally click outside the
game window on the desktop, enable **Confine mouse to game window** under
**Overlay**.

#### Choosing a frame generator

| Generator | What to expect |
| --- | --- |
| **Hybrid** *(recommended default)* | Likely the best default for most people: combines DLSS game motion vectors and depth with optical flow to keep moving objects clearer. Falls back to OpticalFlow automatically if DLSS is unavailable, with only a slightly higher cost. |
| **OpticalFlow** | A lightweight option with no game vectors needed. Choose **FidelityFX** on AMD or **NVIDIA** on supported NVIDIA cards. It can show ghosting around moving characters. |
| **DLSS-G** | NVIDIA frame generation for supported graphics cards and games with DLSS enabled. |
| **FSR 3.1** | Uses the game's motion and depth data for frame generation (needs DLSS). |
| **RIFE** | Can reduce ghosting around moving characters, especially in third-person games. It usually costs more GPU time, and low **Quality** presets can shimmer. |

Quality and artifacts vary by scene and configuration. **OpticalFlow** defaults
to **FidelityFX** at **25%** **Flow resolution**; lower **Flow resolution**
under **Flow tuning** to reduce GPU load with OpticalFlow or Hybrid. Available
multipliers depend on the generator, game, OpenXR runtime and GPU. **AER Frame
Gen** offers **Stereo only (1X FPS)** and, on compatible setups, **Stereo + 2X
FPS**.

**DLSS-G preset (next launch)** lets you choose **A** for quality or **C** for a
lighter model where supported. Restart the game after changing it.

#### Per-game settings

OFXR saves a profile for each game's executable under
**`%LOCALAPPDATA%\ofxr-bridge\Profiles`**. In the desktop Settings window, use the
**profile drop-down** to select and edit a game, including when that game is
closed. **Global default** supplies the starting settings for new game profiles.
Changes made through the in-game menu are saved to that game's profile.
Change **Font size** at the bottom of desktop Settings.

#### Default shortcuts

All shortcuts can be changed via **Configure keybinds...** in the tray.

| Key | Action |
| --- | --- |
| **F10** | Open or close in-headset Settings |
| **F7** | Toggle frame generation on or off (live) |
| **F11** | Toggle DLSS 5 Neural Rendering |
| **F6** | Show or hide the FPS counter / information overlay |
| **F9** | Toggle diagnostic logging |

#### Reading the meters

Use OFXR's own FPS counter or information overlay when comparing settings.
Other counters may report the game's input FPS rather than OFXR's output FPS.
Under **Overlay**, use **Counter type** to choose a corner counter, the bottom
information overlay or the controller-following overlay.

- **Green information-overlay numbers:** the selected generation and processing
  stages are working, alongside the active multiplier and per-eye OpenXR
  resolution. **Orange:** Hybrid fell back to OpticalFlow (no game vectors).
  **Red:** a selected stage is not running; read the status.
- A **green FPS counter** means frame generation is active; **blue** means
  OSR/AFW reconstruction is producing frames; **red** means neither is active.
- With **AER framegen**, read its separate **ACTIVE / BYPASS / NO CONFIRMED OUTPUT**
  state and **Out / Byp** counts. The ordinary generator state alone does not
  confirm AER reconstruction. **Paired releases; AER phase assumed** means the
  input's temporal phase is being taken from your selected AER settings.

**Generation**, **Delivery** and **Cycle minimum** describe processing and delivery
through OFXR and the runtime. Cycle minimum is not complete input-to-photon latency.

### Game and mod guides

For mod- and game-specific setup notes and compatibility tables, see the
[**Game and mod guides**](docs/GAMES_AND_MODS.md).

## Known issues

- OSR in Luke Ross mod relies on the game's DL(S)SS motion vectors, which are not perfect; artifacts
  can remain in the reconstructed eye. HUD observations are listed in the
  [Luke Ross table](docs/GAMES_AND_MODS.md#compatible-luke-ross-games).
- **External foveated DLSS mods** (such as Cheeky Foveated DLSS) conflict with OFXR's built-in [Foveated DLSS](docs/FOVEATED.md) and do not work in Luke Ross games; disable them and use OFXR's built-in Foveated DLSS instead.
- DLSS 5 Neural Rendering can cause instability or device-hung crashes in some games.
- Extra OpenXR layers or overlays can exhaust the available swapchain budget.
- Support for Vulkan games remains experimental.

## Troubleshooting

For setup problems, uneven motion, missing guides or crashes, see the
[troubleshooting guide](docs/TROUBLESHOOTING.md). If it does not resolve the
problem, collect the information below when reporting it.

## Reporting problems

Please report working and non-working games, rendering problems, freezes and crashes in [GitHub Issues](https://github.com/tig3rmast3r/OFXR-Bridge/issues) or on the [Flat2VR Modding Discord](https://discord.gg/flat2vr).

To collect a log:

1. Enable **Diagnostic logging** in Settings, or use **F9**. If the failure happens at startup, enable it before launching the game.
2. Reproduce the problem once.
3. Close the game to flush its log to disk.
4. Select **Open folder** from the tray and locate the affected build's logs under **`RuntimeLayer`**.
5. Attach the relevant `ofxr-bridge-flight-*.log` file to the report.

For sporadic crashes, enable **Crash debug (restart game)** in the tray before the next launch. It prepares additional crash diagnostics, including DRED. Leave it off for ordinary play when those diagnostics are not needed.

Please include:

- Game name and version.
- VR mod or injector, if any.
- Headset and active OpenXR runtime.
- GPU, driver version and Windows version/build.
- OFXR-BRIDGE build number, selected frame generator, multiplier and relevant options.
- Steps to reproduce and the observed result.

A comparison with a working game or older build is useful when available, but is not required to report a problem. If no log was created, mention that too; the layer may not have loaded, or the process may have stopped before logging started.

Diagnostic logs are independent of game/mod logging. They record bridge activity rather than video and do not replace a native crash dump.

## Building from source

See the [Windows build instructions](docs/BUILDING.md).

For the RIFE runtime and complete release packaging, also see
[Building and packaging RIFE](docs/BUILDING_RIFE.md).

## License

The combined standalone distribution is licensed under [GPL-3.0](LICENSE). Original components and third-party libraries retain their respective notices and licenses; proprietary providers have their own terms. See [attribution and third-party notices](licenses/ATTRIBUTION.md).

## Credits

- **Djules:** 3X frame generation, Auto multiplier, SteamVR behaviour, Vulkan support, expanded Luke Ross guide/camera handling, OSR (OFXR Stereo Reconstruction), Foveated DLSS, Foveated Neural Rendering and general contributions to stability and performance.
- **Elliottate:** hybrid frame generation, DLSS-G integration and the on-screen information meter.
- **PureDark:** AFW provider.
- **OptiScaler, wilsjo2, and RenoDX contributors:** components used by the capture, Neural Rendering, and integration paths.
- **Khronos, NVIDIA, AMD and Dear ImGui contributors:** APIs, SDKs and libraries used by the project.

See the attribution file for component details and licensing notices.

## Support

If you find OFXR-BRIDGE useful and want to support its development, you can support the project on Ko-fi.
[Tig3rmast3r](https://ko-fi.com/tig3rmast3r)
[Djules](https://ko-fi.com/djules)
