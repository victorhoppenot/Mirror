

from __future__ import annotations

import queue
import threading
import time
from dataclasses import dataclass
from typing import Callable

import numpy as np

SAMPLE_RATE = 16000
DEFAULT_MODEL = "nvidia/parakeet-tdt-0.6b-v3"


@dataclass
class VadConfig:
    frame_ms: int = 30
    snr_factor: float = 3.0
    threshold: float = 0.004
    noise_alpha: float = 0.05
    warmup: float = 0.5
    hangover: float = 0.8
    max_segment: float = 20.0
    min_segment: float = 0.3
    pre_roll: float = 0.3


class ParakeetTranscriber:

    def __init__(
        self,
        on_text: Callable[[str, float, float], None],
        model_name: str = DEFAULT_MODEL,
        device: str | None = None,
        vad: VadConfig | None = None,
        use_vad: bool = True,
    ) -> None:
        self.on_text = on_text
        self.model_name = model_name
        self.device = device
        self.vad = vad or VadConfig()
        self.use_vad = use_vad

        self._queue: queue.Queue[np.ndarray | None] = queue.Queue(maxsize=32)
        self._thread = threading.Thread(target=self._worker, daemon=True)
        self._ready = threading.Event()

        self._frame_len = SAMPLE_RATE * self.vad.frame_ms // 1000
        self._partial = np.zeros(0, dtype=np.float32)
        self._segment: list[np.ndarray] = []
        self._preroll: list[np.ndarray] = []
        self._preroll_frames = max(1, int(self.vad.pre_roll * 1000 / self.vad.frame_ms))
        self._silent_frames = 0
        self._hangover_frames = max(1, int(self.vad.hangover * 1000 / self.vad.frame_ms))
        self._in_speech = False
        self._noise_rms = self.vad.threshold
        self._seg_samples = 0
        self._warmup_frames = int(self.vad.warmup * 1000 / self.vad.frame_ms)

    

    def start(self) -> None:
        self._thread.start()

    def wait_ready(self, timeout: float | None = None) -> bool:
        return self._ready.wait(timeout)

    def feed(self, pcm: bytes) -> None:
        samples = np.frombuffer(pcm, dtype="<i2").astype(np.float32) / 32768.0

        if not self.use_vad:
            self._segment.append(samples)
            self._seg_samples += len(samples)
            if self._seg_samples / SAMPLE_RATE >= self.vad.max_segment:
                self._close_segment()
            return

        self._partial = np.concatenate((self._partial, samples))

        n_frames = len(self._partial) // self._frame_len
        for i in range(n_frames):
            frame = self._partial[i * self._frame_len : (i + 1) * self._frame_len]
            self._push_frame(frame)
        self._partial = self._partial[n_frames * self._frame_len :]

    @property
    def pending_seconds(self) -> float:
        return (self._seg_samples + len(self._partial)) / SAMPLE_RATE

    def flush(self) -> None:
        if len(self._partial):
            self._segment.append(self._partial)
            self._partial = np.zeros(0, dtype=np.float32)
        self._close_segment()

    def stop(self) -> None:
        self._queue.put(None)
        self._thread.join(timeout=30)


    def _push_frame(self, frame: np.ndarray) -> None:
        rms = float(np.sqrt(np.mean(frame * frame)))

        if self._warmup_frames > 0:
            self._warmup_frames -= 1
            self._noise_rms += self.vad.noise_alpha * (rms - self._noise_rms)
            return

        speech = rms >= max(self._noise_rms * self.vad.snr_factor, self.vad.threshold)

        if not speech:
            self._noise_rms += self.vad.noise_alpha * (rms - self._noise_rms)

        if not self._in_speech:
            self._preroll.append(frame)
            if len(self._preroll) > self._preroll_frames:
                self._preroll.pop(0)
            if speech:
                self._in_speech = True
                self._segment = list(self._preroll)
                self._seg_samples = sum(len(f) for f in self._segment)
                self._preroll = []
                self._silent_frames = 0
            return

        self._segment.append(frame)
        self._seg_samples += len(frame)
        self._silent_frames = 0 if speech else self._silent_frames + 1

        if (self._silent_frames >= self._hangover_frames
                or self._seg_samples / SAMPLE_RATE >= self.vad.max_segment):
            self._close_segment()

    def _close_segment(self) -> None:
        if not self._segment:
            self._in_speech = False
            return

        audio = np.concatenate(self._segment)
        self._segment = []
        self._seg_samples = 0
        self._in_speech = False
        self._silent_frames = 0

        if len(audio) / SAMPLE_RATE < self.vad.min_segment:
            return
        try:
            self._queue.put_nowait(audio)
        except queue.Full:
            pass


    def _load_model(self):
        import torch
        from transformers import AutoModel, AutoProcessor

        device = self.device
        if device is None:
            device = "cuda" if torch.cuda.is_available() else "cpu"
        dtype = torch.float16 if device.startswith("cuda") else torch.float32

        processor = AutoProcessor.from_pretrained(self.model_name)
        model = AutoModel.from_pretrained(self.model_name, dtype=dtype)
        model.to(device)
        model.eval()
        return processor, model, device

    def _worker(self) -> None:
        import torch

        processor, model, device = self._load_model()
        self.device = device
        self._ready.set()

        while True:
            audio = self._queue.get()
            if audio is None:
                return

            started = time.monotonic()
            inputs = processor(audio, sampling_rate=SAMPLE_RATE, return_tensors="pt")
            inputs = inputs.to(device, dtype=model.dtype)
            with torch.inference_mode():
                outputs = model.generate(**inputs)
            sequences = getattr(outputs, "sequences", outputs)
            text = processor.batch_decode(sequences, skip_special_tokens=True)[0]

            text = (text or "").strip()
            if text:
                self.on_text(text, time.monotonic() - started, len(audio) / SAMPLE_RATE)
