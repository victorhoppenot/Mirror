"""Qwen3 chat wrapper.

"""

from __future__ import annotations

import re
import threading
from typing import Iterator

DEFAULT_MODEL = "Qwen/Qwen3-8B"
_SENTENCE_END = re.compile(r"([.!?。！？](?=\s|$)|\n)")

MIN_SENTENCE_CHARS = 12


def _split_sentences(buffer: str) -> tuple[list[str], str]:
    """Split off complete sentences, returning them plus the unfinished tail."""
    sentences: list[str] = []
    start = 0
    pos = 0
    while True:
        match = _SENTENCE_END.search(buffer, pos)
        if match is None:
            break
        end = match.end()
        pos = end
        candidate = buffer[start:end].strip()
        if len(candidate) < MIN_SENTENCE_CHARS and match.group() != "\n":

            continue
        if candidate:
            sentences.append(candidate)
        start = end
    return sentences, buffer[start:]

DEFAULT_SYSTEM_PROMPT = (
        "You are a voice assistant"
)


class QwenChat:
    """Multi-turn chat. `reply` blocks until the whole answer is generated."""

    def __init__(
        self,
        model_name: str = DEFAULT_MODEL,
        system_prompt: str = DEFAULT_SYSTEM_PROMPT,
        max_new_tokens: int = 200,
        max_history_turns: int = 8,
        load_in_4bit: bool = True,
        enable_thinking: bool = False,
    ) -> None:
        self.model_name = model_name
        self.system_prompt = system_prompt
        self.max_new_tokens = max_new_tokens
        self.max_history_turns = max_history_turns
        self.load_in_4bit = load_in_4bit
        self.enable_thinking = enable_thinking

        self.tokenizer = None
        self.model = None
        self._history: list[dict[str, str]] = []

    def load(self) -> None:
        import torch
        from transformers import AutoModelForCausalLM, AutoTokenizer, BitsAndBytesConfig

        quant_config = None
        if self.load_in_4bit:
            quant_config = BitsAndBytesConfig(
                load_in_4bit=True,
                bnb_4bit_quant_type="nf4",
                bnb_4bit_compute_dtype=torch.bfloat16,
                bnb_4bit_use_double_quant=True,
            )

        self.tokenizer = AutoTokenizer.from_pretrained(self.model_name)
        self.model = AutoModelForCausalLM.from_pretrained(
            self.model_name,
            quantization_config=quant_config,
            device_map="auto",
            dtype=torch.bfloat16,
        )
        self.model.eval()

    def reset(self) -> None:
        self._history.clear()

    def reply(self, user_text: str) -> str:
        """The whole answer, for callers that do not want it piecewise."""
        return " ".join(self.reply_stream(user_text))

    def _prompt(self, user_text: str) -> str:
        messages = [{"role": "system", "content": self.system_prompt}]
        messages += self._history
        messages.append({"role": "user", "content": user_text})
        try:
            text = self.tokenizer.apply_chat_template(
                messages,
                tokenize=False,
                add_generation_prompt=True,
                enable_thinking=self.enable_thinking,
            )
        except TypeError:
          
            text = self.tokenizer.apply_chat_template(
                messages, tokenize=False, add_generation_prompt=True
            )
        return text

    def reply_stream(self, user_text: str) -> Iterator[str]:

        import torch
        from transformers import TextIteratorStreamer

        if self.model is None:
            raise RuntimeError("QwenChat.load() must be called first")

        inputs = self.tokenizer(self._prompt(user_text), return_tensors="pt").to(
            self.model.device
        )
        streamer = TextIteratorStreamer(
            self.tokenizer, skip_prompt=True, skip_special_tokens=True
        )

        def run() -> None:
            with torch.no_grad():
                self.model.generate(
                    **inputs,
                    streamer=streamer,
                    max_new_tokens=self.max_new_tokens,
                    do_sample=True,
                    temperature=0.7,
                    top_p=0.8,
                    pad_token_id=self.tokenizer.eos_token_id,
                )

        thread = threading.Thread(target=run, daemon=True)
        thread.start()

        buffer = ""
        full = ""
        for piece in streamer:
            buffer += piece
            full += piece
            sentences, buffer = _split_sentences(buffer)
            for sentence in sentences:
                yield sentence

        thread.join()
        tail = buffer.strip()
        if tail:
            yield tail

        answer = full.strip()
        if answer:
            self._history.append({"role": "user", "content": user_text})
            self._history.append({"role": "assistant", "content": answer})
            excess = len(self._history) - self.max_history_turns * 2
            if excess > 0:
                del self._history[:excess]
