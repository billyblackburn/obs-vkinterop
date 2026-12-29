# obs-vkinterop

**Zero-copy Vulkan DMA-BUF input source for OBS Studio on Linux — Spout / Syphon for Linux Vulkan.**

![Two simultaneous obs-vkinterop channels (Vulkan compute orb + pahoehoe 4096-star N-Body galaxy) composited transparently in OBS Studio 33.0.3 with explicit DRM syncobj sync](docs/assets/obs_vkinterop_multichannel.png)

`obs-vkinterop` lets any Vulkan application (simulations, game engines, creative tools, scientific visualizers like [`pahoehoe`](https://github.com/billyblackburn/pahoehoe), or custom shaders) stream live GPU textures directly into **OBS Studio** on Linux using standard Vulkan DMA-BUF + DRM syncobj extensions via [`vkinterop`](https://github.com/billyblackburn/vkinterop):

- **Zero CPU pixel copies** — DMA-BUF images are exported once via `vkinterop_export_image()` and imported once into OBS's EGL/OpenGL compositor via `gs_texture_create_from_dmabuf()`. Per-frame traffic is a tiny `SOCK_SEQPACKET` slot notification.
- **Explicit GPU-to-GPU synchronization (OBS 31+)** — Vulkan exports an `OPAQUE_FD` timeline semaphore (Linux DRM syncobj) via `vkinterop_export_semaphore()`; OBS waits directly on the GPU via `gs_sync_create_from_syncobj_timeline_point()` + `gs_sync_wait()`. Producers don't stall on `vkWaitForFences` after submit (`0.15 ms/frame` submit on Steam Deck RADV), with automatic fallback to implicit DMA-BUF sync on older OBS/drivers.
- **Multi-source named channels** — Add as many **vkinterop Zero-Copy DMA-BUF** sources as you want in one scene (`channel = "orb"`, `"galaxy"`, `"hud"`, etc.) with automatic socket resolution under `~/.cache/obs-vkinterop/<channel>.sock` (works seamlessly across host apps and Flatpak OBS, plus optional custom or `@abstract` socket overrides).
- **True alpha transparency & headless operation** — Full `RGBA`/`BGRA` alpha blending with no chroma-keying, no visible producer window, and no compositor capture hop.

---

## Verified Live Performance (Steam Deck RADV → Flatpak OBS 33.0.3)

Running two simultaneous transparent channels in one OBS scene on AMD RADV (Wayland / EGL 1.5 / Mesa 26.2.8):

| Channel | Producer | Resolution | Sync Mode | Producer Submit | OBS Log Result |
| --- | --- | --- | --- | --- | --- |
| `orb` | `vkinterop_obs_demo` (pure Vulkan compute) | `640×720` `ABGR8888` | `explicit-drm-syncobj` | **0.15 ms/frame** (60.0 FPS) | `299 frames, explicit_sync_waits=299` |
| `galaxy` | `pahoehoe_nbody_obs.py` (4,096-star O(N²) Slang) | `720×720` `ABGR8888` (`stride=3072`) | `explicit-drm-syncobj` | ~45 FPS full N-Body+AA+ACES | `199 frames, explicit_sync_waits=198` |

---

## Build

Requires C11, CMake 3.20+, OBS headers (`libobs-dev` or Flatpak OBS Studio), and optionally [`vkinterop`](https://github.com/billyblackburn/vkinterop) + `glslc` for the Vulkan demo producer and C/Python sender library.

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

If `vkinterop` lives in a custom directory, pass `-DVKINTEROP_ROOT=/path/to/vkinterop`.

---

## Install into OBS Studio

**Flatpak OBS Studio (Steam Deck / Linux):**

```bash
mkdir -p ~/.var/app/com.obsproject.Studio/config/obs-studio/plugins/obs-vkinterop/bin/64bit
cp build/obs-vkinterop.so ~/.var/app/com.obsproject.Studio/config/obs-studio/plugins/obs-vkinterop/bin/64bit/
```

**Native OBS Studio:**

```bash
mkdir -p ~/.config/obs-studio/plugins/obs-vkinterop/bin/64bit
cp build/obs-vkinterop.so ~/.config/obs-studio/plugins/obs-vkinterop/bin/64bit/
```

---

## Quick Start

1. Restart OBS Studio → **Sources → `+` → `vkinterop Zero-Copy DMA-BUF`**.
2. Set **Channel Name** (e.g. `default`, `orb`, or `galaxy`) and leave **Explicit GPU Sync (DRM syncobj)** checked.
3. Run a producer:

**Pure Vulkan compute producer (60 FPS zero-copy + explicit sync):**

```bash
./build/vkinterop_obs_demo --channel orb --width 1280 --height 720 --fps 60
```

**Python sender (`python/obs_vkinterop.py` — zero extra Python deps):**

```python
import numpy as np
from obs_vkinterop import Sender

with Sender(1280, 720, channel="default") as obs:
    frame = np.zeros((720, 1280, 4), dtype=np.uint8)
    obs.send_rgba(frame)
```

**`pahoehoe` 4,096-star colliding galaxy overlay (legacy host-buffer sender path):**

```bash
python examples/pahoehoe_nbody_obs.py --channel galaxy --size 720 --stars 4096
```

**`pahoehoe` Vulkan Gyroscope — true zero-copy `pahoe.Image` overlay (recommended):**

[`examples/pahoe_vulkan_gyro_obs.py`](examples/pahoe_vulkan_gyro_obs.py) streams two
GPU-rendered channels directly from `pahoe.Image` DMA-BUF exports into OBS with **no host
uploads/downloads in the streaming loop** (asserted via `Device.stats()`):

- `stage` — full-frame obsidian studio backdrop with slowly shifting aura (`1920x1080`, opaque Slang kernel)
- `gyro` — transparent raymarched five-ring chrome armillary + crystal (`1920x1080`, right-weighted
  framing, smooth-blended ring intersections, 2x2 anti-aliased straight-alpha overlay); accent
  palette drifts smoothly between Ember, Magenta/Violet, and Teal/Gold over ~28 s

Each frame writes directly into the active `pahoe.Image` slot with Slang storage-image kernels,
signals an exported DRM timeline semaphore, and sends a zero-fd FRAME notification. On Steam
Deck RADV both channels run at a sustained **60 FPS** with `uploads=0 downloads=0` and OBS
reporting `explicit_sync_waits` for every frame.

One-time OBS scene setup (creates the `Pahoe Zero-Copy` collection with `stage`/`gyro`
sources plus title/subtitle overlays; requires OBS obs-websocket enabled and optional
`websocket-client`):

```bash
python examples/setup_vulkan_gyro_scene.py
```

Then run the two producers:

```bash
python examples/pahoe_vulkan_gyro_obs.py
# or: python examples/pahoe_vulkan_gyro_obs.py --seconds 30 --fps 60
```

For manual OBS setup, add two **vkinterop Zero-Copy DMA-BUF** sources with channels `stage`
and `gyro` (explicit DRM syncobj enabled) on a 1920x1080 @ 60 fps canvas.

---

## Protocol Overview (`include/obs_vkinterop_proto.h`)

- **Transport:** `AF_UNIX` `SOCK_SEQPACKET` + `SCM_RIGHTS` (`MSG_CMSG_CLOEXEC`).
- **Channel path:** `$HOME/.cache/obs-vkinterop/<channel>.sock` (sanitized `[A-Za-z0-9._-]`, works across Flatpak sandboxes because Flatpak isolates `/tmp`), or `@name` for Linux abstract sockets.
- **`OBS_VKINTEROP_MSG_CONFIG` (sent once on connect/resize):** width, height, DRM fourcc (`ABGR8888`/`ARGB8888`/`XBGR8888`/`XRGB8888`), `num_slots` (1–3), per-slot `stride`/`offset`/`modifier`, plus `num_slots` DMA-BUF fds (and 1 optional timeline DRM syncobj fd when `OBS_VKINTEROP_FLAG_EXPLICIT_SYNC` is set).
- **`OBS_VKINTEROP_MSG_FRAME` (per frame, 0 fds):** `slot`, `frame_id`, and monotonic `sync_point` (`>= 1` for explicit GPU wait).

## Sender API (`include/obs_vkinterop_sender.h`)

- **Owned-slot sender:** `vkinterop_obs_sender_create_channel()` + `vkinterop_obs_sender_send_rgba()` (Python `Sender.send_rgba`, used by the legacy N-body example) owns its Vulkan device and copies host RGBA8 bytes into its DMA-BUF slots.
- **External zero-copy slots:** `vkinterop_obs_sender_connect_external()` +
  `vkinterop_obs_sender_send_external()` (Python `ExternalSender.send_slot`) attach
  caller-owned DMA-BUF slots (`fd`, `stride`, `offset`, `modifier`) and an optional exported
  timeline syncobj fd directly — no sender Vulkan device, no host copy. The caller renders into
  the slots and submits GPU work signaling the timeline point before publishing each frame.

---

## License

MIT — see [LICENSE](LICENSE).
