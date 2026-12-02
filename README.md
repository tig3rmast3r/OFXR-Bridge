# OFXR-BRIDGE

**Smoother VR with the graphics card you already have.**

OFXR-BRIDGE adds extra frames between the ones your game draws, helping VR feel
smoother when your game runs below the headset refresh rate. Frame delivery
adjusts automatically. Version 0.4.0 supports SteamVR, VDXR and Pimax OpenXR.

OFXR Stereo Reconstruction (OSR) fills in the eye the game skips each frame in
compatible Luke Ross R.E.A.L. VR and UEVR games. See the setup for [Luke Ross
mods](#luke-ross-usage) or [UEVR](#uevr).

It runs from a tray icon: turn it on before you start the game and it works
quietly in the background, without changing any game files. It works with
OpenXR games only (see below).

Download the [OFXR-BRIDGE 0.4.0 beta for Windows](https://github.com/tig3rmast3r/OFXR-Bridge/releases/tag/v0.4.0).

A complete list of changes is available in the [changelog](CHANGELOG.md).

Not working, or not feeling smoother? See [Troubleshooting](#troubleshooting).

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
> - **NVIDIA OFA** uses the optical flow hardware on RTX cards and the GTX 1660.
>   Select **Frame generation → OpticalFlow → NVIDIA**. **FidelityFX** is
>   available in the same menu on AMD and NVIDIA cards.
> - **Hybrid and FSR 3.1 Frame Generation** use compatible motion and depth
>   data from the game's **DLSS Super Resolution or Ray Reconstruction**.
>   Radeon can use these generators in compatible games through OptiScaler.
>   See [AMD Radeon with OptiScaler](#amd-radeon-with-optiscaler).
> - **DLSS-G** requires a supported NVIDIA RTX 40 or 50-series card and DLSS
>   in the game. Available multipliers depend on the GPU.
> - **RIFE** works from the game image on NVIDIA and, experimentally, on AMD
>   Radeon. Set it up from the tray before selecting it in game.
>   See [RIFE installation](#rife-installation).
> - **AER framegen:** requires **plain alternate-eye rendering**, without the
>   mod's additional AER reconstruction or interpolation fixes. In UEVR this
>   rendering method is called **Alternating / AFR**. Use ordinary frame
>   generation for native stereo.
> - **OSR** works with compatible [Luke Ross mods](#luke-ross-usage) and
>   [UEVR](#uevr) games with DLSS enabled. **AFW** is an alternative for
>   compatible Luke Ross games.
> - **DLSS 5 Neural Rendering:** requires an **NVIDIA GPU**. Its model DLL is
>   not included and must be added manually; see [Neural Rendering installation](#neural-rendering-installation).
> - The [Microsoft Visual C++ Redistributable x64](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist).

## Features

**Frame generation**

- Automatic frame pacing for steadier delivery and lower latency in supported
  configurations.
- Optical flow frame generation with **NVIDIA OFA** or **FidelityFX**.
- **RIFE** frame generation on NVIDIA and experimental support on Radeon.
- **Hybrid** combines optical flow with the game's motion data. It produces
  less ghosting in fast motion and uses less GPU time at 3X and 4X.
- **FSR 3.1** and **DLSS-G** frame generation in compatible games.
- **3X and 4X** frame generation on supported setups, with lower video memory
  use at higher multipliers.
- **AER Frame Gen** fills in the missing eye in alternate-eye games. Select
  **2X** to reconstruct the other eye or **4X** to also add a stereo frame
  between reconstructed pairs on supported setups.

**Stereo reconstruction**

- **OSR** for compatible Luke Ross games, including **Days Gone**, and UEVR
  games using **Alternating / AFR**.
- **AFW** as an alternative for compatible Luke Ross games.
- **Frame Reconstruction only** for setups that only need stereo reconstruction.
- Experimental headset-matched resolution for selected Luke Ross games on
  SteamVR. See [Headset-matched resolution](#headset-matched-resolution).

**Games and platforms**

- SteamVR, VDXR and Pimax OpenXR runtime support.
- Compatible DirectX 11, DirectX 12 and Vulkan games.
- UEVR, REFramework, MUTAR and Luke Ross mods, plus OpenComposite.
- **Cheeky Foveated DLSS:** partial support.
- **Star Citizen:** use the **signed** build for Easy Anti-Cheat. Other games
  using Easy Anti-Cheat may also work; see [Star Citizen](#star-citizen-easy-anti-cheat).
- **OpenKneeboard** and other OpenXR panels are interpolated with the game.

**Tray and overlay**

- Per-game settings, changed in the headset (**F10**) or through the desktop
  profile drop-down.
- Adjustable **Font size** in desktop Settings.
- An in-headset FPS counter and an information overlay that can sit at the
  bottom of your view or follow a controller.
- Reconfigurable keyboard shortcuts through **Configure keybinds...** in the tray.
- Optional DLSS 5 Neural Rendering (model DLL supplied separately).
- A `status.json` export for tools such as MSFS AutoFPS.

## Installation

1. Extract the complete archive to a writable folder. For an Easy Anti-Cheat
   game, use the **signed** ZIP when it is available.
2. If you want DLSS 5 Neural Rendering on NVIDIA, add its model DLL to the
   `ofxr` folder as described below.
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
Optimization can take several minutes. With the game closed, use
**Pre-compile TensorRT for found games...** on NVIDIA or
**Prepare Vulkan for found games...** on Radeon from the RIFE tray menu.
For further installation and cache guidance, see the [RIFE guide](docs/RIFE.md).

### Neural Rendering installation

Place your own **`nvngx_dlssnr.dll`** model in the extracted package's **`ofxr`**
folder **before opening OFXR**. Turn on Neural Rendering in the settings when
you want to use it.

The model is not included in the ZIP. It is different from the included
**`nvngx.dll_dlssnr.dll`** forwarder; keep that file in place.

## Usage

### Global usage

The best settings depend on the game, mod, GPU, headset resolution and OpenXR
runtime. Compare options in the same representative scene and aim for a stable
headset refresh rate before increasing image quality.

Turn off your VR software's own frame interpolation, such as SteamVR Motion
Smoothing, Meta ASW, Virtual Desktop SSW, Pimax Smart Smoothing or Pico Frame
Interpolation, while using OFXR. Choose a refresh rate your game and generator
can sustain: ordinary 2X needs roughly half the headset frame rate from the game,
3X roughly a third and 4X roughly a quarter. AER framegen has a different role;
see the mod-specific sections below.

#### Choosing a frame generator

| Generator | What to expect |
| --- | --- |
| **NVIDIA OFA** | A lightweight option on supported NVIDIA cards. Choose **OpticalFlow → NVIDIA**. The information overlay shows **Nvidia OFA**. |
| **FidelityFX** | Optical flow frame generation on AMD and NVIDIA cards. Choose **OpticalFlow → FidelityFX**. |
| **RIFE** | Can reduce ghosting around moving characters, especially in third-person games. It usually costs more GPU time, and low **Quality** presets can shimmer. |
| **Hybrid** | Uses compatible game motion and depth to keep moving objects clearer. In supported modes it can fall back to optical flow. Enable DLSS or use [OptiScaler on Radeon](#amd-radeon-with-optiscaler) for game motion data. |
| **FSR 3.1** | Requires compatible game motion and depth from DLSS or [OptiScaler on Radeon](#amd-radeon-with-optiscaler). |
| **DLSS-G** | NVIDIA frame generation for supported graphics cards and games with DLSS enabled. |

Quality and artifacts vary by scene and configuration. Lower **Flow resolution**
under **Flow tuning** to reduce GPU load with **OpticalFlow** or **Hybrid**. Available
multipliers depend on the generator, game, OpenXR runtime and GPU. **AER Frame Gen**
offers **2X** and, on compatible setups, **4X**.

For Hybrid, **Thin object fix** helps keep wires and railings visible, and
**HUD fix** helps keep HUD and cockpit instruments steady during turns. Both
can add GPU cost.

**DLSS-G preset** offers **A Full** and **C Lite** where supported. Restart
the game after changing it.

#### Per-game settings

OFXR saves a profile for each game's executable under
**`%LOCALAPPDATA%\ofxr-bridge\Profiles`**. In the desktop Settings window, use the
**profile drop-down** to select and edit a game, including when that game is
closed. **Global default** supplies the starting settings for new game profiles.
Changes made through the in-game menu are saved to that game's profile.
Change **Font size** at the bottom of desktop Settings.

#### Reading the meters

Use OFXR's own FPS counter or information overlay when comparing settings.
Other counters may report the game's input FPS rather than OFXR's output FPS.
Under **Overlay**, use **Counter type** to choose a corner counter, the bottom
information overlay or the controller-following overlay.

- **Green information-overlay numbers:** the selected generation and processing
  stages are working. **Red:** a selected stage is not running; read the status.
- A **green FPS counter** means frame generation is active; **blue** means
  OSR/AFW reconstruction is producing frames; **red** means neither is active.
- With **AER framegen**, read its separate **ACTIVE / BYPASS / NO CONFIRMED OUTPUT**
  state and **Out / Byp** counts. The ordinary generator state alone does not
  confirm AER reconstruction. **Paired releases; AER phase assumed** means the
  input's temporal phase is being taken from your selected AER settings.

**Generation**, **Delivery** and **Cycle minimum** describe processing and delivery
through OFXR and the runtime. Cycle minimum is not complete input-to-photon latency.

### Luke Ross usage

Use a recent Luke Ross mod and choose between **OSR/AFW reconstruction with
ordinary frame generation** and **AER framegen**. OSR/AFW and the native-guide
AER methods require a game in the [compatible list](#compatible-luke-ross-games).

**Set up the Luke Ross mod first:**

1. Select **Legacy AER** in the REAL VR menu. Disable AER V2, AER 1/2 and other
   built-in interpolation or AER correction modes.
2. Lower the **Reduce shaking** slider.
3. Turn off **Camera rotation compensation**, where offered. It can make
   gamepad or vehicle turns look stepped when combined with OFXR reconstruction.
4. For **OSR/AFW**, enable **DLSS Super Resolution or Ray Reconstruction** in the
   game. DLSS is also required for Hybrid, FSR 3.1 or DLSS-G with AER framegen.

#### OSR / AFW

**OSR** is OFXR's own alternative to **AFW**, with less ghosting. It generally
works best together with ordinary frame generation: OSR rebuilds the eye skipped
by Legacy AER, then the frame generator adds frames between the reconstructed
stereo pairs.

Turn off **AER Frame Gen**, then open **Reconstruction** and set **Method**
to **OSR** or **AFW**. For frame generation alongside reconstruction, choose
**OpticalFlow**, **RIFE** or **Hybrid**.

With either method, a game's HUD or overlay icons can double during movement,
including strafing or turning with a gamepad. Check the observations below.

**Frame Reconstruction only** disables the extra frame-generation stage while
keeping OSR/AFW stereo reconstruction. It can improve performance when the game
already reaches the required refresh rate. Restart the game after changing it.

#### AER framegen

Select your generator and enable **AER Frame Gen** under **Frame generation**.
Leave **Frame Reconstruction only** off; restart the game if you changed it.
AER Frame Gen uses the selected generator to reconstruct the other eye at the
correct point in time. Start with **2X**. On compatible setups, **4X** adds a
stereo frame between reconstructed pairs, latency is usually sub-optimal in **4X**.

This can cost more performance than OSR with ordinary frame generation, but it
keeps the HUD clean in the tested cases. Choose the method that gives you the
best balance of HUD clarity, smoothness and performance.

For the games below, compatible DLSS guides also make **Hybrid**, **FSR 3.1** and
**DLSS-G** available with AER framegen. **Hybrid** is the recommended starting
point. Use the AER state in the information overlay to check that reconstruction
is active.

#### Compatible Luke Ross games

These games support the listed Luke Ross reconstruction paths. HUD observations
below concern **OSR/AFW**; empty cells have no recorded observation yet. HUD or
overlay icons may double while moving, strafing or rotating with a gamepad.
For **Days Gone** OSR, install **DaysGoneDLSS** alongside the Luke Ross mod and
enable DLSS in the game.

| Game | HUD observations |
| --- | --- |
| Avatar: Frontiers of Pandora | HUD correct |
| Crimson Desert | HUD correct; overlay icons double |
| Cyberpunk 2077 | HUD correct |
| Days Gone | |
| Dead Space (2023) | HUD double; overlay icons correct |
| DOOM: The Dark Ages | HUD double |
| Ghost of Tsushima | HUD double |
| Grand Theft Auto V Enhanced | HUD double |
| Horizon Forbidden West | HUD double |
| Indiana Jones and the Great Circle | HUD double |
| Kingdom Come: Deliverance II | HUD correct |
| Marvel's Spider-Man Remastered | HUD correct |
| Marvel's Spider-Man: Miles Morales | HUD correct |
| Red Dead Redemption 2 | HUD correct |
| Star Wars Outlaws | HUD double |
| The Last of Us Part I | HUD double |
| Uncharted: Legacy of Thieves Collection | HUD double |

#### Headset-matched resolution

The experimental **LR resolution fix** matches the render size to the headset
in selected games. It uses SteamVR and needs R.E.A.L. VR Early Access **2611.27.2**.
Other Luke Ross builds will NOT work.

1. Launch the game once in VR so OFXR can measure it.
2. Open **LR resolution fix** in desktop or headset Settings and select the game.
3. Where **Enable** is available, turn it on, restart the game and follow the
   instructions shown for that game. In **Kingdom Come: Deliverance II**, choose
   the new resolution in the game's video menu. For **Crimson Desert**, follow
   the manual instructions shown in the tab.

### UEVR

Use a compatible UEVR build and select **OpenXR**. With **Native Stereo**,
use ordinary frame generation with **AER Frame Gen** off.

For **OSR** with **Alternating / AFR**:

1. In UEVR, set **Rendering Method** to **Alternating / AFR** and
   **Synchronization** to **Very Late**.
2. Enable **Ghosting Fix** and leave the **SplitScreen / SceneView**
   compatibility fixes off.
3. Run the game in **DirectX 12** with **DLSS** enabled.
4. In OFXR, turn off **AER Frame Gen** and choose **OSR** under
   **Reconstruction → Method**.

For **AER Frame Gen** with **Alternating / AFR**, start with **Very Late**.
**Late** also works for AER eye timing. Enable **Ghosting Fix** for **Hybrid**,
**FSR 3.1** and **DLSS-G**. It is optional with **OpticalFlow** alone. In OFXR,
turn off **Frame Reconstruction only** and restart the game if you changed
it. Select a generator and enable **AER Frame Gen** under **Frame generation**.

If one eye keeps shimmering or resetting with **Ghosting Fix** enabled, use
PureDark's UEVR fork and enable **Ghosting Fix** and **Bootstrap Separate View
States**. Save the UEVR configuration and restart the game.

### REFramework and MUTAR

For REFramework games running in **stereo**, use ordinary OFXR frame generation.

For MUTAR's **AER** modes, turn off the mod's interpolation, warp and other AER
reconstruction fixes so that it supplies plain AER. Then enable **AER framegen**
under **Frame generation** in OFXR and choose your generator. Aim to reach the headset's
refresh rate for the best results. The difference can be subtle in a quiet scene;
turning the camera makes the temporal alignment easier to judge.

### Microsoft Flight Simulator 2024

MSFS 2024 supports frame generation and Neural Rendering with compatible
DLSS settings, including the simulator's foveated rendering. OFXR 0.4.0 also
improves ReShade compatibility for the settings overlay and DLSS Frame Generation.

#### OpenKneeboard

Compatible OpenXR panels, including OpenKneeboard, can have their images and poses
interpolated alongside the game. This includes panels with separate textures or
shared texture atlases. HUD elements already drawn into a game's eye images are
part of those images; SteamVR overlays use a separate path.

#### status.json and AutoFPS

Enable **Export status.json** under **Settings / Logging** to write OFXR's live
state once a second, including whether it is enabled or paused, the multiplier,
game and headset frame rates, and the latency.
[MSFS AutoFPS](https://github.com/ResetXPDR/MSFS_AutoFPS) can read it to maintain the
simulator's target frame rate. See the [status.json format](docs/STATUS_JSON.md).

### Star Citizen (Easy Anti-Cheat)

Use the **signed** ZIP for Star Citizen when it is available. Easy Anti-Cheat
requires a signature on OFXR's tray, OpenXR and Vulkan layers, and NGX
forwarders. Enable the tray before starting the game.

Optical flow, Hybrid and DLSS-G have been tested with SteamVR and VDXR. Other
OpenXR games using Easy Anti-Cheat may also work, but have not been verified.
An unsigned build, including one you compile yourself, is not suitable for this
path unless it is signed.

> [!CAUTION]
> OFXR is an independent project, not endorsed by Cloud Imperium Games or Easy
> Anti-Cheat. Using it with an anti-cheat protected game is at your own risk:
> we accept no responsibility for any account action, ban or other
> consequence. Check the game's terms of service before you play.

### Assetto Corsa

The [OptiScaler V33042 add-on](https://github.com/tig3rmast3r/OFXR-Bridge/releases/download/v0.4.0/OptiScaler-Assetto-Corsa-V33042.zip) provides DLSS upscaling, OFXR and optional DLSS 5 Neural Rendering for Assetto Corsa in VR. Download it separately from the standalone bridge.

1. Install an appropriate CSP version. Testing used **0.3.0-preview675**.
2. Disable MSAA under **Assetto Corsa / Video / Quality**.
3. Under **CSP / Extra FX**, enable **Allow in VR**.
4. Under CSP's upscaling settings, select the **OptiScaler** method and use **DLSS** as the base upscaler to intercept. Choose the desired DLSS quality.
5. Run the game once so CSP installs its OptiScaler integration, then close the game.
6. Extract the add-on archive and run its **`Install-Assetto.ps1`** installer, pointing it at the game folder containing **`acs.exe`**. Follow the add-on README. The installer backs up affected files and installs the modified DLL in the active CSP OptiScaler cache.
7. **Optional:** for DLSS 5 Neural Rendering, supply your own **`nvngx_dlssnr.dll`** beside `acs.exe`. Keep the OFXR tray enabled when launching the game.

Keep CSP's method set to **OptiScaler**. The add-on includes the required DLSS SR/FG runtime files; the DLSS 5 Neural Rendering model is not included. Do not place the modified `version.dll` beside `acs.exe`: it belongs in the CSP OptiScaler cache selected by the installer.

### Other games and mods

Testing outside the configurations described above is partial. If a specific
game or mod does not work, please open a [GitHub issue](https://github.com/tig3rmast3r/OFXR-Bridge/issues)
with the game, mod, GPU, OpenXR runtime and OFXR settings, plus a diagnostic log
when available. See [Reporting problems](#reporting-problems).

## Known issues

- OSR in Luke Ross mod relies on the game's DL(S)SS motion vectors, which are not perfect; artifacts
  can remain in the reconstructed eye. HUD observations are listed in the
  [Luke Ross table](#compatible-luke-ross-games).
- **Cheeky Foveated DLSS in Luke Ross games** needs a fix on the Cheeky Foveated DLSS side.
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

Use the [v0.4.0 source](https://github.com/tig3rmast3r/OFXR-Bridge/tree/v0.4.0) and follow the [Windows build and packaging instructions](docs/BUILDING_RIFE.md).

For the RIFE runtime and complete release packaging, also see
[Building and packaging RIFE](docs/BUILDING_RIFE.md).

## License

The combined standalone distribution is licensed under [GPL-3.0](https://github.com/tig3rmast3r/OFXR-Bridge/blob/main/LICENSE). Original components and third-party libraries retain their respective notices and licenses; proprietary providers have their own terms. See [attribution and third-party notices](https://github.com/tig3rmast3r/OFXR-Bridge/blob/main/licenses/ATTRIBUTION.md).

## Credits

- **Djules:** improvements to the 0.2.x route, 3X frame generation, SteamVR behaviour, Vulkan support, expanded Luke Ross guide/camera handling and OSR (OFXR Stereo Reconstruction).
- **Elliottate:** hybrid frame generation, DLSS-G integration and the on-screen information meter.
- **PureDark:** AFW provider.
- **OptiScaler and RenoDX contributors:** components used by the capture and integration paths.
- **Khronos, NVIDIA, AMD and Dear ImGui contributors:** APIs, SDKs and libraries used by the project.

See the attribution file for component details and licensing notices.

## Support

If you find OFXR-BRIDGE useful and want to support its development, you can support the project on Ko-fi.
[Tig3rmast3r](https://ko-fi.com/tig3rmast3r)
[Djules](https://ko-fi.com/djules)
