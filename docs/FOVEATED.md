# Foveated rendering

Foveated rendering keeps full sharpness where you look while lowering work
around the outer edges of your view. It gives you extra GPU headroom—for higher
frame rates or sharper center visuals—and works **with or without eye tracking**,
even when Frame Generation is turned off.

See the [README](../README.md) for general setup, the [Neural Rendering
guide](NEURAL_RENDERING.md) for DLSS 5, and the [troubleshooting
guide](TROUBLESHOOTING.md) if something does not look right.

## Contents

- [Quick start](#quick-start)
- [The three foveated features](#the-three-foveated-features)
- [Tuning tips](#tuning-tips)

## Quick start

1. Open **Foveated** in Settings (**F10** in the headset or **Settings...** in
   the tray) and flip the top **Foveated** switch—or turn on only the features
   you want under **Active for**.
2. Choose your **Tracking** mode:
   - **Dynamic:** Follows your eyes in real time if your headset and OpenXR
     runtime support eye tracking (automatically holds the center if tracking
     is unavailable).
   - **Fixed:** Keeps the sharp box centered straight ahead on each lens.
3. Pick a **Size preset**:
   - **Tight (32%):** Best for **Dynamic** eye tracking for maximum GPU savings.
   - **Balanced (45%):** Default sweet spot for **Fixed** mode.
   - **Wide (60%):** Extra-wide sweet spot for wide-FOV headsets.

> [!NOTE]
> Disable external foveated DLSS mods (such as Cheeky Foveated DLSS) when
> using OFXR's built-in **Foveated DLSS**.

## The three foveated features

Each feature can be toggled on its own under **Active for**, even if the others
are off:

- **Foveated DLSS** *(NVIDIA GPU)*: Splits DLSS Super Resolution (and Ray
  Reconstruction) into a full-quality center box and a lighter outer periphery
  across DirectX 12, DirectX 11, Vulkan, and OptiScaler. You can choose a
  sharper **Center preset** (such as K, J, M, or L) while keeping the edges
  lighter (**Periphery scale** down to 25%) or using **Off (Bilinear)** for
  maximum savings. A live card in the menu shows your measured GPU savings and
  estimated FPS boost.
- **Foveated Neural Rendering** *(NVIDIA GPU)*: Runs DLSS 5 only inside the
  center box and blends it smoothly into the edges, cutting Neural Rendering GPU
  cost by about **65–75%**. Works even when Foveated DLSS is off.
- **Foveated Hybrid & OSR** *(NVIDIA and AMD Radeon)*: Focuses Hybrid's **Thin
  object fix** and high-detail OSR reconstruction on the center while using
  faster shading around the edges. Works even when Foveated DLSS is off.

## Tuning tips

- **Show box outline:** Draws a thin border around the sharp area in your
  headset so you can dial in **Width**, **Height**, **Mask shape**
  (**Rectangle** or **Ellipse**), and **Edge blend** (softness of the border).
- **Gaze smoothing** *(Dynamic mode)*: Calms tiny eye-tracker jitters when
  looking steadily at something while keeping quick eye movements snappy
  (`35%` is a good starting point).
- **Use OpenXR optical center:** Centers the sharp box on each lens's actual
  optical center rather than the raw middle of the image. Leave on for most
  headsets.
- **Swap eyes:** Flip this if left/right eye alignment or offsets look reversed
  in an alternate-eye game.
