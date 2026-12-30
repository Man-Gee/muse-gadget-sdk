#!/usr/bin/env python3
"""Automated host verification suite for ZecTrix NOTE4 v5 upgrade."""
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ESP32_DIR = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ESP32_DIR / "tests"))
os.environ.setdefault("CJSON_SOURCE_DIR", str(ESP32_DIR / "tests" / "link_fakes"))

import test_link_device_description as tdd


def main() -> None:
    print("== [1/3] Checking embedded device.guide policy & CMake 4 KB cap ==")
    guide_text = (ESP32_DIR / "devices/guides/zectrix-note4.md").read_text()
    problems = tdd.policy_problems(guide_text)
    assert not problems, f"Guide policy problems: {problems}"
    with tempfile.TemporaryDirectory() as td:
        ran = tdd.assemble_guide(Path(td) / "guide.md", "devices/guides/zectrix-note4.md")
        assert ran.returncode == 0, ran.stderr
    print(f"   PASS: devices/guides/zectrix-note4.md ({len(guide_text.encode())} B <= 2048 B)")

    print("== [2/3] Checking NOTE4 link.register < 8,192 B budget & 36 commands ==")
    tc = tdd.DeviceDescriptionTest()
    note4_defines = [
        "-DCONFIG_MUSE_BOARD_ZECTRIX_NOTE4=1",
        "-DCONFIG_HOMEHUB_TUNNEL=1",
        "-DCONFIG_HOMEHUB_NET_FORWARD=1",
        "-DCONFIG_HOMEHUB_DISPLAY_COMMANDS=1",
        "-DCONFIG_HOMEHUB_LED_BACKEND_MUSE=1",
        "-DCONFIG_MUSE_SESSION_IMAGE=1",
        "-DCONFIG_MUSE_SOUND_PLAY=1",
        "-DSIMG_COMMAND_TIMEOUT_MS=60000",
        "-Dled_status_display_round()=false",
        '-DCONFIG_MUSE_DEVICE_MODEL_ID="muse-gadget-zectrix-note4"',
        '-DCONFIG_MUSE_DEVICE_MODEL_NAME="ZecTrix NOTE4"',
    ]
    lines = tc.registrations(
        note4_defines,
        node_id="gadget-3ff5d0-0123456789abcdef",
        display_name="MuseGadget-3FF5D0",
        ssid='\\"' * 32,
        limit=8192,
    )
    reg = lines[1]
    parsed = json.loads(reg)
    cmds = parsed["params"]["commands_v2"]
    assert len(reg) + 5 <= 8192, f"link.register overflow: {len(reg)}"
    assert "boot" in parsed["params"], "boot metadata stripped from link.register"
    assert len(cmds) == 36, f"expected 36 commands, got {len(cmds)}"
    print(f"   PASS: {len(cmds)} commands, {len(reg)} / 8192 bytes (headroom {8192 - len(reg)} B, boot included)")

    print("== [3/3] Compiling & running end-to-end C++ NOTE4 v5 firmware test suite ==")
    with tempfile.TemporaryDirectory() as bd:
        bdir = Path(bd)
        fs_files = bdir / "fs_files"
        fs_ext = bdir / "fs_ext"
        inc = [
            f"-I{ESP32_DIR / 'tools/muse/note4_host_fakes'}",
            f"-I{ESP32_DIR / 'tests/link_fakes'}",
            f"-I{ESP32_DIR / 'components/muse'}",
            f"-I{ESP32_DIR / 'components/muse/boards/note4'}",
        ]
        objs = []
        c_srcs = [
            ("tests/link_fakes/cJSON.c", ["-Wno-unused-parameter"]),
            ("components/muse/boards/note4/note4_canvas_rot.c", ["-DNOTE4_HOST_TEST", "-DNOTE4_LVGL_FONT_SHIM"]),
            ("components/muse/boards/note4/note4_ui_fonts.c", []),
            ("components/muse/boards/note4/note4_cjk_font.c", []),
        ]
        for rel, extra in c_srcs:
            obj = bdir / (Path(rel).stem + ".o")
            subprocess.run(["gcc", "-std=gnu17", "-Os", "-Wall", "-Wextra", "-Werror", *extra, *inc,
                            "-c", str(ESP32_DIR / rel), "-o", str(obj)], check=True)
            objs.append(str(obj))

        cpp_defs = [
            "-D_Static_assert=static_assert",
            "-DNOTE4_HOST_TEST",
            f'-DNOTE4_FILES_ROOT="{fs_files}"',
            f'-DNOTE4_BOOKS_EXT_ROOT="{fs_ext}"',
        ]
        cpp_srcs = [
            "components/muse/boards/note4/note4_store.cpp",
            "components/muse/boards/note4/note4_epub.cpp",
            "components/muse/boards/note4/note4_text_layout.cpp",
            "components/muse/boards/note4/note4_companion.cpp",
            "components/muse/boards/note4/note4_commands.cpp",
        ]
        for rel in cpp_srcs:
            obj = bdir / (Path(rel).stem + ".o")
            subprocess.run(["g++", "-std=gnu++23", "-Os", "-Wall", "-Wextra", "-Werror",
                            "-Wno-error=maybe-uninitialized", *cpp_defs, *inc,
                            "-c", str(ESP32_DIR / rel), "-o", str(obj)], check=True)
            objs.append(str(obj))

        exe = bdir / "test_note4_v5"
        subprocess.run(["g++", "-std=gnu++23", "-Os", "-Wall", "-Wextra", "-Werror", *cpp_defs, *inc,
                        str(ESP32_DIR / "tools/muse/test_note4_v5.cpp"), *objs, "-lz", "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
