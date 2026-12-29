#!/usr/bin/env python3
"""Configure the OBS Studio scene collection for the Vulkan Gyroscope demo.

Requires OBS Studio's built-in obs-websocket server enabled (Tools -> WebSocket
Server Settings; auth disabled for localhost use is simplest) and the optional
`websocket-client` Python package:

    pip install websocket-client
    python examples/setup_vulkan_gyro_scene.py

Creates (or refreshes) the "Pahoe Zero-Copy" scene collection with:
  - 1920x1080 @ 60 fps canvas
  - `stage` source (channel `stage`, explicit DRM syncobj) — opaque studio backdrop
  - `gyro`  source (channel `gyro`, explicit DRM syncobj)  — transparent chrome overlay
  - Title + proof text overlays

Then run `python examples/pahoe_vulkan_gyro_obs.py`.
"""

from __future__ import annotations

import argparse
import json
import sys

try:
    import websocket
except ImportError:
    sys.exit("setup_vulkan_gyro_scene.py needs the optional 'websocket-client' package (pip install websocket-client)")

COLLECTION = "Pahoe Zero-Copy"
SCENE = "Vulkan Gyroscope"
DESIRED_INPUTS = ("stage", "gyro", "Title", "Proof")


def main() -> int:
    ap = argparse.ArgumentParser(description="Configure OBS scene collection for the Vulkan Gyroscope demo")
    ap.add_argument("--url", default="ws://127.0.0.1:4455", help="OBS obs-websocket URL")
    ap.add_argument("--width", type=int, default=1920)
    ap.add_argument("--height", type=int, default=1080)
    ap.add_argument("--channel-prefix", default="", help="Must match the demo's --channel-prefix")
    args = ap.parse_args()

    ws = websocket.create_connection(args.url, timeout=5)
    hello = json.loads(ws.recv())
    if hello.get("op") != 0:
        raise RuntimeError(f"unexpected OBS websocket greeting: {hello}")
    ws.send(json.dumps({"op": 1, "d": {"rpcVersion": 1, "eventSubscriptions": 0}}))
    while True:
        msg = json.loads(ws.recv())
        if msg.get("op") == 2:
            break

    seq = 0

    def req(request_type: str, request_data: dict | None = None) -> dict:
        nonlocal seq
        seq += 1
        rid = f"r{seq}"
        ws.send(
            json.dumps(
                {
                    "op": 6,
                    "d": {"requestType": request_type, "requestId": rid, "requestData": request_data or {}},
                }
            )
        )
        while True:
            msg = json.loads(ws.recv())
            if msg.get("op") == 7 and msg["d"].get("requestId") == rid:
                status = msg["d"]["requestStatus"]
                if not status.get("result"):
                    raise RuntimeError(f"{request_type} failed: {status}")
                return msg["d"].get("responseData", {})

    cols = req("GetSceneCollectionList")
    if COLLECTION not in cols.get("sceneCollections", []):
        req("CreateSceneCollection", {"sceneCollectionName": COLLECTION})
    else:
        req("SetCurrentSceneCollection", {"sceneCollectionName": COLLECTION})

    req(
        "SetVideoSettings",
        {
            "baseWidth": args.width,
            "baseHeight": args.height,
            "outputWidth": args.width,
            "outputHeight": args.height,
            "fpsNumerator": 60,
            "fpsDenominator": 1,
        },
    )

    scenes = req("GetSceneList")
    if SCENE not in [s["sceneName"] for s in scenes.get("scenes", [])]:
        req("CreateScene", {"sceneName": SCENE})
    for scene in scenes.get("scenes", []):
        if scene["sceneName"] != SCENE:
            req("RemoveScene", {"sceneName": scene["sceneName"]})
    req("SetCurrentProgramScene", {"sceneName": SCENE})

    existing_inputs = {i["inputName"] for i in req("GetInputList").get("inputs", [])}
    for name in sorted(existing_inputs - set(DESIRED_INPUTS)):
        if name not in ("Desktop Audio", "Mic/Aux"):
            req("RemoveInput", {"inputName": name})

    existing_inputs = {i["inputName"] for i in req("GetInputList").get("inputs", [])}

    def ensure_input(name: str, kind: str, settings: dict) -> None:
        if name in existing_inputs:
            req("SetInputSettings", {"inputName": name, "inputSettings": settings, "overlay": True})
        else:
            req(
                "CreateInput",
                {
                    "sceneName": SCENE,
                    "inputName": name,
                    "inputKind": kind,
                    "inputSettings": settings,
                    "sceneItemEnabled": True,
                },
            )

    prefix = args.channel_prefix
    ensure_input(
        "stage",
        "vkinterop_dmabuf_source",
        {"channel": f"{prefix}stage", "explicit_sync": True, "flip_y": False, "socket_path": ""},
    )
    ensure_input(
        "gyro",
        "vkinterop_dmabuf_source",
        {"channel": f"{prefix}gyro", "explicit_sync": True, "flip_y": False, "socket_path": ""},
    )
    ensure_input(
        "Title",
        "text_ft2_source_v2",
        {
            "text": "VULKAN GYROSCOPE",
            "font": {"face": "DejaVu Sans", "size": 64, "flags": 1, "style": "Bold"},
            "color1": 0xFFF2F4FF,
            "color2": 0xFFF2F4FF,
            "outline": True,
            "drop_shadow": True,
            "antialiasing": True,
        },
    )
    ensure_input(
        "Proof",
        "text_ft2_source_v2",
        {
            "text": "pahoe.Image \u2192 OBS   \u2022   uploads=0   \u2022   downloads=0   \u2022   explicit DRM syncobj",
            "font": {"face": "DejaVu Sans Mono", "size": 28, "flags": 0, "style": ""},
            "color1": 0xFFFFC28A,
            "color2": 0xFFFFC28A,
            "outline": True,
            "drop_shadow": True,
            "antialiasing": True,
        },
    )

    items = {it["sourceName"] for it in req("GetSceneItemList", {"sceneName": SCENE}).get("sceneItems", [])}
    for name in DESIRED_INPUTS:
        if name not in items:
            req("CreateSceneItem", {"sceneName": SCENE, "sourceName": name, "sceneItemEnabled": True})

    items = {it["sourceName"]: it for it in req("GetSceneItemList", {"sceneName": SCENE}).get("sceneItems", [])}
    # OBS scene item index 0 is the bottom layer: stage -> gyro -> Title -> Proof.
    for name, idx in (("stage", 0), ("gyro", 1), ("Title", 2), ("Proof", 3)):
        if name in items:
            req(
                "SetSceneItemIndex",
                {"sceneName": SCENE, "sceneItemId": items[name]["sceneItemId"], "sceneItemIndex": idx},
            )
    for name, pos in (("Title", (64.0, 30.0)), ("Proof", (64.0, 116.0))):
        if name in items:
            req(
                "SetSceneItemTransform",
                {
                    "sceneName": SCENE,
                    "sceneItemId": items[name]["sceneItemId"],
                    "sceneItemTransform": {"positionX": pos[0], "positionY": pos[1]},
                },
            )

    print(f"Configured OBS collection {COLLECTION!r}, scene {SCENE!r} ({args.width}x{args.height}@60)")
    print("Next: python examples/pahoe_vulkan_gyro_obs.py")
    ws.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
