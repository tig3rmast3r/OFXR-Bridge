# Neural Rendering (DLSS 5)

**DLSS 5 Neural Rendering** enhances surface detail, lighting, and contrast
inside your VR headset on **NVIDIA GPUs**. It works in **both DLSS and
non-DLSS OpenXR games**, using built-in **Post-tonemap** processing when DLSS
is not active.

See the [README](../README.md) for general setup, the [Foveated rendering
guide](FOVEATED.md) for cutting GPU cost, and the [troubleshooting
guide](TROUBLESHOOTING.md) if something goes wrong.

## Contents

- [Setup](#setup)
- [Recommended way to run it](#recommended-way-to-run-it)
- [Injection stages](#injection-stages)
- [Tuning and comparing the look](#tuning-and-comparing-the-look)

## Setup

1. Supply your own **`nvngx_dlssnr.dll`** model file and place it in OFXR's
   **`ofxr`** folder (or next to the game) **before opening OFXR**.
   - This NVIDIA file is not included in the ZIP. Keep the included
     **`nvngx.dll_dlssnr.dll`** forwarder in `ofxr`.
2. Open Settings (**F10** in the headset or **Settings...** in the tray), go to
   **Neural Rendering**, and turn it on.

## Recommended way to run it

Running DLSS 5 over the full VR image is heavy on the GPU. For smooth frame
rates:

- Turn on **Foveated NR** (one click right in the **Neural Rendering** tab, or
  via the [Foveated](FOVEATED.md) tab). It runs Neural Rendering only where you
  look and blends smoothly into the edges, cutting Neural Rendering GPU cost by
  about **65–75%**—even when Foveated DLSS is off.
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
  pick a **Preset** and **Style** (**Standard**, **Natural**, or
  **Cinematic**).
- **Compare:** Turn on **Side by side** to split each eye 50/50 in VR (original
  vs. Neural Rendering) while keeping **Foveated NR** active, or choose **Wipe**
  and **Swap sides** to sweep the split line across your view.
- **2x NR:** Adds an optional second Neural Rendering pass (uses extra GPU time
  and VRAM). Open **Second pass options** and enable **Custom pass 2 settings**
  to give the second pass its own preset, style, or strength.
- **Model options:** Fine-tune **Local structure**, **Local tone**, **Global
  tone**, **Skin structure**, and **HDR exposure** (set **Auto (all)** to
  lift dark scenes in HDR games).
