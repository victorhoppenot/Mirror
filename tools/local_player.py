"""
Playback
"""

from __future__ import annotations

import threading

SAMPLE_RATE = 16000
SAMPLE_WIDTH = 2


PREBUFFER_SECONDS = 0.25

MAX_BUFFER_SECONDS = 1.0


class LocalPlayer:
    def __init__(self, blocksize: int = 512) -> None:
        import sounddevice as sd

        self._lock = threading.Lock()
        self._buf = bytearray()
        self._filling = True
        self._underruns = 0
        self._prebuffer = int(PREBUFFER_SECONDS * SAMPLE_RATE) * SAMPLE_WIDTH
        self._max_buffer = int(MAX_BUFFER_SECONDS * SAMPLE_RATE) * SAMPLE_WIDTH

        self._stream = sd.RawOutputStream(
            samplerate=SAMPLE_RATE,
            channels=1,
            dtype="int16",
            blocksize=blocksize,
            callback=self._callback,
        )

    @property
    def underruns(self) -> int:
        return self._underruns

    def start(self) -> None:
        self._stream.start()

    def write(self, pcm: bytes) -> None:
        with self._lock:
            self._buf += pcm
            if self._filling and len(self._buf) >= self._prebuffer:
                self._filling = False
            if len(self._buf) > self._max_buffer:
                del self._buf[: len(self._buf) - self._max_buffer]

    def close(self) -> None:
        self._stream.stop()
        self._stream.close()

    def _callback(self, outdata, frames, time_info, status) -> None:
        need = frames * SAMPLE_WIDTH
        with self._lock:
            if self._filling or len(self._buf) < need:

                if not self._filling:
                    self._filling = True
                    self._underruns += 1
                outdata[:] = bytes(need)
                return
            outdata[:] = bytes(self._buf[:need])
            del self._buf[:need]
