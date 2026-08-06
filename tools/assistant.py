from __future__ import annotations

import queue
import threading
import time
from typing import Callable


class VoiceAssistant:
    def __init__(
        self,
        sink,
        llm,
        tts,
        on_reply: Callable[[str], None] | None = None,
        on_status: Callable[[str], None] | None = None,
    ) -> None:
        self.sink = sink
        self.llm = llm
        self.tts = tts
        self.on_reply = on_reply or (lambda text: None)
        self.on_status = on_status or (lambda text: None)

        self._queue: queue.Queue[str | None] = queue.Queue(maxsize=2)
        self._thread = threading.Thread(target=self._worker, daemon=True)
        self._ready = threading.Event()

    def start(self) -> None:
        self._thread.start()

    def wait_ready(self, timeout: float | None = None) -> bool:
        return self._ready.wait(timeout)

    def handle_transcript(self, text: str) -> None:
        text = text.strip()
        if not text:
            return
        try:
            self._queue.put_nowait(text)
        except queue.Full:
            self.on_status(f"busy, dropped: {text!r}")

    def stop(self, timeout: float = 5.0) -> None:
        try:
            self._queue.put_nowait(None)
        except queue.Full:
            pass
        self._thread.join(timeout=timeout)

    def _worker(self) -> None:
        self.on_status("loading Qwen3 ...")
        self.llm.load()
        self.on_status("loading Kokoro ...")
        self.tts.load()
        self._ready.set()

        while True:
            user_text = self._queue.get()
            if user_text is None:
                return
            try:
                self._respond(user_text)
            except Exception as exc:
                self.on_status(f"reply failed: {exc!r}")

    def _respond(self, user_text: str) -> None:
        started = time.monotonic()
        future = self.sink.begin() if self.sink is not None else None
        parts: list[str] = []
        audio_seconds = 0.0

        try:
            for sentence in self.llm.reply_stream(user_text):
                parts.append(sentence)
                pcm = self.tts.synth(sentence)
                if not pcm:
                    continue
                audio_seconds += len(pcm) / 32000
                if self.sink is not None:
                    self.sink.feed(pcm)
        finally:
            if self.sink is not None:
                self.sink.end()

        reply = " ".join(parts).strip()
        if reply:
            self.on_reply(reply)
            self.on_status(
                f"{audio_seconds:.1f}s of audio, rendered in "
                f"{time.monotonic() - started:.2f}s"
            )

        if future is not None:
            future.result(timeout=audio_seconds + 120)
