#!/usr/bin/env python3
"""Check source parity between PlatformIO (shared/, gateway/, pole/) and MSCB_Arduino_IDE/.

Usage:
    python scripts/check_dual_tree_parity.py

Exits 0 when every shared/gateway/pole file matches its Arduino IDE mirror aside
from documented intentional differences, and exits 1 on any unexpected diff or
missing mirror file.
"""

from __future__ import annotations

import difflib
import os
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ARDUINO_GW_DIR = ROOT / "MSCB_Arduino_IDE" / "Gateway" / "MSCB_Gateway"
ARDUINO_POLE_DIR = ROOT / "MSCB_Arduino_IDE" / "Pole" / "MSCB_Pole"

KNOWN_INTENTIONAL = {
    "shared/src/secure_mesh.cpp <-> Gateway/MSCB_Gateway/src/secure_mesh.cpp":
        "Arduino copy adds inline AES-GCM software fallback when PSA Crypto / mbedTLS header symbols differ in Arduino-ESP32 builds.",
    "shared/src/secure_mesh.cpp <-> Pole/MSCB_Pole/src/secure_mesh.cpp":
        "Arduino copy matches Gateway Arduino copy with inline AES-GCM software fallback for Arduino-ESP32 compatibility.",
    "gateway/include/app_config.h <-> Gateway/MSCB_Gateway/src/app_config.h":
        "Arduino copy checks __has_include(\"../secrets.h\") at sketch root before \"secrets.h\".",
    "gateway/src/main.cpp <-> Gateway/MSCB_Gateway/MSCB_Gateway.ino":
        "Arduino .ino includes \"src/gateway_app.h\" instead of \"gateway_app.h\".",
    "pole/src/main.cpp <-> Pole/MSCB_Pole/MSCB_Pole.ino":
        "Arduino .ino includes \"src/*.h\" relative paths for sketch subdirectory layout.",
    "gateway/include/secrets.h.example <-> Gateway/MSCB_Gateway/secrets.h.example":
        "Sketch-root placement for Arduino IDE convenience.",
    "pole/include/pole_secrets.h.example <-> Pole/MSCB_Pole/pole_secrets.h.example":
        "Sketch-root placement for Arduino IDE convenience.",
}


def read_norm(path: Path) -> list[str]:
    text = path.read_text(encoding="utf-8", errors="replace")
    return [line.rstrip("\r") for line in text.splitlines()]


def normalize_pole_ino(lines: list[str]) -> list[str]:
    return [
        line.replace('#include "src/', '#include "')
        for line in lines
    ]


def normalize_gw_ino(lines: list[str]) -> list[str]:
    return [
        line.replace('#include "src/', '#include "')
        for line in lines
    ]


def main() -> int:
    unexpected_diffs: list[str] = []
    missing_mirrors: list[str] = []
    known_found: list[tuple[str, int, str]] = []
    exact_matches = 0

    pairs: list[tuple[Path, Path, str]] = []

    for sub in ("include", "src"):
        for src in sorted((ROOT / "shared" / sub).glob("*")):
            if not src.is_file():
                continue
            for label, dst_dir in (
                ("Gateway/MSCB_Gateway/src", ARDUINO_GW_DIR / "src"),
                ("Pole/MSCB_Pole/src", ARDUINO_POLE_DIR / "src"),
            ):
                pairs.append((src, dst_dir / src.name, f"shared/{sub}/{src.name} <-> {label}/{src.name}"))

    for sub in ("include", "src"):
        for src in sorted((ROOT / "gateway" / sub).glob("*")):
            if not src.is_file():
                continue
            if src.name == "main.cpp":
                dst = ARDUINO_GW_DIR / "MSCB_Gateway.ino"
                tag = "gateway/src/main.cpp <-> Gateway/MSCB_Gateway/MSCB_Gateway.ino"
            elif src.name in ("secrets.h.example", "secrets.h"):
                if src.name == "secrets.h" and not (ARDUINO_GW_DIR / "secrets.h").is_file() and (ARDUINO_GW_DIR / "src" / "secrets.h").is_file():
                    dst = ARDUINO_GW_DIR / "src" / "secrets.h"
                    tag = "gateway/include/secrets.h <-> Gateway/MSCB_Gateway/src/secrets.h"
                else:
                    dst = ARDUINO_GW_DIR / src.name
                    tag = f"gateway/include/{src.name} <-> Gateway/MSCB_Gateway/{src.name}"
            else:
                dst = ARDUINO_GW_DIR / "src" / src.name
                tag = f"gateway/{sub}/{src.name} <-> Gateway/MSCB_Gateway/src/{src.name}"
            pairs.append((src, dst, tag))

    for sub in ("include", "src"):
        for src in sorted((ROOT / "pole" / sub).glob("*")):
            if not src.is_file():
                continue
            if src.name == "main.cpp":
                dst = ARDUINO_POLE_DIR / "MSCB_Pole.ino"
                tag = "pole/src/main.cpp <-> Pole/MSCB_Pole/MSCB_Pole.ino"
            elif src.name in ("pole_secrets.h.example", "pole_secrets.h"):
                if src.name == "pole_secrets.h" and not (ARDUINO_POLE_DIR / "pole_secrets.h").is_file() and (ARDUINO_POLE_DIR / "src" / "pole_secrets.h").is_file():
                    dst = ARDUINO_POLE_DIR / "src" / "pole_secrets.h"
                    tag = "pole/include/pole_secrets.h <-> Pole/MSCB_Pole/src/pole_secrets.h"
                else:
                    dst = ARDUINO_POLE_DIR / src.name
                    tag = f"pole/include/{src.name} <-> Pole/MSCB_Pole/{src.name}"
            else:
                dst = ARDUINO_POLE_DIR / "src" / src.name
                tag = f"pole/{sub}/{src.name} <-> Pole/MSCB_Pole/src/{src.name}"
            pairs.append((src, dst, tag))

    for src, dst, tag in pairs:
        if not dst.is_file():
            missing_mirrors.append(f"MISSING mirror: {tag}")
            continue
        a = read_norm(src)
        b = read_norm(dst)
        if a == b:
            exact_matches += 1
            continue

        # Also validate normalized equivalence for known .ino include path diffs
        if tag.endswith("MSCB_Pole.ino") and normalize_pole_ino(b) == a:
            known_found.append((tag, 4, KNOWN_INTENTIONAL[tag] + " [normalized exact match]"))
            continue
        if tag.endswith("MSCB_Gateway.ino") and normalize_gw_ino(b) == a:
            known_found.append((tag, 1, KNOWN_INTENTIONAL[tag] + " [normalized exact match]"))
            continue

        if tag in KNOWN_INTENTIONAL:
            diff_lines = sum(
                1 for ln in difflib.unified_diff(a, b, lineterm="")
                if (ln.startswith("+") or ln.startswith("-"))
                and not ln.startswith("+++") and not ln.startswith("---")
            )
            known_found.append((tag, diff_lines, KNOWN_INTENTIONAL[tag]))
        elif src.name in ("secrets.h", "pole_secrets.h"):
            unexpected_diffs.append(
                f"UNEXPECTED DIFF: {tag}\n  (content redacted: keep secret header copies identical)"
            )
        else:
            diff = "\n".join(difflib.unified_diff(
                a, b,
                fromfile=str(src.relative_to(ROOT)),
                tofile=str(dst.relative_to(ROOT)),
                lineterm="",
                n=2,
            ))
            unexpected_diffs.append(f"UNEXPECTED DIFF: {tag}\n{diff}")

    # Verify Gateway and Pole Arduino copies of secure_mesh.cpp stay identical to each other
    gw_sec = ARDUINO_GW_DIR / "src" / "secure_mesh.cpp"
    pole_sec = ARDUINO_POLE_DIR / "src" / "secure_mesh.cpp"
    if gw_sec.is_file() and pole_sec.is_file() and read_norm(gw_sec) != read_norm(pole_sec):
        unexpected_diffs.append(
            "UNEXPECTED DIFF: Gateway/MSCB_Gateway/src/secure_mesh.cpp <-> Pole/MSCB_Pole/src/secure_mesh.cpp"
        )

    print(f"Dual-tree parity check: {len(pairs)} file pairs inspected")
    print(f"  Exact matches      : {exact_matches}")
    print(f"  Known intentional  : {len(known_found)}")
    for tag, diff_cnt, reason in known_found:
        print(f"    - {tag} ({diff_cnt} +/- lines): {reason}")

    if missing_mirrors:
        print(f"  Missing mirrors    : {len(missing_mirrors)}")
        for msg in missing_mirrors:
            print(f"    ! {msg}")

    if unexpected_diffs:
        print(f"  Unexpected diffs   : {len(unexpected_diffs)}")
        for block in unexpected_diffs:
            print(block)

    return 1 if (missing_mirrors or unexpected_diffs) else 0


if __name__ == "__main__":
    sys.exit(main())
