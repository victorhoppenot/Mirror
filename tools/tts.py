"""Kokoro-82M text-to-speech"""

from __future__ import annotations

import os
import sys
import urllib.request
from pathlib import Path

import numpy as np
from scipy.signal import resample_poly

KOKORO_SAMPLE_RATE = 24000
TARGET_SAMPLE_RATE = 16000
DEFAULT_VOICE = "af_heart"
DEFAULT_LANG = "en-us"

_RELEASE = "https://github.com/thewh1teagle/kokoro-onnx/releases/download/model-files-v1.0"
MODEL_FILES = {
    "kokoro-v1.0.onnx": f"{_RELEASE}/kokoro-v1.0.onnx",
    "voices-v1.0.bin": f"{_RELEASE}/voices-v1.0.bin",
}


def cache_dir() -> Path:
    return Path(os.environ.get("KOKORO_CACHE", Path.home() / ".cache" / "kokoro-onnx"))


def ensure_model_files(directory: Path | None = None) -> tuple[Path, Path]:
    """Download the ONNX weights and voice pack on first use."""
    directory = directory or cache_dir()
    directory.mkdir(parents=True, exist_ok=True)

    paths = []
    for name, url in MODEL_FILES.items():
        path = directory / name
        if not path.exists():
            print(f"Downloading {name} -> {path} ...", file=sys.stderr, flush=True)
            tmp = path.with_suffix(path.suffix + ".part")
            urllib.request.urlretrieve(url, tmp)
            tmp.rename(path)
        paths.append(path)
    return paths[0], paths[1]


def to_pcm16(audio: np.ndarray) -> bytes:
    """Float [-1, 1] -> signed 16-bit little-endian bytes, with clipping."""
    clipped = np.clip(audio, -1.0, 1.0)
    return (clipped * 32767.0).astype("<i2").tobytes()


class KokoroTTS:
    """Wraps a Kokoro pipeline; `synth` returns 16 kHz mono PCM bytes."""

    def __init__(
        self,
        voice: str = DEFAULT_VOICE,
        lang: str = DEFAULT_LANG,
        speed: float = 1.0,
        device: str | None = None,
        model_path: str | None = None,
        voices_path: str | None = None,
    ) -> None:
        self.voice = voice
        self.lang = lang
        self.speed = speed

        self.device = (device or "cpu").lower()
        self.model_path = model_path
        self.voices_path = voices_path
        self.kokoro = None

    def load(self) -> None:
        from kokoro_onnx import Kokoro

        if self.model_path and self.voices_path:
            model, voices = Path(self.model_path), Path(self.voices_path)
        else:
            model, voices = ensure_model_files()

        if self.device.startswith("cuda"):

            import onnxruntime as ort

            if "CUDAExecutionProvider" in ort.get_available_providers():
                os.environ.setdefault("ONNX_PROVIDER", "CUDAExecutionProvider")
            else:
                print(
                    "CUDAExecutionProvider unavailable (install onnxruntime-gpu); "
                    "running Kokoro on CPU",
                    file=sys.stderr,
                )

        self.kokoro = Kokoro(str(model), str(voices))

    def synth(self, text: str) -> bytes:
        """Synthesise text into 16 kHz mono s16le PCM."""
        if self.kokoro is None:
            raise RuntimeError("KokoroTTS.load() must be called first")
        text = text.strip()
        if not text:
            return b""

        samples, _rate = self.kokoro.create(
            text, voice=self.voice, speed=self.speed, lang=self.lang
        )
        audio = np.asarray(samples, dtype=np.float32).reshape(-1)
        if audio.size == 0:
            return b""

        return to_pcm16(resample_poly(audio, 2, 3))
