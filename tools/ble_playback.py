"""Stream reply audio to the device's playback characteristic.

Packets are
    [0]    flags: bit 0 = start of a reply, bit 1 = last packet of a reply
    [1]    format: 0 = 16 kHz mono s16le, 1 = 8 kHz mono G.711 µ-law
    [2:]   audio in that format

Buffering is two-stage, because there are two independent sources of jitter:

  TTS --> host backlog (unbounded) --> BLE --> device ring --> speaker
              absorbs generation                  absorbs BLE

The host backlog is what makes replies of any length work. Generation runs
faster than realtime, so once `preroll` seconds are in hand the backlog only
grows; the sender drains it at playback rate no matter how long the reply is.
Only the *device* buffer has a hard size limit, and pacing keeps it inside it.

Usage from a worker thread:

    future = sink.begin()
    for chunk in ...:
        sink.feed(chunk)
    sink.end()
    future.result()
"""

from __future__ import annotations

import asyncio
import time

from audio_codec import ReplyCodec

PLAY_CHAR_UUID = "6e400003-c3a9-4f2e-9b11-000000000001"

HEADER_LEN = 2
FLAG_START = 0x01
FLAG_END = 0x02

# How far ahead of real time to run. The device's 64 KiB ring holds 2 s of raw
# PCM or 8 s of µ-law, and it starts playing at 800 ms, so 1.5 s sits well
# inside it while leaving room for the stalls BlueZ occasionally takes.
LEAD_SECONDS = 1.5

# Audio to have in hand before the first packet goes out. This is the cushion
# against the model stalling mid-reply; it costs exactly this much latency.
PREROLL_SECONDS = 2.0

# Attempts per packet before abandoning a reply.
WRITE_RETRIES = 3


class BlePlaybackSink:
    def __init__(
        self,
        client,
        loop: asyncio.AbstractEventLoop,
        preroll: float = PREROLL_SECONDS,
        codec: ReplyCodec | None = None,
    ) -> None:
        self.client = client
        self.loop = loop
        self.preroll = preroll
        self.codec = codec or ReplyCodec("ulaw8k")
        self._queue: asyncio.Queue | None = None
        self._task = None

    # ---------------- thread-safe API ----------------

    def begin(self):
        """Open a reply. Returns a future that completes when audio is sent."""
        queue: asyncio.Queue = asyncio.Queue()
        self._queue = queue
        try:
            self._task = asyncio.run_coroutine_threadsafe(self._run(queue), self.loop)
        except RuntimeError:
            self._task = None   # loop already closed (shutting down)
        return self._task

    def feed(self, pcm: bytes) -> None:
        """Append rendered 16 kHz mono s16le audio. Safe from any thread."""
        encoded = self.codec.encode(pcm)
        if encoded:
            self._submit(encoded)

    def end(self) -> None:
        """Signal that no more audio is coming for this reply."""
        self._submit(None)

    def _submit(self, item) -> None:
        if self._queue is None:
            return
        queue = self._queue
        try:
            self.loop.call_soon_threadsafe(queue.put_nowait, item)
        except RuntimeError:
            pass   # loop already closed

    async def close(self) -> None:
        if self._task is not None:
            self._task.cancel()
            self._task = None

    # ---------------- sender ----------------

    async def _run(self, queue: asyncio.Queue) -> None:
        # ATT write payload is MTU - 3; keep PCM 16-bit aligned.
        mtu = getattr(self.client, "mtu_size", 23) or 23
        chunk_max = max(2, ((mtu - 3 - HEADER_LEN) // 2) * 2)
        rate = self.codec.bytes_per_sec
        preroll_bytes = int(self.preroll * rate)

        backlog = bytearray()
        finished = False
        underflows = 0

        # Phase 1: build the cushion (or take whatever a short reply produced).
        while not finished and len(backlog) < preroll_bytes:
            item = await queue.get()
            if item is None:
                finished = True
            else:
                backlog += item

        # Phase 2: stream at playback rate, topping up from the backlog.
        started = time.monotonic()
        total = 0
        sent = 0.0
        stalled = 0.0
        first = True

        while True:
            while True:
                try:
                    item = queue.get_nowait()
                except asyncio.QueueEmpty:
                    break
                if item is None:
                    finished = True
                else:
                    backlog += item

            if not backlog:
                if finished:
                    break
                # Generation fell behind playback: wait for more. The device is
                # riding on its own buffer meanwhile, so short stalls are silent.
                underflows += 1
                item = await queue.get()
                if item is None:
                    finished = True
                else:
                    backlog += item
                continue

            piece = bytes(backlog[:chunk_max])
            del backlog[:chunk_max]

            flags = FLAG_START if first else 0
            first = False
            if finished and not backlog:
                flags |= FLAG_END

            header = bytes((flags, self.codec.format_id))
            if not await self._write(header + piece, total):
                # Tell the device to stop waiting for the rest, otherwise it
                # starves on audio that is never coming.
                await self._write(bytes((FLAG_END, self.codec.format_id)), total)
                return

            total += len(piece)
            sent += len(piece) / rate
            lead = sent - (time.monotonic() - started)
            if lead > LEAD_SECONDS:
                await asyncio.sleep(lead - LEAD_SECONDS)
                stalled += lead - LEAD_SECONDS

        # Time spent writing, excluding the deliberate pacing sleeps. If this
        # rate is below what the format needs, the link cannot keep the device fed and
        # no amount of buffering will stop the audio breaking up.
        busy = max(time.monotonic() - started - stalled, 1e-6)
        note = f", {underflows} generation underflows" if underflows else ""
        print(
            f"\r\033[K[play] {self.codec.name} {total / 1024:.1f} KiB in {busy:.2f}s = "
            f"{total / busy / 1000:.1f} kB/s (need {rate / 1000:.1f}){note}",
            flush=True,
        )

    async def _write(self, packet: bytes, offset: int) -> bool:
        """Write one packet, retrying a transient failure before giving up.

        A dropped write used to abort the rest of the reply *silently*, which
        looks on the device like a link that has gone dead mid-sentence.
        """
        for attempt in range(WRITE_RETRIES):
            try:
                await self.client.write_gatt_char(
                    PLAY_CHAR_UUID, packet, response=False
                )
                return True
            except Exception as exc:
                print(
                    f"\r\033[K[play] write failed at {offset} B "
                    f"(attempt {attempt + 1}/{WRITE_RETRIES}): {exc!r}",
                    flush=True,
                )
                await asyncio.sleep(0.02)
        return False
