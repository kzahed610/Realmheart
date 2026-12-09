#!/usr/bin/env python3
"""Sherpa-ONNX keyword spotter helper for the Realmheart companion widget.

Protocol (all on stdout, line-buffered; stderr unused):
  -> prints "READY" once the model is loaded
  -> prints "WAKE" each time the configured phrase is spotted
  -> prints "ERROR <message>" and exits 2 on setup failure

Input: raw little-endian s16 PCM, 16000 Hz mono, on stdin, continuous.
The parent (widget) owns the microphone; this helper only spots.

The wake phrase is arbitrary text ("Hey Hermes"): it is encoded against
the model's tokens.txt vocabulary by greedy longest-match, so no
retraining or re-download is needed when the phrase changes.
"""

import argparse
import array
import sys
import tempfile
from pathlib import Path


def load_vocab(tokens_path: Path) -> set:
    vocab = set()
    for line in tokens_path.read_text(encoding="utf-8").splitlines():
        parts = line.rsplit(None, 1)
        if len(parts) == 2 and parts[0]:
            vocab.add(parts[0])
    return vocab


def encode_greedy(word: str, vocab: set, longest: bool = True) -> list:
    text = "▁" + word
    max_len = max((len(t) for t in vocab), default=1)
    tokens = []
    pos = 0
    while pos < len(text):
        hit = None
        rng = (range(min(len(text), pos + max_len), pos, -1) if longest
               else range(pos + 1, min(len(text), pos + max_len) + 1))
        for end in rng:
            candidate = text[pos:end]
            if candidate in vocab:
                hit = candidate
                break
        if hit is None:
            raise ValueError(f"cannot tokenize {text[pos:]!r} with this vocabulary")
        tokens.append(hit)
        pos += len(hit)
    return tokens


def encode_candidates(phrase: str, vocab: set, bpe_model) -> list:
    """Candidate tokenizations for the phrase; any may fire the spotter.

    Preference order: the model's own SentencePiece BPE (exact training
    tokenization), greedy longest-match, greedy shortest-match. Word
    boundaries (▁) are never merged across.
    """
    words = phrase.upper().split()
    candidates = []
    if bpe_model is not None:
        try:
            import sentencepiece as spm  # noqa: PLC0415

            proc = spm.SentencePieceProcessor(model_file=str(bpe_model))
            pieces = []
            for word in words:
                pieces.extend(proc.encode("▁" + word, out_type=str))
            if pieces and all(p in vocab for p in pieces):
                candidates.append(pieces)
        except Exception:
            pass
    for longest in (True, False):
        try:
            tokens = []
            for word in words:
                tokens.extend(encode_greedy(word, vocab, longest))
            if tokens and tokens not in candidates:
                candidates.append(tokens)
        except ValueError:
            continue
    if not candidates:
        raise ValueError(
            f"cannot tokenize phrase {phrase!r} with this model vocabulary"
        )
    return candidates


def pick(model_dir: Path, stem: str) -> Path:
    """Prefer full-precision weights; int8 quantization dulls KWS
    sensitivity (Hermes' sherpa engine likewise excludes .int8 files)."""
    plain = sorted(
        p for p in model_dir.glob(f"{stem}*.onnx")
        if ".int8." not in p.name and p.is_file()
    )
    if plain:
        return plain[0]
    quantized = sorted(p for p in model_dir.glob(f"{stem}*.int8.onnx") if p.is_file())
    if quantized:
        return quantized[0]
    raise FileNotFoundError(f"no {stem}*.onnx in {model_dir}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--model-dir", required=True, type=Path)
    parser.add_argument("--phrase", required=True)
    parser.add_argument("--boost", type=float, default=2.2)
    # Mirrors Hermes' sherpa sensitivity mapping (0.05 + 0.4 * 0.45 = 0.23),
    # nudged lower because our capture path lacks their GUI gain staging.
    parser.add_argument("--threshold", type=float, default=0.20)
    args = parser.parse_args()

    try:
        import sherpa_onnx  # noqa: PLC0415 - optional runtime dep, probed here
    except ImportError as exc:
        print(f"ERROR sherpa_onnx python module unavailable: {exc}", flush=True)
        return 2

    model_dir: Path = args.model_dir
    try:
        vocab = load_vocab(model_dir / "tokens.txt")
        bpe_model = model_dir / "bpe.model"
        candidates = encode_candidates(
            args.phrase, vocab, bpe_model if bpe_model.is_file() else None
        )
        alias = "_".join(args.phrase.strip().split()) or "wake"
        score_part = f" :{args.boost}" if args.boost != 1.0 else ""
        keywords_text = "".join(
            " ".join(tokens) + f"{score_part} #{args.threshold} @{alias}\n"
            for tokens in candidates
        )
        with tempfile.NamedTemporaryFile(
            "w", suffix=".txt", delete=False, encoding="utf-8"
        ) as handle:
            handle.write(keywords_text)
            keywords_file = handle.name
        spotter = sherpa_onnx.KeywordSpotter(
            tokens=str(model_dir / "tokens.txt"),
            encoder=str(pick(model_dir, "encoder")),
            decoder=str(pick(model_dir, "decoder")),
            joiner=str(pick(model_dir, "joiner")),
            keywords_file=keywords_file,
            num_threads=1,
            keywords_score=args.boost,
            keywords_threshold=args.threshold,
        )
    except Exception as exc:  # setup failures are reported, never raised silently
        print(f"ERROR {exc}", flush=True)
        return 2

    print("READY", flush=True)
    stream = spotter.create_stream()
    stdin = sys.stdin.buffer
    try:
        while True:
            chunk = stdin.read(6400 * 2)  # 0.4 s of s16 mono
            if not chunk:
                return 0
            if len(chunk) % 2:
                chunk = chunk[:-1]
            samples = array.array("h")
            samples.frombytes(chunk)
            floats = array.array("f", (value / 32768.0 for value in samples))
            stream.accept_waveform(16000, floats)
            # NOTE: results must be polled after EVERY decode step in
            # sherpa-onnx 1.13 — draining first and checking afterwards
            # loses hits (verified against the model test wavs).
            while spotter.is_ready(stream):
                spotter.decode_stream(stream)
                result = spotter.get_result(stream)
                keyword = ""
                if isinstance(result, str):
                    keyword = result
                elif result is not None:
                    keyword = getattr(result, "keyword", "") or ""
                if keyword:
                    print("WAKE", flush=True)
                    stream = spotter.create_stream()
                    break
    except Exception as exc:
        print(f"ERROR spotter stream failed: {exc}", flush=True)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
