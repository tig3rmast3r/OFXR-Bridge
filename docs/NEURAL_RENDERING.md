# Neural Rendering (DLSS 5)

**DLSS 5 Neural Rendering** enhances surface detail, lighting, and contrast
inside your VR headset on **NVIDIA GPUs**. It works in **both DLSS and
non-DLSS OpenXR games**, using built-in **Post-tonemap** processing when DLSS
is not active.

You can use either of two user-supplied model options:

- **NVIDIA NGX (`nvngx_dlssnr.dll`)** — NVIDIA's standard presets (**Default**,
  **Original (A)**, **Optimized (B)**, **C**).
- **Hosted FP8 / INT8 Pass-in-one models** — single-pass alternatives from
  [wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass](https://github.com/wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass)
  that replicate **2x or 3x NR in one pass** for better performance and lower
  VRAM use, without needing `nvngx_dlssnr.dll`.

See the [README](../README.md) for general setup, the [Foveated rendering
guide](FOVEATED.md) for cutting GPU cost, and the [troubleshooting
guide](TROUBLESHOOTING.md) if something goes wrong.

## Contents

- [Setup](#setup)
- [Hosted FP8 / INT8 Pass-in-one models](#hosted-fp8--int8-pass-in-one-models)
- [Recommended way to run it](#recommended-way-to-run-it)
- [Injection stages](#injection-stages)
- [Tuning and comparing the look](#tuning-and-comparing-the-look)

## Setup

Neither `nvngx_dlssnr.dll` nor the hosted `nvfp4` model packs are included in
OFXR-BRIDGE ZIPs. You can install one or both and switch models live in
Settings.

### Option A: NVIDIA NGX (`nvngx_dlssnr.dll`)

1. Place your own **`nvngx_dlssnr.dll`** in one of these locations:
   - **`%LOCALAPPDATA%\ofxr-bridge\`** *(recommended — shared across OFXR
     updates; desktop Settings also offers an **Open folder** button)*
   - **`<OFXR folder>\ofxr\`** *(before opening OFXR)*
   - **`<game folder>\`** *(next to the game's `.exe`)*
   - Keep the included **`nvngx.dll_dlssnr.dll`** forwarder in `ofxr`.
2. Open Settings (**F10** in the headset or **Settings...** in the tray), go to
   **Neural Rendering**, pick an **NVIDIA** option under **Model**, and turn
   Neural Rendering on.
   - If you copied `nvngx_dlssnr.dll` into `%LOCALAPPDATA%\ofxr-bridge\` while
     the game was already running, toggle Neural Rendering **off and back on**.

### Option B: Hosted FP8 / INT8 Pass-in-one models

1. Download a release (tested with **v0.10.3.3**) from
   [wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass Releases](https://github.com/wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass/releases)
   ([project page](https://github.com/wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass)).
2. Copy its **`nvfp4`** folder (keeping its `fp8\` and/or `int8\` subfolders)
   into one of these locations:
   - **`%LOCALAPPDATA%\ofxr-bridge\nvfp4`** *(recommended — shared across OFXR
     updates; desktop Settings also offers an **Open models folder** button)*
   - **`<OFXR folder>\ofxr\nvfp4`**
   - **`<game folder>\nvfp4`** or **`<game folder>\OptiScaler\nvfp4`**
3. Open **Settings → Neural Rendering**, pick an **FP8** or **INT8** option
   under **Model**, leave **2x NR** **off** for Pass-in-one models, and turn
   Neural Rendering on.
   - If you copied `nvfp4` while the game was already running, toggle Neural
     Rendering **off and back on**.
   - No `nvngx_dlssnr.dll` is needed.

## Hosted FP8 / INT8 Pass-in-one models

OFXR runs these models natively on **NVIDIA RTX 30, 40, and 50 series** GPUs
(with a recent NVIDIA driver) without `nvngx_dlssnr.dll`. They work across all
three stages (**Post-tonemap**, **Before SR**, **After SR**), with **Foveated
NR**, and in both DLSS and non-DLSS games.

| Model | What it does |
| --- | --- |
| **FP8 2xPass-in-one** | Single-pass 2x-NR look (FP8) |
| **FP8 3xPass-in-one** | Single-pass 3x-NR look (FP8) |
| **INT8 Original** / **INT8 Original (Alt)** | Single-pass INT8 variants |
| **INT8 2xPass-in-one** / **INT8 2xPass-in-one (Alt)** | Single-pass 2x-NR look (INT8) |

> [!TIP]
> Suggested starting point: **Style: Cinematic**, **Local structure: 0.5**,
> **Local tone: 0.8**, with **2x NR** **off** on Pass-in-one models.

## Recommended way to run it

Running DLSS 5 over the full VR image is heavy on the GPU. For smooth frame
rates:

- Turn on **Foveated NR** (one click right in the **Neural Rendering** tab, or
  via the [Foveated](FOVEATED.md) tab). It runs Neural Rendering only where you
  look and blends smoothly into the edges, cutting Neural Rendering GPU cost by
  about **65–75%**—even when Foveated DLSS is off.
- For a stronger multi-pass look without double-pass cost, use a hosted
  **Pass-in-one** model with **2x NR** **off**.
- If you prefer full-frame Neural Rendering, lower **Resolution** to
  **50–70%**.
- Turning Neural Rendering off automatically frees its GPU memory.

## Injection stages

Under **Stage**, choose where Neural Rendering runs:

- **Post-tonemap** *(default)*: Runs on the finished VR eye image before frame
  generation. Delivers strong contrast and detail punch, and works in **both
  DLSS and non-DLSS OpenXR games** (also acts as an automatic fallback when
  DLSS is absent).
- **Before SR** / **After SR:** For games with DLSS (including through
  OptiScaler), runs before or after DLSS upscaling.

## Tuning and comparing the look

- **Strength & look:** Adjust **Detail**, **Colour**, and **Intensity**, and
  pick a **Model** and **Style** (**Standard**, **Natural**, or **Cinematic**).
- **Compare:** Turn on **Side by side** to split each eye 50/50 in VR (original
  vs. Neural Rendering) while keeping **Foveated NR** active, or choose **Wipe**
  and **Swap sides** to sweep the split line across your view.
- **2x NR:** Adds an optional second Neural Rendering pass (uses extra GPU time
  and VRAM). Leave it **off** with **Pass-in-one** models. Open **Second pass
  options** and enable **Custom pass 2 settings** to give the second pass its
  own **Pass 2 model**, style, or strength.
- **Model options:** Fine-tune **Local structure**, **Local tone**, **Global
  tone**, **Skin structure**, and **HDR exposure** (set **Auto (all)** to
  lift dark scenes in HDR games).
