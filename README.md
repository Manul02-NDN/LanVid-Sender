# LanVid Sender v3.1.0

**LanVid Sender** is a cross-platform desktop multi-camera capture and ultra-low-latency LAN video/audio transmitter (`Windows`, `macOS`, `Linux`). It performs the studio counterpart to **LanVid Monitor** and **obs-lanvid**: capturing up to **9 simultaneous physical cameras or capture cards** (USB UVC webcams, HDMI/SDI capture devices, PTZ cameras) and broadcasting them across the network over **ULLC-HE v12.2** and **LVSP v1**.

## Key Capabilities

- **Up to 9 Simultaneous Camera Transmitters (`3×3` / `2×2` / `Solo` Studio Grid)**:
  - Asynchronous OS capture backends: **Windows Media Foundation** (`NV12` / `YUY2` / `RGB32` + `< 0.5 s` USB/HDMI Hot-Plug Auto-Reconnect + `IAMCameraControl` optical controls), **Linux V4L2** (`MMAP`), **macOS AVFoundation** (`NV12`), plus built-in **SMPTE HD Color Bars** studio test generator.
  - Built-in **Loopback Guard**: automatically hides `LanVid Cam 1..9` virtual camera outputs by default to prevent accidental feedback loops when running on the same workstation as **LanVid Monitor**.
- **Dual Native LanVid Protocols**:
  1. **`ULLC-HE v12.2` Auto-Discovery Mode (`LVS_PROTO_ULLC_AUTO`)**:
     - Each active slot advertises its own virtual LanVid camera over the process-wide `:5028` discovery multiplexer (`TCP 5029..5037`) and appears automatically in **OBS Studio (`obs-lanvid`)** and **LanVid Monitor (`3×3`)**.
     - Multi-GPU Vulkan hardware encoding (`ULLC::desktop_tx`) automatically load-balances active camera slots across dual/multi-GPU workstations (e.g. `GPU1` + `GPU0`), with seamless CPU fallback.
  2. **`LVSP v1 Push` Mode (`LVS_PROTO_LVSP_PUSH`)**:
     - Direct low-latency UDP push (`DCT` / `HW H.264` / `HEVC` + 48 kHz Stereo PCM audio + reverse Studio Tally) to `LanVid Monitor` (`:5006` Multi-Cam Demux or `:5000` Direct).
- **Per-Camera Companion Audio**:
  - Windows WASAPI Shared 48 kHz Stereo capture (`AUTOCONVERTPCM`), automatic webcam/HDMI microphone matching, `-24..+24 dB` gain trim, Mute toggle, and live dBFS VU meters on every tile.
- **Modular Architecture**:
  - `lanvid_sender_core` (`include/lanvid_sender/sender_c_api.h` + C++20 `sender_engine.hpp`)
  - `lanvid_sender_cli` (headless multi-camera transmitter & hardware probe CLI)
  - `LanVidSender` (native `SDL3` + Windows `D3D11 ALLOW_TEARING` Studio UI with Dark/Light themes and `UK`/`EN` localization)

## Building

```bash
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DLANVID_SDK_DIR=/path/to/lanvid-sdk \
  -DULLC_CODEC_DIR=/path/to/ullc-codec
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```
