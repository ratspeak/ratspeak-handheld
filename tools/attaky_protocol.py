"""Build the Attaky messaging-only archive without changing upstream provenance."""

import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile


ROOT = Path(__file__).resolve().parents[1]
CACHE = ROOT / ".pio/attaky-protocol"
TARGET = "xtensa-esp32s3-none-elf"
SOURCES = {
    "rsReticulumLite": "f7f7e67cfcb83361c21829dc1459b8fb7801c6ca62a5669535714f1ecc947fd1",
    "rsLXMFLite": "9275d32f7e705fd9ee651586e5f052e86c257476c140be1e6b6f52b2bfd836ed",
}


def stage_sources(stage: Path) -> Path:
    pins = json.loads((ROOT / "tools/release_identity.json").read_text())["sources"]
    for name, digest in SOURCES.items():
        commit = pins[name]["commit"]
        archive = CACHE / f"{name}.tar.gz"
        if not archive.exists():
            url = f"https://codeload.github.com/ratspeak/{name}/tar.gz/{commit}"
            subprocess.run(["curl", "-fsSL", "--retry", "2", url, "-o", str(archive)], check=True)
        if hashlib.sha256(archive.read_bytes()).hexdigest() != digest:
            raise ValueError(f"Unexpected source archive: {archive}")
        with tarfile.open(archive) as source:
            source.extractall(stage, filter="data")
        (stage / f"{name}-{commit}").rename(stage / name)

    protocol = stage / "handheld/protocol"
    shutil.copytree(ROOT / "protocol/src", protocol / "src", ignore=shutil.ignore_patterns("voice.rs"))
    shutil.copytree(ROOT / "protocol/include", protocol / "include")
    shutil.copyfile(ROOT / "LICENSE", protocol.parent / "LICENSE")
    manifest = (ROOT / "protocol/Cargo.toml").read_text().splitlines(keepends=True)
    (protocol / "Cargo.toml").write_text("".join(line for line in manifest if not line.startswith("lxst-")))
    lock = (ROOT / "protocol/Cargo.lock").read_text().split("[[package]]")
    removed = ("lxst-codec2", "lxst-embedded", "libm", "thiserror", "thiserror-impl")
    lock = [entry for entry in lock if not any(f'name = "{name}"' in entry for name in removed)
            and 'name = "syn"\nversion = "3.0.6"' not in entry]
    pinned = "[[package]]".join(lock).replace('"syn 2.0.118"', '"syn"')
    (protocol / "Cargo.lock").write_text(pinned.replace(' "lxst-codec2",\n', '').replace(' "lxst-embedded",\n', ''))

    bridge = protocol / "src/lib.rs"
    bridge.write_text(bridge.read_text().replace("mod voice;\npub use voice::*;\n", ""))
    memo = protocol / "src/memo.rs"
    framing = memo.read_text().replace("let native = lxst_codec2::Mode::Rate700C;",
                                       "const FRAME_BYTES: usize = 4;\n    const FRAME_SAMPLES: usize = 320;")
    memo.write_text(framing.replace("native.bytes()", "FRAME_BYTES").replace("native.samples()", "FRAME_SAMPLES"))
    return protocol


def build(output: Path, test: bool = False) -> None:
    CACHE.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=CACHE) as directory:
        stage = Path(directory)
        protocol = stage_sources(stage)
        rustc = Path(subprocess.check_output(["rustup", "which", "--toolchain", "esp", "rustc"], text=True).strip())
        cargo = [str(rustc.with_name("cargo"))]
        environment = {**os.environ, "RUSTC": str(rustc)}
        options = ["--locked", "--target-dir", str(CACHE / "target")]
        if test:
            subprocess.run([*cargo, "test", *options, "--lib"], cwd=protocol, env=environment, check=True)
            return
        sysroot = rustc.parent.parent
        flags = [f"--remap-path-prefix={stage}=/ratspeak", f"--remap-path-prefix={sysroot}=/rustc",
                 f"--remap-path-prefix={Path.home()}=/builder"]
        subprocess.run([*cargo, "build", *options, "--profile", "xtensa", "--target", TARGET,
                        "--no-default-features", "--features", "profile-small", "-Zbuild-std=core,alloc"],
                       cwd=protocol, env={**environment, "CARGO_ENCODED_RUSTFLAGS": "\x1f".join(flags)}, check=True)
        built = CACHE / "target" / TARGET / "xtensa/libratspeak_protocol.a"
        shutil.copyfile(built, output)


if __name__ == "__main__":
    import argparse

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--test", action="store_true")
    parser.add_argument("--output", type=Path, default=CACHE / "libratspeak_attaky.a")
    arguments = parser.parse_args()
    build(arguments.output, arguments.test)
