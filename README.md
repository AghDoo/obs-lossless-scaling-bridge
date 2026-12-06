# obs-lossless-scaling-bridge

Headless **Lossless Scaling** (LSFG 3.1 Frame Generation + GPU Upscaling/Sharpening) **Effect Filter** plugin for OBS Studio 33+ (Direct3D 11).

Designed so capture cards and video sources (e.g., 23.976 / 24 / 30 FPS feeds) can be frame-interpolated to your OBS canvas framerate (e.g., 30 / 60 / custom FPS) and optionally upscaled or sharpened directly in VRAM on OBS's active Direct3D 11 GPU — without launching the Lossless Scaling GUI overlay or desktop capture.

## Features

- **Selectable Compute GPU (Zero-Copy Same-GPU or Async Cross-GPU Offload)**
  - Lists all hardware Direct3D 11 GPUs on the system (software/WARP adapters excluded), persisted by stable adapter ID.
  - **Auto (Follow OBS GPU)** runs directly on OBS's active `ID3D11Device` (`Zero-Copy`, 0 extra transfer overhead).
  - Selecting a secondary GPU offloads LSFG 3.1 and scaling onto that GPU using an **asynchronous 1-frame pipelined worker thread** so OBS's graphics thread stays non-blocking, with automatic `Cross-GPU Shared` (`OpenSharedResource1` + `IDXGIKeyedMutex`) and `Cross-GPU Staging` fallback.
- **Headless Direct3D 11 Bridge (`Lossless.dll` v3.2.1 / LSFG 3.1)**
  - Runs Lossless Scaling's internal `LSFG3` optical flow interpolator and scaling compute shaders directly on OBS's `ID3D11Device` (`gs_get_device_obj()`).
  - Preserves OBS's D3D11 compute-shader pipeline state via an RAII state guard (`ID3D11ComputeShader`, SRVs, UAVs, samplers, constant buffers).
  - Validates `Lossless.dll` PE `TimeDateStamp` (`0x68914EFB`) and `SizeOfImage` (`0x00732000`) before binding internal entry points.
  - Auto-detects standard Steam / SteamLibrary install locations (`C:`–`F:`) by default, or accepts any custom path in the filter settings.
- **Frame Generation (LSFG 3.1)**
  - **Adaptive Mode**: Estimates source frame intervals dynamically and interpolates toward **Target FPS** (`Follow OBS Canvas FPS`, `30`, `60`, or `Custom 10–240`), with configurable **Timestamp Tolerance**.
  - **Fixed Mode**: Uses a fixed **Multiplier (`2x–20x`)** cadence driven by GPU pixel-probe duplicate detection, settling cleanly on static frames.
  - Configurable **Flow Scale (`25–100%`)**, **Performance** mode, and automatic scene-cut / long-pause / extreme-luma smear protection.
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
  - `scripts\build.ps1` auto-detects MSVC or Zig, downloads portable `zig` into `.tools\zig` if no compiler is present, generates `build\obs.lib` from `cmake\obs.def`, and links the plugin with minimal dependencies.

## Requirements

- Windows 10/11 x64
- OBS Studio 33.x (`Renderer: Direct3D 11`)
- A legitimately purchased local installation of **Lossless Scaling v3.2.1** (`Lossless.dll`, `TimeDateStamp=0x68914EFB`, `SizeOfImage=0x00732000`)

## Build & Test

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\build.ps1
.\build\test-headless-lsfg.exe
```

You can override the DLL path used by the headless test via `LOSSLESS_DLL_PATH`:

```powershell
$env:LOSSLESS_DLL_PATH = "C:\Path\To\Lossless Scaling\Lossless.dll"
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
   Drag `build\obs-lossless-scaling-bridge\` into `C:\ProgramData\obs-studio\plugins\`, giving:
   - `C:\ProgramData\obs-studio\plugins\obs-lossless-scaling-bridge\bin\64bit\obs-lossless-scaling-bridge.dll`
   - `C:\ProgramData\obs-studio\plugins\obs-lossless-scaling-bridge\data\locale\en-US.ini`
   - `C:\ProgramData\obs-studio\plugins\obs-lossless-scaling-bridge\data\locale\zh-TW.ini`

2. **OBS installation directory**:
   Drag `obs-plugins` and `data` from `build\obs-studio\` into `C:\Program Files\obs-studio\` (merge folders), giving:
   - `C:\Program Files\obs-studio\obs-plugins\64bit\obs-lossless-scaling-bridge.dll`
   - `C:\Program Files\obs-studio\data\obs-plugins\obs-lossless-scaling-bridge\locale\en-US.ini`
   - `C:\Program Files\obs-studio\data\obs-plugins\obs-lossless-scaling-bridge\locale\zh-TW.ini`

## Using in OBS Studio

1. Confirm OBS Settings → **Advanced** → **Video** → **Renderer** is `Direct3D 11` (and Video FPS matches your target output, e.g., `30` or `60`).
2. Right-click your capture card or video source → **Filters** → **+** under **Effect Filters** → select **Lossless Scaling Bridge (LSFG 3.1 Frame Gen / Scaling)** (`Lossless Scaling Bridge (LSFG 3.1 畫格生成 / 縮放)`).
3. Verify `Lossless.dll Path`, enable **Frame Generation**, choose **Mode** (`Adaptive` or `Fixed`) and **Target** / **Multiplier**, or configure any scaling/sharpening algorithm.

## Disclaimer

This is an unofficial community bridge plugin and is **not affiliated with or endorsed by Lossless Scaling or OBS Studio**. This repository does **not** include, redistribute, or bypass licensing for `Lossless.dll` or any proprietary Lossless Scaling assets — you must provide your own legally purchased local installation of Lossless Scaling.

## License

Licensed under the **GNU General Public License v2.0** — see [LICENSE](LICENSE).
