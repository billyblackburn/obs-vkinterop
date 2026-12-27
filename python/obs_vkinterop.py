"""Zero-dependency ctypes Python client for obs-vkinterop DMA-BUF streaming."""

from __future__ import annotations

import ctypes
from pathlib import Path
from typing import Optional

_DEFAULT_LIB = Path(__file__).resolve().parent.parent / "build" / "libvkinterop_obs_sender.so"


def _load_lib(lib_path: Optional[Path] = None) -> ctypes.CDLL:
    path = Path(lib_path) if lib_path else _DEFAULT_LIB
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
