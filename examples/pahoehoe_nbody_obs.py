#!/usr/bin/env python3
"""
Stream pahoehoe's 60 FPS GPU Tiled N-Body Galaxy Merger directly into OBS Studio
via obs-vkinterop DMA-BUF with true alpha transparency (no black box, no browser,
no MJPEG).
"""

from __future__ import annotations

import argparse
import math
import struct
import sys
import time
from pathlib import Path

import numpy as np

# Import obs_vkinterop from ../python and pahoe from installed/sibling environment.
ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "python"))

import pahoe
from obs_vkinterop import Sender

_RENDER_ALPHA_SLANG = """
struct RenderPC {
    uint N;
    uint W;
    float scale_px;
    float cos_t;
    float sin_t;
    float cos_y;
    float sin_y;
    float exposure;
};
[[vk::push_constant]] ConstantBuffer<RenderPC> pc;

[[vk::binding(0, 0)]] StructuredBuffer<float4> pos;
[[vk::binding(1, 0)]] StructuredBuffer<float4> vel;
[[vk::binding(2, 0)]] RWStructuredBuffer<uint> fb_r;
[[vk::binding(3, 0)]] RWStructuredBuffer<uint> fb_g;
[[vk::binding(4, 0)]] RWStructuredBuffer<uint> fb_b;
[[vk::binding(5, 0)]] RWStructuredBuffer<uint> rgba_out;

[shader("compute")]
[numthreads(256, 1, 1)]
void clear_fb(uint3 tid : SV_DispatchThreadID) {
    uint i = tid.x;
    if (i >= pc.W * pc.W) return;
    fb_r[i] = 0u;
    fb_g[i] = 0u;
    fb_b[i] = 0u;
}

float3 star_color(uint idx, uint half_n, float speed, float mass) {
    float t = saturate(speed * 0.22f);
    if (idx < half_n) {
        /* Galaxy A: electric cyan -> sapphire -> white-hot core */
        float3 c0 = float3(0.18f, 0.52f, 1.00f);
        float3 c1 = float3(0.45f, 0.92f, 1.00f);
        float3 col = lerp(c0, c1, t);
        if (mass > 5.0f) col = float3(0.82f, 0.96f, 1.00f);
        return col;
    } else {
        /* Galaxy B: warm magenta-coral -> solar amber -> gold core */
        float3 c0 = float3(1.00f, 0.34f, 0.56f);
        float3 c1 = float3(1.00f, 0.80f, 0.35f);
        float3 col = lerp(c0, c1, t);
        if (mass > 5.0f) col = float3(1.00f, 0.92f, 0.72f);
        return col;
    }
}

[shader("compute")]
[numthreads(256, 1, 1)]
void splat_stars(uint3 tid : SV_DispatchThreadID) {
    uint i = tid.x;
    if (i >= pc.N) return;

    float4 p = pos[i];
    float4 v = vel[i];

    float x1 = p.x * pc.cos_y - p.z * pc.sin_y;
    float z1 = p.x * pc.sin_y + p.z * pc.cos_y;
    float y2 = p.y * pc.cos_t - z1 * pc.sin_t;
    float z2 = p.y * pc.sin_t + z1 * pc.cos_t;

    float persp = 14.0f / max(14.0f - z2, 3.0f);
    float halfW = 0.5f * float(pc.W);
    float fx = x1 * pc.scale_px * persp + halfW;
    float fy = -y2 * pc.scale_px * persp + halfW;

    int cx = int(floor(fx));
    int cy = int(floor(fy));
    bool is_core = (p.w > 5.0f);
    int rad = is_core ? 10 : 4;
    if (cx < -rad || cx >= int(pc.W) + rad || cy < -rad || cy >= int(pc.W) + rad) return;

    float speed = length(v.xyz);
    float3 col = star_color(i, pc.N / 2u, speed, p.w);
    float depth_fade = saturate(0.55f + 0.45f * persp);
    float base_amp = (is_core ? 6400.0f : 420.0f) * depth_fade;
    float inv_core2 = is_core ? 0.11f : 0.95f;
    float inv_halo2 = is_core ? 0.025f : 0.18f;

    for (int dy = -rad; dy <= rad; ++dy) {
        int y = cy + dy;
        if (y < 0 || y >= int(pc.W)) continue;
        float fdy = float(y) - fy;
        for (int dx = -rad; dx <= rad; ++dx) {
            int x = cx + dx;
            if (x < 0 || x >= int(pc.W)) continue;
            float fdx = float(x) - fx;
            float d2 = fdx * fdx + fdy * fdy;

            float g = exp(-d2 * inv_core2) + 0.30f * exp(-d2 * inv_halo2);
            if (g < 0.004f) continue;

            uint idx = uint(y) * pc.W + uint(x);
            float amp = base_amp * g;
            InterlockedAdd(fb_r[idx], uint(col.x * amp));
            InterlockedAdd(fb_g[idx], uint(col.y * amp));
            InterlockedAdd(fb_b[idx], uint(col.z * amp));
        }
    }
}

float3 aces_tonemap(float3 x) {
    return saturate((x * (2.51f * x + 0.03f)) / (x * (2.43f * x + 0.59f) + 0.14f));
}

[shader("compute")]
[numthreads(256, 1, 1)]
void tonemap_alpha(uint3 tid : SV_DispatchThreadID) {
    uint i = tid.x;
    uint total = pc.W * pc.W;
    if (i >= total) return;

    float3 hdr = float3(float(fb_r[i]), float(fb_g[i]), float(fb_b[i])) * (pc.exposure / 255.0f);
    float peak = max(hdr.x, max(hdr.y, hdr.z));
    float3 mapped = aces_tonemap(hdr);
    float3 srgb = pow(max(mapped, float3(0.0f)), float3(1.0f / 2.2f));

    /* True alpha transparency: empty space is 0% opaque, bright stars/nebula smoothly glow over OBS */
    float alpha = saturate(pow(saturate(peak * 1.6f), 0.65f));
    uint r8 = uint(saturate(srgb.x) * 255.0f + 0.5f);
    uint g8 = uint(saturate(srgb.y) * 255.0f + 0.5f);
    uint b8 = uint(saturate(srgb.z) * 255.0f + 0.5f);
    uint a8 = uint(alpha * 255.0f + 0.5f);
    rgba_out[i] = r8 | (g8 << 8u) | (b8 << 16u) | (a8 << 24u);
}
"""


def init_twin_galaxies(n: int, g_val: float = 1.0):
    rng = np.random.default_rng(42)
    pos = np.zeros((n, 4), dtype=np.float32)
    vel = np.zeros((n, 4), dtype=np.float32)
    half = n // 2
    for g_idx, (cx, cy, cz, vx0, vy0, tilt) in enumerate(
        [(-2.2, -0.6, 0.0, 0.44, 0.24, 0.38), (2.2, 0.6, 0.0, -0.44, -0.24, -0.48)]
    ):
        s = g_idx * half
        e = n if g_idx == 1 else half
        m = e - s
        r = np.clip(rng.exponential(scale=1.15, size=m).astype(np.float32) + 0.12, 0.12, 3.8)
        ang = rng.uniform(0.0, 2.0 * np.pi, size=m).astype(np.float32)
        x_loc = r * np.cos(ang)
        y_loc = r * np.sin(ang)
        z_loc = rng.normal(0.0, 0.08, size=m).astype(np.float32)
        v_orb = np.sqrt(g_val * 22.0 / np.sqrt(r * r + 0.35)).astype(np.float32)
        vx_loc = -v_orb * np.sin(ang)
        vy_loc = v_orb * np.cos(ang)
        ct, st = float(np.cos(tilt)), float(np.sin(tilt))
        pos[s:e, 0] = cx + x_loc
        pos[s:e, 1] = cy + y_loc * ct - z_loc * st
        pos[s:e, 2] = cz + y_loc * st + z_loc * ct
        pos[s:e, 3] = rng.uniform(0.005, 0.025, size=m).astype(np.float32)
        pos[s, 0:3] = [cx, cy, cz]
        pos[s, 3] = 18.0
        vel[s:e, 0] = vx0 + vx_loc
        vel[s:e, 1] = vy0 + vy_loc * ct
        vel[s:e, 2] = vy0 * 0.0 + vy_loc * st
        vel[s, 0:3] = [vx0, vy0, 0.0]
    return pos, vel


def main() -> None:
    ap = argparse.ArgumentParser(description="Stream pahoehoe N-Body Galaxy Merger to OBS via obs-vkinterop")
    ap.add_argument("--channel", default="default", help="OBS vkinterop named channel (default: default)")
    ap.add_argument("--socket", default=None, help="Optional custom socket path override")
    ap.add_argument("--size", type=int, default=720, help="Square frame size in pixels (default: 720)")
    ap.add_argument("--stars", type=int, default=4096, help="Number of stars (default: 4096)")
    ap.add_argument("--fps", type=float, default=60.0, help="Target FPS (default: 60)")
    ap.add_argument("--seconds", type=float, default=0.0, help="Stop after N seconds (0 = forever)")
    ap.add_argument("--warmup", type=int, default=90, help="Warmup physics steps so galaxies are actively merging")
    args = ap.parse_args()

    dev = pahoe.Device(0)
    print(f"[pahoehoe] GPU: {dev.name}")

    nbody_kern = dev.cached_kernel("domains/nbody.slang", entry="nbody_step", num_buffers=4, push_bytes=16)
    clear_kern = pahoe.compile_kernel(_RENDER_ALPHA_SLANG, entry="clear_fb", device=dev)
    splat_kern = pahoe.compile_kernel(_RENDER_ALPHA_SLANG, entry="splat_stars", device=dev)
    tonemap_kern = pahoe.compile_kernel(_RENDER_ALPHA_SLANG, entry="tonemap_alpha", device=dev)

    N = args.stars
    W = args.size
    pos_np, vel_np = init_twin_galaxies(N, g_val=1.0)
    pos_a = dev.from_numpy(pos_np.reshape(-1))
    pos_b = dev.buffer((N * 4,), np.float32)
    vel_a = dev.from_numpy(vel_np.reshape(-1))
    vel_b = dev.buffer((N * 4,), np.float32)
    fb_r = dev.buffer((W * W,), "uint32")
    fb_g = dev.buffer((W * W,), "uint32")
    fb_b = dev.buffer((W * W,), "uint32")
    rgba_buf = dev.buffer((W * W,), "uint32")

    grid_n = ((N + 255) // 256, 1, 1)
    grid_px = ((W * W + 255) // 256, 1, 1)
    step_pc = struct.pack("<Ifff", N, 0.010, 0.18 * 0.18, 1.0)

    # Advance a few steps so the twin galaxies are mid-collision with tidal tails!
    for _ in range(args.warmup):
        nbody_kern.dispatch([pos_a, vel_a, pos_b, vel_b], grid_n, push=step_pc)
        pos_a, pos_b = pos_b, pos_a
        vel_a, vel_b = vel_b, vel_a

    with Sender(W, W, channel=args.channel, socket_path=args.socket, wait_seconds=15.0) as obs:
        sync_str = "explicit-drm-syncobj" if obs.explicit_sync else "implicit-dmabuf"
        print(
            f"[obs-vkinterop] connected to channel '{args.channel}' (sync={sync_str}) — "
            f"streaming {N}-star pahoehoe N-Body ({W}x{W} RGBA alpha @ {args.fps:.0f} FPS)",
            flush=True,
        )
        t0 = time.perf_counter()
        last_log = t0
        frames = 0
        report_frames = 0
        period = 1.0 / args.fps

        while True:
            now = time.perf_counter()
            elapsed = now - t0
            if args.seconds > 0.0 and elapsed >= args.seconds:
                break

            nbody_kern.dispatch([pos_a, vel_a, pos_b, vel_b], grid_n, push=step_pc)
            pos_a, pos_b = pos_b, pos_a
            vel_a, vel_b = vel_b, vel_a

            yaw = 0.25 * elapsed
            tilt = 0.48
            rkw = dict(
                pos=pos_a,
                vel=vel_a,
                fb_r=fb_r,
                fb_g=fb_g,
                fb_b=fb_b,
                rgba_out=rgba_buf,
                N=N,
                W=W,
                scale_px=(W * 0.42 * 1.15) / 5.5,
                cos_t=math.cos(tilt),
                sin_t=math.sin(tilt),
                cos_y=math.cos(yaw),
                sin_y=math.sin(yaw),
                exposure=1.1,
            )
            clear_kern(**rkw, grid=grid_px)
            splat_kern(**rkw, grid=grid_n)
            tonemap_kern(**rkw, grid=grid_px)

            frame_u32 = rgba_buf.to_numpy()
            obs.send_rgba(frame_u32)

            frames += 1
            report_frames += 1
            t1 = time.perf_counter()
            if t1 - last_log >= 2.0:
                print(f"[live] {report_frames / (t1 - last_log):.1f} FPS | frames={frames}", flush=True)
                last_log = t1
                report_frames = 0

            sleep_s = (t0 + frames * period) - time.perf_counter()
            if sleep_s > 0.0005:
                time.sleep(sleep_s)

        print(f"[done] streamed {frames} pahoehoe N-Body frames into OBS")


if __name__ == "__main__":
    main()
