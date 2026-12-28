"""LZFSE decompression through Apple's liblzfse, for the AEA and UDIF readers."""

from __future__ import annotations

import ctypes
import ctypes.util
import os

BUILT = "build/lzfse/liblzfse.so"


class LzfseDecoder:
    def __init__(self) -> None:
        # Read here and not at import, so the order of imports and of setting the variable does not matter.
        path = os.environ.get("MALUM_LZFSE_SO") or (BUILT if os.path.exists(BUILT) else ctypes.util.find_library("lzfse"))
        if not path:
            raise RuntimeError("liblzfse not found: install liblzfse1 (Debian) or set MALUM_LZFSE_SO")
        self._lib = ctypes.CDLL(path)
        self._lib.lzfse_decode_scratch_size.restype = ctypes.c_size_t
        self._lib.lzfse_decode_buffer.argtypes = [
            ctypes.c_void_p,
            ctypes.c_size_t,
            ctypes.c_void_p,
            ctypes.c_size_t,
            ctypes.c_void_p,
        ]
        self._lib.lzfse_decode_buffer.restype = ctypes.c_size_t
        self._scratch = ctypes.create_string_buffer(self._lib.lzfse_decode_scratch_size())

    def decode(self, src: bytes, expected_len: int) -> bytes:
        # liblzfse returns the buffer size when the output does not fit, so one spare byte tells "exactly full"
        # from "too long".
        dst = ctypes.create_string_buffer(expected_len + 1)
        n = self._lib.lzfse_decode_buffer(dst, expected_len + 1, src, len(src), self._scratch)
        if n != expected_len:
            raise RuntimeError(f"LZFSE decode size mismatch: got {n}, expected {expected_len}")
        return dst.raw[:expected_len]
