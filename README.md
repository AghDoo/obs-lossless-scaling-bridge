# obs-lossless-scaling-bridge

Headless **Lossless Scaling** (LSFG 3.1 Frame Generation + GPU Upscaling/Sharpening) **Effect Filter** plugin for OBS Studio 33+ (Direct3D 11).

Built specifically so capture card sources such as **AVerMedia GC551G2 (`GC551G2_TypeA`, 1080p 23.976 FPS)** can be frame-interpolated to OBS's canvas framerate (e.g. **30 FPS**) and optionally upscaled/sharpened in VRAM on OBS's own D3D11 device — without launching the Lossless Scaling GUI overlay or desktop capture.

## Features

- **Headless Direct3D 11 Bridge (`Lossless.dll` v3.2.1 / LSFG 3.1)**
  - Drives Lossless Scaling's internal `LSFG3` optical flow interpolator and scaling compute pipeline directly on OBS's `ID3D11Device` (`gs_get_device_obj()`).
  - Preserves OBS's D3D11 compute-shader state via an RAII state guard (`ID3D11ComputeShader`, SRVs, UAVs, samplers, constant buffers).
  - Verifies `Lossless.dll` PE `TimeDateStamp` (`0x68914EFB`) and `SizeOfImage` (`0x00732000`) before binding internal offsets.
- **Fractional 23.976 → 30 FPS Frame Generation**
  - **Fixed Cadence (Recommended)**: Advances cleanly across the `23.976 / 30 ≈ 0.7992` cadence (`0.0 → 0.8 → 0.6 → 0.4 → 0.2`) using GPU pixel-probe duplicate detection, avoiding micro-stutter from capture-card USB delivery jitter, and automatically settles on static frames.
  - **Adaptive Timestamp**: Estimates source frame intervals dynamically when input cadence varies.
  - Configurable **Flow Scale (25–100%)** and **Performance Mode**.
- **All Lossless Scaling Algorithms (Standalone or Paired with LSFG 3.1)**
  - `Off` (native resolution pass-through from LSFG or raw source)
  - `LS1` (Balanced / Performance + Sharpness 1–10)
  - `AMD FSR` (Original / Optimized + Sharpness 1–10)
  - `NVIDIA Image Scaling (NIS)` (Sharpness 1–10)
  - `SGSR`
  - `Bicubic CAS` (Sharpness 1–10)
  - `Anime4K` (`Small (S)` / `Medium (M)` / `Large (L)` / `Very Large (VL)` / `Ultra Large (UL)` + `VRS`)
  - `xBR`, `Sharp Bilinear`, `Integer`, `Nearest`
  - Supports `1.0x` sharpening at native resolution or up to `4.0x` filter output scaling (`get_width` / `get_height` updated automatically).
- **Zero External Compiler Prerequisites**
  - `scripts\build.ps1` auto-detects MSVC or Zig, downloads portable `zig` into `.tools\zig` if no compiler is present, generates `build\obs.lib` from `cmake\obs.def`, and statically links the C++ runtime so the plugin has zero extra DLL dependencies.

## Requirements

- Windows 10/11 x64
- OBS Studio 33.x (`Renderer: Direct3D 11`)
- Local installation of **Lossless Scaling v3.2.1** (`E:\Program Files (x86)\Steam\steamapps\common\Lossless Scaling\Lossless.dll`, or custom path configured in the filter properties)

## Build & Test

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\build.ps1
.\build\test-headless-lsfg.exe
```

Outputs in `build\`:
- `build\obs-lossless-scaling-bridge.dll` — OBS Studio Effect Filter plugin
- `build\test-headless-lsfg.exe` — Standalone Direct3D 11 headless verification test (tests LSFG 3.1 `23.976 -> 30 FPS` cadence interpolation + `LS1`, `AMD FSR`, and `Anime4K` scaling)
- `build\obs-lossless-scaling-bridge\` — Ready-to-drag bundle for `C:\ProgramData\obs-studio\plugins\`
- `build\obs-studio\` — Ready-to-drag `obs-plugins` + `data` folders for the OBS installation root

## Install into OBS Studio (Manual Drag & Drop)

Choose either option:

1. **Per-machine plugins folder (recommended, no admin elevation needed)**:
   Drag `build\obs-lossless-scaling-bridge\` directly into `C:\ProgramData\obs-studio\plugins\`, giving:
   - `C:\ProgramData\obs-studio\plugins\obs-lossless-scaling-bridge\bin\64bit\obs-lossless-scaling-bridge.dll`
   - `C:\ProgramData\obs-studio\plugins\obs-lossless-scaling-bridge\data\locale\en-US.ini`
   - `C:\ProgramData\obs-studio\plugins\obs-lossless-scaling-bridge\data\locale\zh-TW.ini`

2. **OBS installation directory**:
   Drag `obs-plugins` and `data` from `build\obs-studio\` into `D:\Program Files\obs-studio\` (merge folders), giving:
   - `D:\Program Files\obs-studio\obs-plugins\64bit\obs-lossless-scaling-bridge.dll`
   - `D:\Program Files\obs-studio\data\obs-plugins\obs-lossless-scaling-bridge\locale\en-US.ini`
   - `D:\Program Files\obs-studio\data\obs-plugins\obs-lossless-scaling-bridge\locale\zh-TW.ini`

## Using in OBS Studio

1. Confirm OBS Settings → **Advanced** → **Video** → **Renderer** is `Direct3D 11` (and Video FPS matches your canvas target, e.g., `30`).
2. Right-click `GC551G2_TypeA` → **Filters** → **+** under **Effect Filters** → select **Lossless Scaling Bridge (LSFG 3.1 / Upscaler)** (`Lossless Scaling Bridge (LSFG 3.1 補幀 / 縮放)`).
3. Verify `Lossless.dll Path`, enable **Frame Generation**, keep **Cadence Mode = Fixed Cadence** and **Source FPS = 23.976** (or configure any upscaler).
