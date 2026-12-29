"""Zero-dependency ctypes Python client for obs-vkinterop DMA-BUF streaming."""

from __future__ import annotations

import ctypes
import os
from pathlib import Path
from typing import Optional

_DEFAULT_LIB = Path(__file__).resolve().parent.parent / "build" / "libvkinterop_obs_sender.so"
OBS_VKINTEROP_DRM_FORMAT_ABGR8888 = 0x34324241  # VK_FORMAT_R8G8B8A8_UNORM (GS_RGBA)
OBS_VKINTEROP_DRM_FORMAT_ARGB8888 = 0x34325241  # VK_FORMAT_B8G8R8A8_UNORM (GS_BGRA)


class _ExternalSlot(ctypes.Structure):
    _fields_ = [
        ("fd", ctypes.c_int),
        ("stride", ctypes.c_uint32),
        ("offset", ctypes.c_uint32),
        ("modifier", ctypes.c_uint64),
    ]


def _load_lib(lib_path: Optional[Path] = None) -> ctypes.CDLL:
    env_path = os.environ.get("OBS_VKINTEROP_SENDER_LIB")
    path = Path(lib_path) if lib_path else (Path(env_path) if env_path else _DEFAULT_LIB)
    lib = ctypes.CDLL(str(path))
    lib.vkinterop_obs_sender_last_error.restype = ctypes.c_char_p
    lib.vkinterop_obs_sender_create_channel.argtypes = [
        ctypes.c_uint32,
        ctypes.c_uint32,
        ctypes.c_char_p,
        ctypes.c_char_p,
        ctypes.c_double,
    ]
    lib.vkinterop_obs_sender_create_channel.restype = ctypes.c_void_p
    lib.vkinterop_obs_sender_is_explicit_sync.argtypes = [ctypes.c_void_p]
    lib.vkinterop_obs_sender_is_explicit_sync.restype = ctypes.c_int
    lib.vkinterop_obs_sender_send_rgba.argtypes = [
        ctypes.c_void_p,
        ctypes.c_void_p,
        ctypes.c_size_t,
    ]
    lib.vkinterop_obs_sender_send_rgba.restype = ctypes.c_int
    lib.vkinterop_obs_sender_destroy.argtypes = [ctypes.c_void_p]
    lib.vkinterop_obs_sender_destroy.restype = None
    lib.vkinterop_obs_sender_connect_external.argtypes = [
        ctypes.c_uint32,
        ctypes.c_uint32,
        ctypes.c_uint32,
        ctypes.c_uint32,
        ctypes.POINTER(_ExternalSlot),
        ctypes.c_int,
        ctypes.c_char_p,
        ctypes.c_char_p,
        ctypes.c_double,
    ]
    lib.vkinterop_obs_sender_connect_external.restype = ctypes.c_void_p
    lib.vkinterop_obs_sender_send_external.argtypes = [
        ctypes.c_void_p,
        ctypes.c_uint32,
        ctypes.c_uint64,
    ]
    lib.vkinterop_obs_sender_send_external.restype = ctypes.c_int
    lib.vkinterop_obs_sender_last_error.restype = ctypes.c_char_p
    return lib


class Sender:
    """Streams RGBA8 frames into an OBS Studio `vkinterop Zero-Copy DMA-BUF` source."""

    def __init__(
        self,
        width: int,
        height: int,
        channel: str = "default",
        socket_path: Optional[str] = None,
        wait_seconds: float = 15.0,
        lib_path: Optional[Path] = None,
    ) -> None:
        self._lib = _load_lib(lib_path)
        chan_b = channel.encode("utf-8") if channel else b"default"
        sock_b = socket_path.encode("utf-8") if socket_path else None
        self._handle = self._lib.vkinterop_obs_sender_create_channel(
            int(width), int(height), chan_b, sock_b, float(wait_seconds)
        )
        if not self._handle:
            err = self._lib.vkinterop_obs_sender_last_error().decode("utf-8", errors="replace")
            raise RuntimeError(f"obs-vkinterop connect failed: {err}")
        self.width = int(width)
        self.height = int(height)
        self.channel = channel
        self.explicit_sync = bool(self._lib.vkinterop_obs_sender_is_explicit_sync(self._handle))

    def send_rgba(self, arr) -> None:
        """Send a contiguous RGBA8 NumPy array (H, W, 4) uint8 or (H*W,) uint32."""
        if not self._handle:
            raise RuntimeError("Sender is closed")
        nbytes = int(arr.nbytes)
        ptr = int(arr.ctypes.data)
        rc = self._lib.vkinterop_obs_sender_send_rgba(self._handle, ptr, nbytes)
        if rc != 0:
            err = self._lib.vkinterop_obs_sender_last_error().decode("utf-8", errors="replace")
            raise RuntimeError(f"obs-vkinterop send_rgba failed: {err}")

    def close(self) -> None:
        if getattr(self, "_handle", None):
            self._lib.vkinterop_obs_sender_destroy(self._handle)
            self._handle = None

    def __enter__(self) -> "Sender":
        return self

    def __exit__(self, *_exc) -> None:
        self.close()


class ExternalSender:
    """Zero-copy sender for caller-owned DMA-BUF slots (e.g. pahoe.Image exports).

    `slots` is a sequence of 1..3 mappings with keys/fields
    ``fd``, ``stride``, ``offset``, ``modifier`` (or tuples in that order).
    The slot images stay owned by the caller and must remain valid while connected.
    `sync_fd` is an optional exported timeline semaphore fd (or -1 for implicit sync).
    """

    def __init__(
        self,
        width: int,
        height: int,
        slots,
        *,
        drm_format: int = OBS_VKINTEROP_DRM_FORMAT_ABGR8888,
        channel: str = "default",
        socket_path: Optional[str] = None,
        sync_fd: int = -1,
        wait_seconds: float = 15.0,
        lib_path: Optional[Path] = None,
    ) -> None:
        self._lib = _load_lib(lib_path)
        slot_list = list(slots)
        if not 1 <= len(slot_list) <= 3:
            raise ValueError("ExternalSender supports 1..3 DMA-BUF slots")
        slot_arr = (_ExternalSlot * len(slot_list))()
        for i, slot in enumerate(slot_list):
            if isinstance(slot, dict):
                fd, stride, offset, modifier = (
                    slot["fd"],
                    slot["stride"],
                    slot.get("offset", 0),
                    slot.get("modifier", 0),
                )
            else:
                fd, stride, offset, modifier = slot
            slot_arr[i] = _ExternalSlot(int(fd), int(stride), int(offset), int(modifier))
        self._slot_arr = slot_arr
        self.width = int(width)
        self.height = int(height)
        self.channel = channel
        chan_b = channel.encode("utf-8") if channel else b"default"
        sock_b = socket_path.encode("utf-8") if socket_path else None
        self._handle = self._lib.vkinterop_obs_sender_connect_external(
            self.width,
            self.height,
            int(drm_format),
            len(slot_arr),
            slot_arr,
            int(sync_fd),
            chan_b,
            sock_b,
            float(wait_seconds),
        )
        if not self._handle:
            err = self._lib.vkinterop_obs_sender_last_error().decode("utf-8", errors="replace")
            raise RuntimeError(f"obs-vkinterop external connect failed: {err}")
        self.explicit_sync = bool(self._lib.vkinterop_obs_sender_is_explicit_sync(self._handle))

    def send_slot(self, slot: int, sync_point: int = 0) -> None:
        """Publish a newly rendered slot; sync_point is required (>0) for explicit sync."""
        if not self._handle:
            raise RuntimeError("ExternalSender is closed")
        rc = self._lib.vkinterop_obs_sender_send_external(self._handle, int(slot), int(sync_point))
        if rc != 0:
            err = self._lib.vkinterop_obs_sender_last_error().decode("utf-8", errors="replace")
            raise RuntimeError(f"obs-vkinterop send_external failed: {err}")

    def close(self) -> None:
        if getattr(self, "_handle", None):
            self._lib.vkinterop_obs_sender_destroy(self._handle)
            self._handle = None

    def __enter__(self) -> "ExternalSender":
        return self

    def __exit__(self, *_exc) -> None:
        self.close()
