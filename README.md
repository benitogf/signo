# Signo

A minimal, high-performance video player and multi-layer alpha compositor built in C++ on
[FFmpeg](https://ffmpeg.org/) (decode) and [raylib](https://www.raylib.com/) (OpenGL rendering).

Signo decodes up to four videos concurrently and composites them back-to-front on the GPU. Each
frame is uploaded as raw YUV 4:2:0 planes and converted to RGB in a fragment shader, so no CPU-side
colour conversion happens on the hot path. Layers with an alpha plane are blended over the layers
beneath them, making it a simple compositor for overlays, lower-thirds, and transparent effects.

## Features

- **Multi-layer compositing** — up to 4 videos, alpha-blended back-to-front.
- **GPU YUV→RGB** — YUV 4:2:0 planes uploaded as single-channel textures; conversion in a GLSL shader.
- **Alpha channel support** — layers carrying an alpha plane composite transparently.
- **Threaded decode + lock-free ring** — each layer decodes on its own thread into a lock-free ring
  buffer; the render thread never blocks on I/O.
- **PTS-based sync** — playback follows each stream's presentation timestamps with relative timing
  that is immune to seek/loop drift.
- **Live telemetry HUD** — frame delta, jitter (σ), a smoothness score, ring depth, and a rolling
  frame-time sparkline; a full per-frame trace is written to `frames.csv` on exit.
- **Self-contained binary** — shaders and window icon are embedded; FFmpeg, raylib, and OpenGL are
  statically linked.

## Usage

```
signo <video> [layer2] [layer3] [layer4]
```

The first file is the base layer; each additional file is composited on top in order. Any container
and codec supported by the bundled FFmpeg build works (H.264, HEVC, VP8/9, AV1, ProRes, and more).

### Keys

| Key        | Action              |
|------------|---------------------|
| `SPACE`    | Pause / resume      |
| `L`        | Toggle looping      |
| `H`        | Toggle the HUD      |
| `Q` / `ESC`| Quit                |

On exit, a per-frame timing trace is written to `frames.csv` in the working directory.

## Building

Signo builds with [Bazel](https://bazel.build/) (Bzlmod). FFmpeg and raylib are fetched and built
from source, so no system copies are required.

### Linux (native)

```
bazel build //:signo
./bazel-bin/signo video.mp4
```

Requires a system C/C++ toolchain plus X11/OpenGL development headers.

### Windows (cross-compile from Linux)

```
bazel build //:signo_windows
```

Produces `bazel-bin/signo.exe`, a self-contained Windows GUI executable. Cross-compilation uses the
[Zig](https://ziglang.org/) toolchain (raylib + final link) and a mingw-w64 toolchain (FFmpeg), and
expects `zig` at `/usr/local/zig`, the `x86_64-w64-mingw32-*` tools, plus `python3`/Pillow and
ImageMagick's `convert` for icon generation.
