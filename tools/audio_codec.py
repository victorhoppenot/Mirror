"""
Reduce Sample Size
"""

from __future__ import annotations

import numpy as np
from scipy.signal import resample_poly

FORMAT_PCM16_16K = 0
FORMAT_ULAW_8K = 1

SOURCE_RATE = 16000

_SEG_UEND = np.array([0x3F, 0x7F, 0xFF, 0x1FF, 0x3FF, 0x7FF, 0xFFF, 0x1FFF], dtype=np.int32)
_ENC_BIAS = 33          
_ENC_CLIP = 8159
_DEC_BIAS = 0x84


def ulaw_encode(pcm16: np.ndarray) -> np.ndarray:
    #16-bit samples -> 8-bit
    value = pcm16.astype(np.int32) >> 2
    mask = np.where(value < 0, 0x7F, 0xFF).astype(np.int32)
    value = np.minimum(np.abs(value), _ENC_CLIP) + _ENC_BIAS
    segment = np.searchsorted(_SEG_UEND, value, side="left").astype(np.int32)
    saturated = segment >= 8
    segment = np.where(saturated, 0, segment)
    encoded = (segment << 4) | ((value >> (segment + 1)) & 0x0F)
    encoded = np.where(saturated, 0x7F, encoded)
    return ((encoded ^ mask) & 0xFF).astype(np.uint8)


def ulaw_decode(codes: np.ndarray) -> np.ndarray:
    #8-bit -> 6-bit
    u = (~codes.astype(np.int32)) & 0xFF
    magnitude = ((u & 0x0F) << 3) + _DEC_BIAS
    magnitude = magnitude << ((u & 0x70) >> 4)
    value = np.where(u & 0x80, _DEC_BIAS - magnitude, magnitude - _DEC_BIAS)
    return value.astype(np.int16)


class ReplyCodec:
    def __init__(self, name: str = "ulaw8k") -> None:
        self.name = name
        if name == "pcm16":
            self.format_id = FORMAT_PCM16_16K
            self.rate = 16000
            self.bytes_per_sample = 2
        elif name == "ulaw8k":
            self.format_id = FORMAT_ULAW_8K
            self.rate = 8000
            self.bytes_per_sample = 1
        else:
            raise ValueError(f"unknown reply format {name!r}")

    @property
    def bytes_per_sec(self) -> int:
        return self.rate * self.bytes_per_sample

    def encode(self, pcm: bytes) -> bytes:
        if self.format_id == FORMAT_PCM16_16K:
            return pcm
        samples = np.frombuffer(pcm, dtype="<i2")
        if samples.size == 0:
            return b""
        # 16 kHz -> 8 kHz. resample_poly low-pass filters, so this does not
        # alias the way plain decimation would.
        down = resample_poly(samples.astype(np.float32), 1, 2)
        return ulaw_encode(np.clip(down, -32768, 32767).astype(np.int16)).tobytes()
