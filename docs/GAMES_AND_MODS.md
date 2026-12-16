# Game and mod guides

Setup notes and game-specific recommendations for **OFXR-BRIDGE**. For
installation, frame-generator selection and general usage, see the
[README](../README.md); for diagnostics, see the
[troubleshooting guide](TROUBLESHOOTING.md).

## Contents

- [Luke Ross usage](#luke-ross-usage)
  - [OSR / AFW](#osr--afw)
  - [AER framegen](#aer-framegen)
  - [Compatible Luke Ross games](#compatible-luke-ross-games)
  - [Headset-matched resolution](#headset-matched-resolution)
- [UEVR](#uevr)
- [REFramework and MUTAR](#reframework-and-mutar)
- [Microsoft Flight Simulator 2024](#microsoft-flight-simulator-2024)
  - [OpenKneeboard](#openkneeboard)
  - [status.json and AutoFPS](#statusjson-and-autofps)
- [Star Citizen (Easy Anti-Cheat)](#star-citizen-easy-anti-cheat)
- [Assetto Corsa](#assetto-corsa)
- [Other games and mods](#other-games-and-mods)

## Luke Ross usage

Use a recent Luke Ross mod and choose between **OSR/AFW reconstruction with
ordinary frame generation** and **AER framegen**. OSR/AFW and the native-guide
AER methods require a game in the [compatible list](#compatible-luke-ross-games).

**Set up the Luke Ross mod first:**

1. Use **OpenXR** in the REAL VR mod (OFXR does not attach when the mod runs in
   Oculus/LibOVR or OpenVR mode). On **Pimax** headsets, REAL VR may show a
   legacy warning recommending the Oculus runtime when it detects Pimax OpenXR;
   you can ignore that warning and stay on **Pimax OpenXR** by setting
   `PreferredAPI2=2` under `[RVR]` in `RealVR.ini`, or use **SteamVR** as your
   OpenXR runtime if needed.
2. Select **Legacy AER** in the REAL VR menu. Disable AER V2, AER 1/2 and other
   built-in interpolation or AER correction modes.
3. Lower the **Reduce shaking** slider.
4. Turn off **Camera rotation compensation**, where offered. It can make
   gamepad or vehicle turns look stepped when combined with OFXR reconstruction.
5. For **OSR/AFW**, enable **DLSS Super Resolution or Ray Reconstruction** in the
   game. DLSS is also required for Hybrid, FSR 3.1 or DLSS-G with AER framegen.

### OSR / AFW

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

### AER framegen

Select your generator and enable **AER Frame Gen** under **Frame generation**.
Leave **Frame Reconstruction only** off; restart the game if you changed it.
AER Frame Gen uses the selected generator to reconstruct the other eye at the
correct point in time. Choose **Stereo only (1X FPS)** to fill the missing eye
at native FPS, or **Stereo + 2X FPS** to also add an extra stereo frame between
pairs on compatible setups (latency is usually higher in **Stereo + 2X FPS**).

This can cost more performance than OSR with ordinary frame generation, but it
keeps the HUD clean in the tested cases. Choose the method that gives you the
best balance of HUD clarity, smoothness and performance.

For the games below, compatible DLSS guides also make **Hybrid**, **FSR 3.1** and
**DLSS-G** available with AER framegen. **Hybrid** is the recommended starting
point. Use the AER state in the information overlay to check that reconstruction
is active.

OFXR's built-in [Foveated rendering](FOVEATED.md) (**Foveated DLSS**, **Foveated
NR**, and **Foveated OSR**) works with Luke Ross games; disable external
foveated DLSS mods first. If left/right foveated alignment looks reversed,
toggle **Swap eyes** in the **Foveated** tab.

### Compatible Luke Ross games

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

### Headset-matched resolution

The experimental **LR resolution fix** matches the render size to the headset
in selected games. It uses SteamVR and needs R.E.A.L. VR Early Access **2611.27.2**.
Other Luke Ross builds will NOT work.

1. Launch the game once in VR so OFXR can measure it.
2. Open **LR resolution fix** in desktop or headset Settings and select the game.
3. Where **Enable** is available, turn it on, restart the game and follow the
   instructions shown for that game. In **Kingdom Come: Deliverance II**, choose
   the new resolution in the game's video menu. For **Crimson Desert**, follow
   the manual instructions shown in the tab.

## UEVR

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

For **AER Frame Gen** with **Alternating / AFR**, keep **Very Late**
synchronization. In OFXR, turn off **Frame Reconstruction only** and restart
the game if you changed it. Select a generator and enable **AER Frame Gen**
(**Stereo only (1X FPS)** or **Stereo + 2X FPS**) under **Frame generation** for
aligned eye views during quick turns.

OFXR warns in the overlay and tray if UEVR settings need adjustment (**Ghosting
Fix**, **Synchronization**, **SplitScreen**, or **SceneView**). If one eye
still shimmers or resets with Ghosting Fix on (for example, *Atomic Heart*), use
PureDark's UEVR fork with **Ghosting Fix** and **Bootstrap Separate View
States** enabled, save the UEVR config, and restart.

## REFramework and MUTAR

For REFramework games running in **stereo**, use ordinary OFXR frame generation.
Stock REFramework games running in **AFR** also support **OSR** reconstruction
with DLSS enabled.

For **Resident Evil 9 (RE9)**, use the builds from
[djules75/REFramework](https://github.com/djules75/REFramework/releases).

For MUTAR's **AER** modes, turn off the mod's interpolation, warp and other AER
reconstruction fixes so that it supplies plain AER. Then enable **AER framegen**
under **Frame generation** in OFXR and choose your generator. Aim to reach the headset's
refresh rate for the best results. The difference can be subtle in a quiet scene;
turning the camera makes the temporal alignment easier to judge.

## Microsoft Flight Simulator 2024

MSFS 2024 supports frame generation (including **5X / 6X** on Hybrid and
OpticalFlow) and Neural Rendering with compatible DLSS settings, including the
simulator's foveated rendering and ReShade compatibility.

Recommended MSFS 2024 VR Graphics settings:

- **NVIDIA Reflex Low Latency:** **Off**
- **Reprojection Mode:** **Depth**

Recommended OFXR settings for MSFS 2024:

- Turn on **Mouse cursor fix** under **Hybrid** for smooth cockpit mouse
  movement at full headset refresh rate.
- If you experience CPU stutters, switch **Pacing Priority** to **Smooth CPU**.

### OpenKneeboard

Compatible OpenXR panels, including OpenKneeboard, can have their images and poses
interpolated alongside the game. This includes panels with separate textures or
shared texture atlases. HUD elements already drawn into a game's eye images are
part of those images; SteamVR overlays use a separate path.

### status.json and AutoFPS

**Export status.json** under **Settings / Logging** is enabled by default and
writes OFXR's live state every 1.0 s, including whether it is enabled or paused,
the multiplier, game and headset frame rates, and the latency.
[MSFS AutoFPS](https://github.com/ResetXPDR/MSFS_AutoFPS) can read it to maintain the
simulator's target frame rate. See the [status.json format](STATUS_JSON.md).

## Star Citizen (Easy Anti-Cheat)

Use the **signed** ZIP attached to the release for Star Citizen. OFXR's tray,
OpenXR and Vulkan layers, and NGX forwarders need to be signed for Easy Anti-Cheat
to let them load. Enable the tray before starting the game.

Optical flow, Hybrid and DLSS-G have been tested with SteamVR and VDXR, and
built-in **Foveated DLSS** also works on Vulkan. Enable **HUD fix** (and adjust
**HUD strength** / **HUD edge margin** if needed) to keep cockpit instruments
steady at 3X and 4X. Other OpenXR games using Easy Anti-Cheat may also work,
but have not been verified. An unsigned build, including one you compile
yourself, is not suitable for this path unless it is signed.

> [!CAUTION]
> OFXR is an independent project, not endorsed by Cloud Imperium Games or Easy
> Anti-Cheat. Using it with an anti-cheat protected game is at your own risk:
> we accept no responsibility for any account action, ban or other
> consequence. Check the game's terms of service before you play.

## Assetto Corsa

An optional modified OptiScaler add-on provides DLSS upscaling, OFXR and optional DLSS 5 Neural Rendering for Assetto Corsa in VR. It is distributed separately from the standalone bridge.

1. Install an appropriate CSP version. Testing used **0.3.0-preview675**.
2. Disable MSAA under **Assetto Corsa / Video / Quality**.
3. Under **CSP / Extra FX**, enable **Allow in VR**.
4. Under CSP's upscaling settings, select the **OptiScaler** method and use **DLSS** as the base upscaler to intercept. Choose the desired DLSS quality.
5. Run the game once so CSP installs its OptiScaler integration, then close the game.
6. Extract the add-on archive and run its **`Install-Assetto.ps1`** installer, pointing it at the game folder containing **`acs.exe`**. Follow the add-on README. The installer backs up affected files and installs the modified DLL in the active CSP OptiScaler cache.
7. **Optional:** for DLSS 5 Neural Rendering, supply your own **`nvngx_dlssnr.dll`** beside `acs.exe`. Keep the OFXR tray enabled when launching the game.

Keep CSP's method set to **OptiScaler**. The add-on includes the required DLSS SR/FG runtime files; the DLSS 5 Neural Rendering model is not included. Do not place the modified `version.dll` beside `acs.exe`: it belongs in the CSP OptiScaler cache selected by the installer.

## Other games and mods

Testing outside the configurations described above is partial. If a specific
game or mod does not work, please open a [GitHub issue](https://github.com/tig3rmast3r/OFXR-Bridge/issues)
with the game, mod, GPU, OpenXR runtime and OFXR settings, plus a diagnostic log
when available. See [Reporting problems](../README.md#reporting-problems).
