#!/usr/bin/env python3
"""
Notif Stucture:
[0:4]  little-endian uint32 sequence number
[4]    flags: bit 0 = end of a press (no PCM in this packet)
[5]    reserved
[6:]   16 kHz mono signed 16-bit little-endian PCM

Usage:
    pip install bleak
    python tools/ble_audio_server.py                 
    python tools/ble_audio_server.py -o rec.wav -d 30
python tools/ble_audio_server.py --play          
python tools/ble_audio_server.py --transcribe    
python tools/ble_audio_server.py --assistant     
"""

import argparse
import asyncio
import struct
import sys
import time
import wave

from bleak import BleakClient, BleakScanner

DEVICE_NAME = "MirrorMic"
AUDIO_CHAR_UUID = "6e400002-c3a9-4f2e-9b11-000000000001"

SAMPLE_RATE = 16000
CHANNELS = 1
SAMPLE_WIDTH = 2

HEADER_LEN = 6
FLAG_TALK_END = 0x01


class Stats:
    def __init__(self):
        self.packets = 0
        self.bytes = 0
        self.lost = 0
        self.next_seq = None
        self.start = time.monotonic()

    def update(self, seq: int, payload_len: int) -> None:
        self.packets += 1
        self.bytes += payload_len
        if self.next_seq is not None and seq != self.next_seq:
            self.lost += (seq - self.next_seq) & 0xFFFFFFFF
        self.next_seq = (seq + 1) & 0xFFFFFFFF

    def line(self) -> str:
        elapsed = max(time.monotonic() - self.start, 1e-6)
        secs_audio = self.bytes / (SAMPLE_RATE * SAMPLE_WIDTH * CHANNELS)
        return (
            f"\r{self.packets:6d} pkts  {self.bytes / 1024:8.1f} KiB  "
            f"{self.bytes * 8 / elapsed / 1000:6.1f} kbps  "
            f"audio {secs_audio:6.1f}s / wall {elapsed:6.1f}s  "
            f"lost {self.lost}"
        )


async def find_device(address: str | None, timeout: float):
    if address:
        print(f"Connecting to {address} ...")
        return address
    print(f"Scanning for {DEVICE_NAME} ...")
    device = await BleakScanner.find_device_by_name(DEVICE_NAME, timeout=timeout)
    if device is None:
        sys.exit(f"Device {DEVICE_NAME!r} not found. Is it powered and advertising?")
    print(f"Found {device.name} @ {device.address}")
    return device


async def stream(args) -> None:
    stats = Stats()
    sink = None
    flusher = None
    wav = wave.open(args.output, "wb")
    wav.setnchannels(CHANNELS)
    wav.setsampwidth(SAMPLE_WIDTH)
    wav.setframerate(SAMPLE_RATE)

    assistant = None
    if args.assistant:
        from assistant import VoiceAssistant
        from llm import QwenChat
        from tts import KokoroTTS

        def on_reply(text: str) -> None:
            print(f"\r\033[K[llm] {text}", flush=True)

        def on_status(text: str) -> None:
            print(f"\r\033[K[assistant] {text}", flush=True)

        assistant = VoiceAssistant(
            sink=None,             llm=QwenChat(
                model_name=args.llm_model,
                max_new_tokens=args.max_new_tokens,
                load_in_4bit=not args.llm_no_4bit,
            ),
            tts=KokoroTTS(voice=args.voice, device=args.tts_device),
            on_reply=on_reply,
            on_status=on_status,
        )
        
        assistant.start()

    asr = None
    if args.transcribe:
        from parakeet_asr import ParakeetTranscriber, VadConfig

        def on_text(text: str, elapsed: float, seconds: float) -> None:
            print(f"\r\033[K[asr {seconds:.1f}s audio in {elapsed:.2f}s] {text}", flush=True)
            if assistant is not None:
                assistant.handle_transcript(text)

        asr = ParakeetTranscriber(
            on_text,
            model_name=args.model,
            device=args.device,
            vad=VadConfig(
                threshold=args.vad_threshold,
                hangover=args.vad_hangover,
                snr_factor=args.vad_snr,
            ),
            
            use_vad=args.server_vad,
        )
        asr.start()
        print(f"Loading {args.model} ...")
        asr.wait_ready()
        print(f"Model ready on {asr.device}.")

    player = None
    if args.play:
        from local_player import LocalPlayer

        player = LocalPlayer()
        player.start()

    done = asyncio.Event()
    last_packet = 0.0

    def on_notify(_sender, data: bytearray) -> None:
        nonlocal last_packet
        if len(data) < HEADER_LEN:
            return
        seq, flags = struct.unpack_from("<IB", data, 0)
        pcm = bytes(data[HEADER_LEN:])
        stats.update(seq, len(pcm))
        last_packet = time.monotonic()

        wav.writeframes(pcm)
        if player is not None:
            player.write(pcm)
        if asr is not None:
            asr.feed(pcm)
            if flags & FLAG_TALK_END:

                asr.flush()
        if stats.packets % 20 == 0:
            print(stats.line(), end="", flush=True)

    async def idle_flush() -> None:

        while True:
            await asyncio.sleep(0.1)
            if asr.pending_seconds <= 0 or last_packet == 0.0:
                continue
            if time.monotonic() - last_packet >= args.idle_flush:
                asr.flush()

    device = await find_device(args.address, args.scan_timeout)

    try:
        async with BleakClient(device, timeout=args.scan_timeout) as client:
            print(f"Connected. MTU = {client.mtu_size}")

            if assistant is not None:
                from ble_playback import BlePlaybackSink

                from audio_codec import ReplyCodec

                sink = BlePlaybackSink(
                    client,
                    asyncio.get_running_loop(),
                    preroll=args.preroll,
                    codec=ReplyCodec(args.reply_format),
                )
                assistant.sink = sink

            if asr is not None:
                flusher = asyncio.create_task(idle_flush())

            await client.start_notify(AUDIO_CHAR_UUID, on_notify)
            print("Streaming — Ctrl-C to stop.")
            if args.duration:
                await asyncio.wait_for(done.wait(), timeout=args.duration)
            else:
                await done.wait()
    except (asyncio.TimeoutError, KeyboardInterrupt):
        pass
    finally:
        print(stats.line())
        wav.close()
        if flusher is not None:
            flusher.cancel()
        if assistant is not None:
            assistant.stop()
        if sink is not None:
            await sink.close()
        if asr is not None:
            asr.flush()
            asr.stop()
        if player is not None:
            if player.underruns:
                print(f"\n{player.underruns} playback underruns")
            player.close()
        secs = stats.bytes / (SAMPLE_RATE * SAMPLE_WIDTH * CHANNELS)
        print(f"\nWrote {secs:.1f}s of audio to {args.output}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("-o", "--output", default="out.wav", help="output WAV path")
    parser.add_argument("-a", "--address", help="BLE address, skips the scan")
    parser.add_argument(
        "-d", "--duration", type=float, help="stop after N seconds (default: until Ctrl-C)"
    )
    parser.add_argument("--scan-timeout", type=float, default=15.0)
    parser.add_argument("--play", action="store_true", help="play live via sounddevice")
    parser.add_argument(
        "--transcribe", action="store_true", help="live transcription with NVIDIA Parakeet"
    )
    parser.add_argument("--model", default="nvidia/parakeet-tdt-0.6b-v3", help="ASR model id")
    parser.add_argument("--device", help="torch device for ASR (default: cuda if available)")
    parser.add_argument(
        "--server-vad",
        action="store_true",
        help="segment with the energy VAD instead of the device's press/release; "
        "only useful if push-to-talk is disabled in firmware",
    )
    parser.add_argument(
        "--idle-flush",
        type=float,
        default=0.35,
        help="transcribe once the BLE stream has been quiet this long, in seconds",
    )
    parser.add_argument(
        "--assistant",
        action="store_true",
        help="full voice loop: transcribe, answer with Qwen3, speak it back on the device",
    )
    parser.add_argument("--llm-model", default="Qwen/Qwen3-8B", help="chat model id")
    parser.add_argument(
        "--llm-no-4bit", action="store_true", help="load the LLM unquantised (needs the VRAM)"
    )
    parser.add_argument(
        "--max-new-tokens", type=int, default=200, help="cap on reply length"
    )
    parser.add_argument(
        "--preroll",
        type=float,
        default=2.0,
        help="seconds of reply audio to render before speaking starts; the "
        "cushion against the model stalling mid-reply",
    )
    parser.add_argument(
        "--reply-format",
        choices=("ulaw8k", "pcm16"),
        default="ulaw8k",
        help="downlink audio format: ulaw8k is 8 kB/s telephone quality (default), "
        "pcm16 is 32 kB/s full quality",
    )
    parser.add_argument("--voice", default="af_heart", help="Kokoro voice id")
    parser.add_argument(
        "--tts-device",
        default="cpu",
        help="onnxruntime provider for Kokoro: cpu (default) or cuda (needs onnxruntime-gpu)",
    )
    parser.add_argument(
        "--vad-threshold",
        type=float,
        default=0.004,
        help="absolute RMS floor for speech, 0..1 full scale",
    )
    parser.add_argument(
        "--vad-snr",
        type=float,
        default=3.0,
        help="how far a frame must beat the tracked noise floor to count as speech",
    )
    parser.add_argument(
        "--vad-hangover",
        type=float,
        default=0.8,
        help="trailing silence that ends an utterance, in seconds",
    )
    args = parser.parse_args()
    if args.assistant:
        args.transcribe = True

    try:
        asyncio.run(stream(args))
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
