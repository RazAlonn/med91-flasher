"""Verify PE32+ (x64) machine header, static linking, data/*.json staging, and string hygiene."""

from __future__ import annotations

import argparse
import json
import os
import struct
import sys
from pathlib import Path

IMAGE_FILE_MACHINE_AMD64 = 0x8664
REQUIRED_DATA_FILES = (
    "ecu_map.json",
    "measuring_axx.json",
    "measuring_cdl.json",
    "fault_codes.json",
)


def parse_pe(data: bytes) -> tuple[int, list[str]]:
    if len(data) < 0x40 or data[:2] != b"MZ":
        raise ValueError("Not a valid MZ executable")
    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    if e_lfanew + 24 > len(data) or data[e_lfanew : e_lfanew + 4] != b"PE\x00\x00":
        raise ValueError("Missing PE signature")

    coff_off = e_lfanew + 4
    machine, num_sections, _, _, _, opt_size, _ = struct.unpack_from("<HHIIIHH", data, coff_off)

    opt_off = coff_off + 20
    opt_magic = struct.unpack_from("<H", data, opt_off)[0]
    if opt_magic == 0x20B:  # PE32+
        num_rvas_off = opt_off + 108
        imp_dir_off = opt_off + 120
    elif opt_magic == 0x10B:  # PE32
        num_rvas_off = opt_off + 92
        imp_dir_off = opt_off + 104
    else:
        return machine, []

    num_rvas = struct.unpack_from("<I", data, num_rvas_off)[0]
    imports: list[str] = []
    if num_rvas >= 2:
        imp_rva, _imp_size = struct.unpack_from("<II", data, imp_dir_off)
        if imp_rva != 0:
            sections = []
            sec_off = opt_off + opt_size
            for i in range(num_sections):
                base = sec_off + i * 40
                vsize, vaddr, raw_size, raw_ptr = struct.unpack_from("<IIII", data, base + 8)
                sections.append((vaddr, max(vsize, raw_size), raw_ptr))

            def rva_to_off(rva: int) -> int | None:
                for vaddr, span, raw_ptr in sections:
                    if vaddr <= rva < vaddr + span:
                        return raw_ptr + (rva - vaddr)
                return None

            desc_off = rva_to_off(imp_rva)
            if desc_off is not None:
                while desc_off + 20 <= len(data):
                    ilt, ts, fwd, name_rva, iat = struct.unpack_from("<IIIII", data, desc_off)
                    if ilt == 0 and ts == 0 and fwd == 0 and name_rva == 0 and iat == 0:
                        break
                    name_off = rva_to_off(name_rva)
                    if name_off is not None:
                        end = data.find(b"\x00", name_off)
                        if end != -1:
                            imports.append(data[name_off:end].decode("ascii", errors="replace"))
                    desc_off += 20

    return machine, imports


def check_no_local_paths(data: bytes, repo_root: Path) -> list[str]:
    lower_ascii = data.lower()
    lower_utf16 = data.decode("utf-16le", errors="ignore").lower()

    needles = [
        "c:\\users\\",
        "c:/users/",
        repo_root.name.lower(),
        str(repo_root).lower(),
        str(repo_root).replace("\\", "/").lower(),
    ]
    username = os.environ.get("USERNAME", "").strip().lower()
    if len(username) >= 3:
        needles.append(f"\\{username}\\")
        needles.append(f"/{username}/")

    hits = []
    for needle in dict.fromkeys(needles):
        if needle.encode("ascii", errors="ignore") in lower_ascii or needle in lower_utf16:
            hits.append(needle)
    return hits


def check_release_data(exe_path: Path) -> None:
    data_dir = exe_path.parent / "data"
    for fname in REQUIRED_DATA_FILES:
        fpath = data_dir / fname
        if not fpath.is_file():
            raise ValueError(f"Missing staged data file: {fpath}")
        parsed = json.loads(fpath.read_text(encoding="utf-8"))
        if not parsed:
            raise ValueError(f"Staged data file is empty: {fpath}")


def _make_same_length_dot_prefix(span: int) -> bytes:
    """Build a relative '.' path of exact byte length `span` with zero embedded NULs.

    MSVC /O2 constant-folds strlen(qt_configure_prefix_path_str + 12) inside static QtCore.lib.
    Replacing the prefix with '.' + NUL padding makes Qt construct a QString with embedded '\\0'
    characters, which triggers qWarning("Broken filename passed to function") inside
    QLoggingRegistry::initializeRules() and self-deadlocks QLoggingRegistry's non-recursive mutex
    before QApplication finishes initializing.
    """
    if span <= 1:
        return b"." * span
    return (b"./" * (span // 2)) + (b"." if (span % 2) else b"")


def scrub_qt_prefix(exe_path: Path) -> bool:
    """Relocate Qt's built-in qt_prfxpath=<build_dir> slot to an equal-length relative '.' path."""
    data = bytearray(exe_path.read_bytes())
    marker = b"qt_prfxpath="
    idx = data.find(marker)
    if idx == -1:
        return False
    val_start = idx + len(marker)
    val_end = data.find(b"\x00", val_start)
    if val_end == -1 or val_end == val_start:
        return False
    span = val_end - val_start
    replacement = _make_same_length_dot_prefix(span)
    if data[val_start:val_end] == replacement:
        return False
    data[val_start:val_end] = replacement
    exe_path.write_bytes(bytes(data))
    return True


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("--pe-only", action="store_true", help="Only verify PE x64 machine type")
    parser.add_argument(
        "--scrub-qt-prefix",
        action="store_true",
        help="Relocate qt_prfxpath=<dir> slot to '.' in-place and exit",
    )
    parser.add_argument("--repo-root", type=Path, default=Path(__file__).resolve().parent.parent)
    args = parser.parse_args()

    if not args.exe.is_file():
        print(f"ERROR: binary not found: {args.exe}", file=sys.stderr)
        return 1

    if args.scrub_qt_prefix:
        changed = scrub_qt_prefix(args.exe)
        print(f"qt_prfxpath scrub ({args.exe.name}): {'relocated to .' if changed else 'already clean'}")
        return 0

    raw = args.exe.read_bytes()
    machine, imports = parse_pe(raw)
    if machine != IMAGE_FILE_MACHINE_AMD64:
        print(
            f"ERROR: {args.exe.name} PE machine is 0x{machine:04X}, expected 0x8664 (IMAGE_FILE_MACHINE_AMD64)",
            file=sys.stderr,
        )
        return 1

    if args.pe_only:
        print(f"OK: {args.exe.name} is PE32+ x64 (0x8664)")
        return 0

    # Release checks: no loose Qt/CRT/WinUSB DLL imports, no local paths, staged data/*.json.
    forbidden_prefixes = ("qt5", "qt6", "vcruntime", "msvcp", "ucrtbase", "api-ms-win-crt", "winusb")
    bad_imports = [
        dll for dll in imports if dll.lower().startswith(forbidden_prefixes)
    ]
    if bad_imports:
        print(f"ERROR: {args.exe.name} dynamically imports forbidden DLLs: {bad_imports}", file=sys.stderr)
        return 1

    loose_dlls = sorted(p.name for p in args.exe.parent.glob("*.dll"))
    if loose_dlls:
        print(f"ERROR: loose DLLs found beside {args.exe.name}: {loose_dlls}", file=sys.stderr)
        return 1

    hits = check_no_local_paths(raw, args.repo_root)
    if hits:
        print(f"ERROR: local path / username strings found in {args.exe.name}: {hits}", file=sys.stderr)
        return 1

    if b"qt_prfxpath=.\x00\x00" in raw:
        print(
            f"ERROR: {args.exe.name} has NUL-padded qt_prfxpath=. which deadlocks static QtCore at startup",
            file=sys.stderr,
        )
        return 1

    check_release_data(args.exe)

    print(
        f"OK: {args.exe.name} ({len(raw):,} bytes): PE32+ x64, static Qt/CRT "
        f"({len(imports)} OS DLL imports), no local paths, 4 data/*.json staged"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
