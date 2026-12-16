"""Build and check the standalone Attaky image outside the release matrix."""

from pathlib import Path
import subprocess
import sys

Import("env")

root = Path(env.subst("$PROJECT_DIR"))
sys.path.insert(0, str(root / "tools"))
from check_sdk_backports import verify_sdk_map
from release_catalog import read_partitions

env.Append(CCFLAGS=[f"-ffile-prefix-map={Path.home()}=/builder"],
           LINKFLAGS=["-Wl,-u,dhcps_start,-u,dhcps_stop"], LIBPATH=["$BUILD_DIR"])


def build_protocol(source, target, env):
    subprocess.run([env.subst("$PYTHONEXE"), str(root / "tools/attaky_protocol.py"),
                    "--output", str(target[0].abspath)], check=True)


inputs = [root / "tools/attaky_protocol.py", root / "tools/release_identity.json",
          root / "protocol/Cargo.toml", root / "protocol/Cargo.lock",
          *sorted((root / "protocol/src").rglob("*.rs"))]
archive = env.Command("$BUILD_DIR/libratspeak_attaky.a",
                      [str(path) for path in inputs], build_protocol)
env.Depends("$BUILD_DIR/${PROGNAME}.elf", archive)


def merge_attaky(source, target, env):
    build = Path(env.subst("$BUILD_DIR"))
    firmware = build / "firmware.bin"
    layout = root / env.GetProjectOption("board_build.partitions")
    slot = read_partitions(layout, 16 * 1024 * 1024)["app0"]
    if (slot.kind, slot.subtype) != ("app", "ota_0") or not 0 < firmware.stat().st_size <= slot.size:
        raise ValueError("Invalid Attaky application slot or image size")

    link_map = build / "firmware.map"
    verify_sdk_map(link_map)
    symbols, image = link_map.read_bytes(), firmware.read_bytes()
    for marker in (b"lxst_embedded", b"lxst_codec2", b"rsLXST/", b"rs_handheld_voice_session_init",
                   b"rs_handheld_voice_codec_", b"protocol/prebuilt/"):
        if marker in symbols or marker in image:
            raise ValueError(f"Unexpected voice or prebuilt input: {marker.decode()}")
    if b"libratspeak_attaky.a" not in symbols or b"rs_handheld_rns_init" not in symbols:
        raise ValueError("Missing Attaky messaging archive")
    if str(Path.home()).encode() + b"/" in image:
        raise ValueError("Local home path in Attaky image")

    framework = Path(env.PioPlatform().get_package_dir("framework-arduinoespressif32"))
    subprocess.run([
        env.subst("$PYTHONEXE"), "-m", "esptool", "--chip", "esp32s3", "merge-bin",
        "--flash-mode", "dio", "--flash-size", "16MB",
        "-o", target[0].abspath,
        "0x0", build / "bootloader.bin", "0x8000", build / "partitions.bin",
        "0xe000", framework / "tools/partitions/boot_app0.bin", hex(slot.offset), firmware,
    ], check=True)


# Track the factory image independently so an incremental build also
# regenerates it when an input changes or the previous image is missing.
factory = env.Command(
    "$BUILD_DIR/attaky-standalone-factory.bin",
    ["$BUILD_DIR/firmware.bin", "$BUILD_DIR/bootloader.bin", "$BUILD_DIR/partitions.bin",
     str(root / "tools/attaky_pio.py")],
    merge_attaky,
)
env.Default(factory)
