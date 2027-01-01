"""Compare upstream BPE diagnostics, independently of vinput's hotword preprocessing."""

import hashlib
import json
import os
import subprocess
import tempfile
from pathlib import Path

import sentencepiece

RELEASES = "https://github.com/k2-fsa/sherpa-onnx/releases/download"
RUNTIMES = {
    "v2.0.3": "c16987540bc90cd10bab271023b2dcfb0864892b5af74cb1c9a9c7f1c4efe3af",
    "v2.0.4": "cfcec5d93bf52bd3d4653fe766a6cf6018ca2986563a4245617b9353c1eb1327",
}
# vinput-registry 5277c862, registry/models.json
MODELS = {
    "offline": (
        "sherpa-onnx-x-asr-zipformer-transducer-zh-en-punct-int8-2026-06-03",
        "5d02c36d7b44e886b7c8f0d8e051f8713acab96c264bb6ef9e718be39a6a2224",
    ),
    "streaming": (
        "sherpa-onnx-x-asr-960ms-streaming-zipformer-transducer-zh-en-punct-int8-2026-06-05",
        "0a92b798bd6801c333c7ce8aebf5ba769bfe7f3f3511699a67837b2288428603",
    ),
}
KNOWN = "▁语 ▁音 ▁识 ▁别 :3.5\n"
CASES = {
    "baseline": None,
    "empty": "",
    "scored": "语 音 识 别 :3.5\n",
    "bilingual": "中 国 the\n",
    "pieces": KNOWN,
    "mixed": KNOWN + "▁语 <unk>\n",
    "rare": KNOWN + "🦄\n",
}


def unpack(root, tag, name, digest):
    archive = root / f"{name}.tar.bz2"
    url = f"{RELEASES}/{tag}/{archive.name}"
    subprocess.run(["curl", "-fsSL", "--retry", "3", "-o", archive, url], check=True)
    with archive.open("rb") as stream:
        if hashlib.file_digest(stream, "sha256").hexdigest() != digest:
            raise ValueError(f"Checksum mismatch for {archive.name}")
    subprocess.run(["tar", "-xjf", archive, "-C", root], check=True)
    return root / name


def prepare_model(model):
    tokens = {line.split()[0] for line in (model / "tokens.txt").read_text().splitlines() if line}
    if not {"▁语", "▁音", "▁识", "▁别", "<unk>"} <= tokens:
        raise ValueError("Mixed batch must use recognized pieces including the literal <unk>")
    sp = sentencepiece.SentencePieceProcessor(model_file=str(model / "bpe.model"))
    with (model / "bpe.vocab").open("w") as vocab:
        for i in range(sp.get_piece_size()):
            print(sp.id_to_piece(i), sp.get_score(i), sep="\t", file=vocab)


def compare(runtime, version, mode, model):
    binary = "sherpa-onnx-offline" if mode == "offline" else "sherpa-onnx"
    args = [runtime / "bin" / binary, "--tokens=tokens.txt", "--modeling-unit=bpe"]
    args += ["--bpe-vocab=bpe.vocab", "--decoding-method=modified_beam_search", "--num-threads=1"]
    for role in ("encoder", "decoder", "joiner"):
        (weight,) = model.glob(f"{role}*.onnx")
        args.append(f"--{role}={weight.name}")
    for case, content in CASES.items():
        flags = []
        if content is not None:
            (model / "hotwords.txt").write_text(content)
            flags.append("--hotwords-file=hotwords.txt")
        result = subprocess.run(
            [*args, *flags, "test_wavs/0.wav"],
            cwd=model,
            env={**os.environ, "LD_LIBRARY_PATH": str(runtime / "lib")},
            capture_output=True,
            text=True,
            timeout=60,
        )
        log = result.stdout + "\n" + result.stderr
        transcripts = [
            json.loads(line)["text"] for line in log.splitlines() if line.startswith("{")
        ]
        rejected = "No hotwords will be used." in log
        print(version, mode, case, result.returncode, f"batch_rejected={rejected}", transcripts)
        if rejected:
            print(next(line for line in log.splitlines() if "No hotwords will be used." in line))
        # The rare character is observational. The literal <unk> case is deterministic.
        if result.returncode or not any(transcripts):
            raise RuntimeError(log)
        if case != "rare" and rejected != (case == "mixed" and version == "v2.0.4"):
            raise AssertionError(log)
        if not rejected and "Failed to encode some hotwords" in log:
            raise AssertionError(log)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        runtimes = {
            tag: unpack(root, tag, f"sherpa-onnx-{tag}-linux-x64-shared-no-tts", digest)
            for tag, digest in RUNTIMES.items()
        }
        for mode, (name, digest) in MODELS.items():
            model = unpack(root, "asr-models", name, digest)
            prepare_model(model)
            for tag, runtime in runtimes.items():
                compare(runtime, tag, mode, model)
