#!/usr/bin/env python3
"""Vulkan Gyroscope — zero-copy pahoehoe -> OBS overlay demo.

Streams two GPU-rendered RGBA8 channels directly from ``pahoe.Image`` DMA-BUF
exports into OBS Studio via ``obs-vkinterop``:

  - ``stage``: full-frame obsidian studio backdrop (opaque)
  - ``gyro``:  transparent raymarched chrome gyroscope / crystal (true alpha)

Every frame renders directly into the active ``pahoe.Image`` slot with a Slang
storage-image kernel, signals an exported DRM syncobj timeline semaphore, and
sends a zero-fd FRAME notification to the OBS source. There are no host
uploads/downloads in the streaming loop (asserted via ``Device.stats()``).

OBS scene setup: add two ``vkinterop Zero-Copy DMA-BUF`` sources with channels
``stage`` and ``gyro`` (explicit DRM syncobj enabled) on a 1920x1080 canvas, or
run ``python examples/setup_vulkan_gyro_scene.py``.

Run:
    python examples/pahoe_vulkan_gyro_obs.py
    python examples/pahoe_vulkan_gyro_obs.py --seconds 30 --fps 60
    python examples/pahoe_vulkan_gyro_obs.py --role gyro --seconds 10
"""

from __future__ import annotations

import argparse
import subprocess
import sys
import time
from pathlib import Path

import pahoe

# Local obs-vkinterop Python wrapper (same repo).
_REPO_ROOT = Path(__file__).resolve().parent.parent
_PY_DIR = _REPO_ROOT / "python"
if str(_PY_DIR) not in sys.path:
    sys.path.insert(0, str(_PY_DIR))

from obs_vkinterop import (  # noqa: E402
    OBS_VKINTEROP_DRM_FORMAT_ABGR8888,
    ExternalSender,
)

# ---------------------------------------------------------------------------
# Stage backdrop: obsidian studio gradient + subtle aura + top HUD dim band
# ---------------------------------------------------------------------------

_STAGE_SLANG = """
[[vk::binding(0, 0)]] RWTexture2D<float4> dst;

struct StagePC {
    uint width;
    uint height;
    float time;
};
[[vk::push_constant]] ConstantBuffer<StagePC> pc;

struct Pal {
    float3 b1;
    float3 b2;
    float3 b3;
    float3 bg_hi;
    float3 bg_aura;
    float3 rim;
};

Pal palette(float t) {
    float p = t * 0.224f;
    float w0 = pow(0.5f + 0.5f * cos(p), 2.0f);
    float w1 = pow(0.5f + 0.5f * cos(p - 2.0944f), 2.0f);
    float w2 = pow(0.5f + 0.5f * cos(p - 4.1888f), 2.0f);
    float inv = 1.0f / max(w0 + w1 + w2, 1e-5f);
    Pal o;
    o.b1 = (w0 * float3(1.00f, 0.32f, 0.06f) + w1 * float3(0.95f, 0.22f, 0.55f) +
            w2 * float3(0.10f, 0.85f, 0.60f)) * inv;
    o.b2 = (w0 * float3(1.00f, 0.74f, 0.28f) + w1 * float3(0.55f, 0.36f, 1.00f) +
            w2 * float3(0.90f, 0.78f, 0.22f)) * inv;
    o.b3 = (w0 * float3(0.20f, 0.78f, 0.88f) + w1 * float3(0.20f, 0.85f, 0.95f) +
            w2 * float3(0.25f, 0.45f, 1.00f)) * inv;
    o.bg_hi = (w0 * float3(0.060f, 0.030f, 0.050f) + w1 * float3(0.045f, 0.022f, 0.070f) +
               w2 * float3(0.015f, 0.045f, 0.055f)) * inv;
    o.bg_aura = (w0 * float3(0.100f, 0.035f, 0.030f) + w1 * float3(0.070f, 0.025f, 0.100f) +
                 w2 * float3(0.015f, 0.065f, 0.060f)) * inv;
    o.rim = (w0 * float3(1.00f, 0.45f, 0.12f) + w1 * float3(0.85f, 0.30f, 0.95f) +
             w2 * float3(0.15f, 0.85f, 0.72f)) * inv;
    return o;
}

float hash21(float2 p) {
    p = frac(p * float2(123.34f, 456.21f));
    p += dot(p, p + 45.32f);
    return frac(p.x * p.y);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void stage_backdrop(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= pc.width || tid.y >= pc.height) return;
    float2 uv = (float2(tid.x, tid.y) + 0.5f) / float2(pc.width, pc.height);
    float2 q = uv - 0.5f;
    float r2 = dot(q, q);
    Pal pal = palette(pc.time);
    float3 bg = lerp(float3(0.008f, 0.006f, 0.016f), pal.bg_hi, saturate(1.0f - r2 * 2.2f));
    bg += pal.bg_aura * exp(-r2 * 7.0f) * (0.85f + 0.15f * sin(pc.time * 0.7f));
    bg += pal.bg_aura * 0.70f * exp(-abs(uv.y - 0.78f) * 10.0f) * 0.35f;
    // Static per-pixel dither so dark gradients stay clean through H.264 encoding.
    bg += (hash21(float2(tid.x, tid.y)) - 0.5f) * 0.010f;
    // Dim the top strip so the OBS title/proof HUD stays readable.
    float yn = (float(tid.y) + 0.5f) / float(pc.height);
    bg *= lerp(0.35f, 1.0f, smoothstep(0.15f, 0.235f, yn));
    dst[uint2(tid.x, tid.y)] = float4(saturate(bg), 1.0f);
}
"""

# ---------------------------------------------------------------------------
# Gyroscope: transparent 2x2 anti-aliased raymarched smoothly-blended chrome
# armillary + crystal; accent palette drifts slowly over time.
# ---------------------------------------------------------------------------

_GYRO_SLANG = """
[[vk::binding(0, 0)]] RWTexture2D<float4> dst;

struct GyroPC {
    uint width;
    uint height;
    float time;
};
[[vk::push_constant]] ConstantBuffer<GyroPC> pc;

struct Pal {
    float3 b1;
    float3 b2;
    float3 b3;
    float3 bg_hi;
    float3 bg_aura;
    float3 rim;
};

Pal palette(float t) {
    float p = t * 0.224f;
    float w0 = pow(0.5f + 0.5f * cos(p), 2.0f);
    float w1 = pow(0.5f + 0.5f * cos(p - 2.0944f), 2.0f);
    float w2 = pow(0.5f + 0.5f * cos(p - 4.1888f), 2.0f);
    float inv = 1.0f / max(w0 + w1 + w2, 1e-5f);
    Pal o;
    o.b1 = (w0 * float3(1.00f, 0.32f, 0.06f) + w1 * float3(0.95f, 0.22f, 0.55f) +
            w2 * float3(0.10f, 0.85f, 0.60f)) * inv;
    o.b2 = (w0 * float3(1.00f, 0.74f, 0.28f) + w1 * float3(0.55f, 0.36f, 1.00f) +
            w2 * float3(0.90f, 0.78f, 0.22f)) * inv;
    o.b3 = (w0 * float3(0.20f, 0.78f, 0.88f) + w1 * float3(0.20f, 0.85f, 0.95f) +
            w2 * float3(0.25f, 0.45f, 1.00f)) * inv;
    o.bg_hi = (w0 * float3(0.060f, 0.030f, 0.050f) + w1 * float3(0.045f, 0.022f, 0.070f) +
               w2 * float3(0.015f, 0.045f, 0.055f)) * inv;
    o.bg_aura = (w0 * float3(0.100f, 0.035f, 0.030f) + w1 * float3(0.070f, 0.025f, 0.100f) +
                 w2 * float3(0.015f, 0.065f, 0.060f)) * inv;
    o.rim = (w0 * float3(1.00f, 0.45f, 0.12f) + w1 * float3(0.85f, 0.30f, 0.95f) +
             w2 * float3(0.15f, 0.85f, 0.72f)) * inv;
    return o;
}

float3 rotX(float3 p, float a) {
    float c = cos(a);
    float s = sin(a);
    return float3(p.x, c * p.y - s * p.z, s * p.y + c * p.z);
}

float3 rotY(float3 p, float a) {
    float c = cos(a);
    float s = sin(a);
    return float3(c * p.x + s * p.z, p.y, -s * p.x + c * p.z);
}

float3 rotZ(float3 p, float a) {
    float c = cos(a);
    float s = sin(a);
    return float3(c * p.x - s * p.y, s * p.x + c * p.y, p.z);
}

float sdTorusZ(float3 p, float R, float r) {
    float2 q = float2(length(p.xy) - R, p.z);
    return length(q) - r;
}

float sdOcta(float3 p, float s) {
    p = abs(p);
    return (p.x + p.y + p.z - s) * 0.57735027f;
}

float smin(float a, float b, float k) {
    float h = saturate(0.5f + 0.5f * (b - a) / k);
    return lerp(b, a, h) - k * h * (1.0f - h);
}

float map(float3 p, float t) {
    // Smooth unions fuse ring intersections into soft metallic fillets.
    float d = sdTorusZ(rotX(rotY(p, t * 0.40f), 0.25f), 1.04f, 0.075f);
    d = smin(d, sdTorusZ(rotY(rotX(p, 0.95f), -t * 0.32f), 1.04f, 0.075f), 0.055f);
    d = smin(d, sdTorusZ(rotZ(rotX(p, -0.75f), t * 0.27f), 1.04f, 0.075f), 0.055f);
    d = smin(d, sdTorusZ(rotZ(rotY(p, 0.60f), 1.15f), 0.78f, 0.060f), 0.045f);
    d = smin(d, sdTorusZ(rotY(rotX(p, -0.50f), t * 0.21f + 0.70f), 0.78f, 0.060f), 0.045f);
    float core = sdOcta(rotY(rotX(p, t * 0.35f), t * 0.45f), 0.29f) - 0.035f;
    return min(d, core);
}

float3 calcNormal(float3 p, float t) {
    const float e = 0.0012f;
    float2 k = float2(1.0f, -1.0f);
    return normalize(
        k.xyy * map(p + k.xyy * e, t) +
        k.yyx * map(p + k.yyx * e, t) +
        k.yxy * map(p + k.yxy * e, t) +
        k.xxx * map(p + k.xxx * e, t));
}

float3 studio(float3 r, float t, Pal pal) {
    float y = saturate(r.y * 0.5f + 0.5f);
    float3 env = lerp(float3(0.012f, 0.008f, 0.018f), float3(0.110f, 0.055f, 0.075f), y);
    env += float3(0.16f, 0.06f, 0.03f) * exp(-abs(r.y - 0.05f) * 7.0f);
    float b1 = smoothstep(0.20f, 0.0f, abs(r.y - 0.26f - 0.10f * sin(r.x * 2.2f + t * 0.3f)));
    float b2 = smoothstep(0.16f, 0.0f, abs(r.x - 0.58f - 0.10f * sin(r.z * 2.0f - t * 0.25f)));
    float b3 = smoothstep(0.14f, 0.0f, abs(r.x + 0.62f + 0.08f * sin(r.y * 3.0f)));
    env += pal.b1 * b1 * 1.05f;
    env += pal.b2 * b2 * 0.90f;
    env += pal.b3 * b3 * 0.80f;
    float sun = pow(saturate(dot(r, normalize(float3(0.35f, 0.8f, 0.45f)))), 36.0f);
    env += float3(1.00f, 0.92f, 0.82f) * sun * 1.6f;
    return env;
}

float3 trace(float3 ro, float3 rd, float t, Pal pal, out float coverage) {
    coverage = 0.0f;
    float b = dot(ro, rd);
    float c = dot(ro, ro) - 1.23f * 1.23f;
    float disc = b * b - c;
    if (disc <= 0.0f) return float3(0.0f);

    float sq = sqrt(disc);
    float t0 = max(-b - sq, 0.0f);
    float t1 = -b + sq;
    float tt = t0;
    for (int i = 0; i < 64; ++i) {
        float3 p = ro + rd * tt;
        float d = map(p, t);
        if (d < 0.0012f) {
            float3 n = calcNormal(p, t);
            float3 r = reflect(rd, n);
            float3 env = studio(r, t, pal);
            float fres = pow(1.0f - saturate(dot(-rd, n)), 3.0f);
            float3 tint = 0.5f + 0.5f * cos(
                6.28318f * (dot(n.xy, float2(0.8f, 0.6f)) + 0.2f + t * 0.07f) +
                float3(0.0f, 2.0f, 4.0f));
            float3 surf = env * (0.78f + 0.22f * fres) + tint * 0.11f;
            surf += pal.rim * fres * 0.30f;
            coverage = 1.0f;
            return surf;
        }
        tt += d;
        if (tt > t1) break;
    }
    return float3(0.0f);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void gyro_overlay(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= pc.width || tid.y >= pc.height) return;
    float3 ro = float3(0.0f, 0.08f, 4.45f);
    float asp = float(pc.width) / float(pc.height);
    float3 accum_col = float3(0.0f);
    float accum_cov = 0.0f;
    Pal pal = palette(pc.time);

    // 2x2 supersampling gives crisp ring edges and smooth straight-alpha coverage.
    for (int sy = 0; sy < 2; ++sy) {
        for (int sx = 0; sx < 2; ++sx) {
            float2 off = float2(float(sx) - 0.5f, float(sy) - 0.5f) * 0.5f;
            float2 pix = float2(tid.x, tid.y) + 0.5f + off;
            float2 uv = pix / float2(pc.width, pc.height);
            float2 sp = (uv - float2(0.58f, 0.532f)) * float2(asp, 1.0f);
            float3 rd = normalize(float3(sp * 1.32f, -1.9f));
            float cov = 0.0f;
            float3 col = trace(ro, rd, pc.time, pal, cov);
            accum_col += col * cov;
            accum_cov += cov;
        }
    }
    if (accum_cov > 0.0f) {
        dst[uint2(tid.x, tid.y)] = float4(saturate(accum_col / accum_cov), accum_cov / 4.0f);
    } else {
        dst[uint2(tid.x, tid.y)] = float4(0.0f, 0.0f, 0.0f, 0.0f);
    }
}
"""


def _open_zero_copy_channel(
    dev: pahoe.Device,
    width: int,
    height: int,
    channel: str,
    *,
    slots: int = 3,
    sender_lib: str | None = None,
):
    """Create `slots` exportable pahoe.Image DMABUF slots + timeline sem + OBS connection."""
    caps = dev.external_memory_caps()
    required = (
        "external_memory_fd",
        "external_memory_dma_buf",
        "image_drm_format_modifier",
        "semaphore_opaque_fd_export",
        "timeline_semaphore",
    )
    missing = [k for k in required if not caps.get(k)]
    if missing:
        raise RuntimeError(
            "zero-copy OBS output requires DMA-BUF image export + timeline semaphore; missing: "
            + ", ".join(missing)
        )

    images = []
    handles = []
    slot_specs = []
    try:
        for _ in range(slots):
            img = dev.create_image(
                width,
                height,
                format="rgba8",
                usage=("transfer_src", "transfer_dst", "storage"),
                tiling="drm_modifier",
                handle_type="dma_buf",
                drm_modifier=0,  # DRM_FORMAT_MOD_LINEAR for widest OBS/EGL compatibility
            )
            images.append(img)
            handle = img.export_image(handle_type="dma_buf")
            handles.append(handle)
            if handle.format != "rgba8" or handle.handle_type != "dma_buf" or handle.plane_count != 1:
                raise RuntimeError(f"unexpected exported image handle: {handle}")
            layout = handle.plane_layouts[0]
            slot_specs.append((handle.fd, layout.row_pitch, layout.offset, handle.drm_modifier))
        sem = dev.create_external_semaphore(timeline=True, initial_value=0, handle_type="opaque_fd")
    except Exception:
        for h in handles:
            h.close()
        for img in images:
            img.close()
        raise

    try:
        sender = ExternalSender(
            width,
            height,
            slot_specs,
            drm_format=OBS_VKINTEROP_DRM_FORMAT_ABGR8888,
            channel=channel,
            sync_fd=sem.fd,
            wait_seconds=15.0,
            lib_path=Path(sender_lib) if sender_lib else None,
        )
    except Exception as exc:
        sem.close()
        for h in handles:
            h.close()
        for img in images:
            img.close()
        raise RuntimeError(
            f"OBS channel '{channel}' failed ({exc}). Is OBS Studio running with a "
            f"'vkinterop Zero-Copy DMA-BUF' source using channel '{channel}'?"
        ) from exc

    # SCM_RIGHTS duplicated the fds in OBS; the caller's exported handles are no longer needed.
    for h in handles:
        h.close()
    return images, sem, sender


def _close_channel(dev: pahoe.Device, images, sem, sender) -> None:
    try:
        sender.close()
    finally:
        try:
            dev.sync()
        except Exception:
            pass
        for img in images:
            img.close()
        sem.close()


def _print_stats(role: str, frames: int, elapsed: float, stats: pahoe.DeviceStats, explicit_sync: bool) -> None:
    fps = frames / elapsed if elapsed > 0 else 0.0
    mode = "explicit DRM syncobj" if explicit_sync else "implicit DMA-BUF"
    print(
        f"[{role}] {fps:5.1f} FPS | frames={frames} | dispatches={stats.dispatches} | "
        f"uploads={stats.uploads} downloads={stats.downloads} | {mode}",
        flush=True,
    )


def _stream_channel(args, *, role: str, source: str, entry: str) -> int:
    with pahoe.Device(0) as dev:
        print(f"[{role}] device={dev.name} output={args.width}x{args.height} fps={args.fps:g}", flush=True)
        kernel = pahoe.compile_kernel(source, entry=entry, device=dev)
        images, sem, sender = _open_zero_copy_channel(
            dev,
            args.width,
            args.height,
            f"{args.channel_prefix}{role}",
            slots=args.slots,
            sender_lib=args.sender_lib,
        )
        try:
            dev.reset_stats()
            grid = ((args.width + 7) // 8, (args.height + 7) // 8, 1)
            t0 = time.perf_counter()
            last_report = t0
            report_frames = 0
            frame = 0
            print(
                f"[{role}] connected: channel={args.channel_prefix}{role} {args.width}x{args.height} "
                f"slots={args.slots} sync={'explicit' if sender.explicit_sync else 'implicit'}",
                flush=True,
            )
            while args.seconds <= 0.0 or (frame / args.fps) < args.seconds:
                slot = frame % args.slots
                elapsed = time.perf_counter() - t0
                kernel(
                    dst=images[slot],
                    width=args.width,
                    height=args.height,
                    time=elapsed * args.speed,
                    grid=grid,
                )
                sync_point = frame + 1
                dev.flush_sync(signal_sem=sem, signal_value=sync_point, wait=False)
                sender.send_slot(slot, sync_point)
                frame += 1
                report_frames += 1
                now = time.perf_counter()
                if args.stats_interval > 0 and now - last_report >= args.stats_interval:
                    _print_stats(
                        role,
                        report_frames,
                        now - last_report,
                        dev.stats(),
                        sender.explicit_sync,
                    )
                    last_report = now
                    report_frames = 0
                sleep_s = (t0 + frame / args.fps) - time.perf_counter()
                if sleep_s > 0.0005:
                    time.sleep(sleep_s)

            dev.sync()
            elapsed = max(1e-9, time.perf_counter() - t0)
            stats = dev.stats()
            if stats.uploads != 0 or stats.downloads != 0:
                raise RuntimeError(
                    f"{role} streaming loop touched host transfers: "
                    f"uploads={stats.uploads} downloads={stats.downloads}"
                )
            if stats.dispatches == 0:
                raise RuntimeError(f"{role} streamed no GPU dispatches")
            _print_stats(role, frame, elapsed, stats, sender.explicit_sync)
            print(f"[{role}] done (frames={frame}, uploads=0, downloads=0)", flush=True)
            return 0
        finally:
            kernel.close()
            _close_channel(dev, images, sem, sender)


def _run_stage(args) -> int:
    return _stream_channel(args, role="stage", source=_STAGE_SLANG, entry="stage_backdrop")


def _run_gyro(args) -> int:
    return _stream_channel(args, role="gyro", source=_GYRO_SLANG, entry="gyro_overlay")


def _build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description="Vulkan Gyroscope: zero-copy pahoehoe -> OBS overlay demo")
    ap.add_argument("--role", choices=("all", "stage", "gyro"), default="all")
    ap.add_argument("--seconds", type=float, default=0.0, help="Stop after N seconds (0 = until Ctrl+C)")
    ap.add_argument("--fps", type=float, default=60.0, help="Target frame rate (default: 60)")
    ap.add_argument("--width", type=int, default=1920, help="Output width (default: 1920)")
    ap.add_argument("--height", type=int, default=1080, help="Output height (default: 1080)")
    ap.add_argument("--slots", type=int, default=3, help="DMA-BUF slots per channel (2 or 3; default: 3)")
    ap.add_argument("--channel-prefix", default="", help="Optional channel prefix (e.g. 'demo-' -> demo-gyro)")
    ap.add_argument("--sender-lib", default=None, help="Path to libvkinterop_obs_sender.so override")
    ap.add_argument("--stats-interval", type=float, default=2.0, help="FPS/stats print interval (0 disables)")
    ap.add_argument("--speed", type=float, default=1.0, help="Animation speed multiplier (default: 1.0)")
    return ap


def main(argv: list[str] | None = None) -> int:
    ap = _build_parser()
    args = ap.parse_args(argv)
    if args.slots not in (2, 3):
        ap.error("--slots must be 2 or 3")

    if args.role == "stage":
        return _run_stage(args)
    if args.role == "gyro":
        return _run_gyro(args)

    py = sys.executable
    script = str(Path(__file__).resolve())
    base_args = [a for a in (argv if argv is not None else sys.argv[1:])]
    print(
        f"[vulkan-gyro] starting 2 zero-copy OBS channels: {args.channel_prefix}stage + "
        f"{args.channel_prefix}gyro ({args.width}x{args.height} @ target {args.fps:g} FPS)",
        flush=True,
    )
    procs: list[tuple[str, subprocess.Popen]] = []
    try:
        for role in ("stage", "gyro"):
            proc = subprocess.Popen([py, script, *base_args, "--role", role])
            procs.append((role, proc))
        exit_code = 0
        for role, proc in procs:
            rc = proc.wait()
            if rc != 0:
                exit_code = rc
                for other_role, other in procs:
                    if other is not proc and other.poll() is None:
                        other.terminate()
                break
        return exit_code
    except KeyboardInterrupt:
        print("\n[vulkan-gyro] stopping producers...", flush=True)
        for _role, proc in procs:
            if proc.poll() is None:
                proc.terminate()
        for _role, proc in procs:
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        return 130


if __name__ == "__main__":
    raise SystemExit(main())
