#!/usr/bin/env python3
"""Scrub embedded Windows user-profile build paths from PE .rdata sections.

Rewrites NUL-bounded ASCII and UTF-16LE path literals in read-only data
sections (.rdata / .rodata) that originate from prebuilt static libraries
(such as vcpkg static .lib archives) into clean relative paths in-place,
preserving start addresses, NUL termination, and file size.

Fails closed if any Windows user-profile path remains anywhere in the binary
after scrubbing. Never prints the developer username.
"""

from __future__ import annotations

import argparse
import re
import struct
import sys
from pathlib import Path

ASCII_PATH_RE = re.compile(
    rb"[A-Za-z]:(?:\\\\|\\|/)[Uu][Ss][Ee][Rr][Ss](?:\\\\|\\|/)[^\x00\"\'\r\n\t<>|*?]{0,512}"
)
UTF16LE_PATH_RE = re.compile(
    rb"[A-Za-z]\x00:\x00(?:\\\x00\\\x00|\\\x00|/\x00)"
    rb"[Uu]\x00[Ss]\x00[Ee]\x00[Rr]\x00[Ss]\x00(?:\\\x00\\\x00|\\\x00|/\x00)"
    rb"(?:[\x20-\x7e]\x00){0,512}"
)

VERIFY_ASCII_RE = re.compile(rb"[a-z]:(?:\\\\|\\|/)users(?:\\\\|\\|/)")
VERIFY_UTF16LE_RE = re.compile(
    rb"[a-z]\x00:\x00(?:\\\x00\\\x00|\\\x00|/\x00)"
    rb"u\x00s\x00e\x00r\x00s\x00(?:\\\x00\\\x00|\\\x00|/\x00)"
)

USER_PREFIX_RE = re.compile(r"^[A-Za-z]:[\\/]{1,2}[Uu][Ss][Ee][Rr][Ss][\\/]{1,2}[^\\/]+[\\/]{1,2}")

ANCHORS = (
    "vcpkg/buildtrees/",
    "vcpkg_installed/",
    "cemu-poyo/",
)


def normalize_build_path(raw: str) -> str:
    """Strip drive + Users/<name>/... prefix down to a deterministic relative path."""
    norm = raw.replace("\\\\", "/").replace("\\", "/")
    lower = norm.lower()
    for anchor in ANCHORS:
        idx = lower.find(anchor)
        if idx != -1:
            return norm[idx:]
    stripped = USER_PREFIX_RE.sub("", norm)
    if stripped and stripped != norm:
        return "build/" + stripped.lstrip("/")
    return "build/unknown"


def compute_pe_checksum(buf: bytes, checksum_offset: int) -> int:
    """Compute standard PE Optional Header checksum (MapFileAndCheckSum)."""
    total = 0
    length = len(buf)
    limit = length - (length & 1)
    for off in range(0, limit, 2):
        if off == checksum_offset or off == checksum_offset + 2:
            continue
        word = buf[off] | (buf[off + 1] << 8)
        total += word
        total = (total & 0xFFFF) + (total >> 16)
    if length & 1:
        total += buf[-1]
        total = (total & 0xFFFF) + (total >> 16)
    total = (total & 0xFFFF) + (total >> 16)
    return (total + length) & 0xFFFFFFFF


def parse_pe_sections(buf: bytes) -> tuple[int, int, list[tuple[str, int, int]]]:
    """Return (checksum_offset, orig_checksum, [(name, raw_off, raw_size), ...])."""
    if len(buf) < 0x40 or buf[:2] != b"MZ":
        raise ValueError("Not a valid MZ/PE executable")
    e_lfanew = struct.unpack_from("<I", buf, 0x3C)[0]
    if e_lfanew + 24 > len(buf) or buf[e_lfanew : e_lfanew + 4] != b"PE\x00\x00":
        raise ValueError("Invalid PE header signature")

    num_sections = struct.unpack_from("<H", buf, e_lfanew + 6)[0]
    opt_hdr_size = struct.unpack_from("<H", buf, e_lfanew + 20)[0]
    opt_off = e_lfanew + 24
    if opt_off + opt_hdr_size > len(buf):
        raise ValueError("Truncated PE optional header")

    magic = struct.unpack_from("<H", buf, opt_off)[0]
    if magic not in (0x10B, 0x20B):
        raise ValueError(f"Unsupported PE optional header magic: 0x{magic:x}")

    checksum_offset = opt_off + 64
    orig_checksum = struct.unpack_from("<I", buf, checksum_offset)[0]

    # Check Authenticode Security Directory (index 4) - refuse to break signatures.
    dd_off = opt_off + (96 if magic == 0x10B else 112)
    num_rva = struct.unpack_from("<I", buf, dd_off - 4)[0]
    if num_rva > 4 and dd_off + 40 <= opt_off + opt_hdr_size:
        sec_rva, sec_sz = struct.unpack_from("<II", buf, dd_off + 4 * 8)
        if sec_rva != 0 or sec_sz != 0:
            raise ValueError("Refusing to modify Authenticode-signed PE binary")

    sec_table = opt_off + opt_hdr_size
    sections: list[tuple[str, int, int]] = []
    for i in range(num_sections):
        so = sec_table + i * 40
        if so + 40 > len(buf):
            raise ValueError("Truncated PE section table")
        name = buf[so : so + 8].rstrip(b"\x00").decode("ascii", errors="ignore")
        raw_size, raw_off = struct.unpack_from("<II", buf, so + 16)
        sections.append((name, raw_off, raw_size))
    return checksum_offset, orig_checksum, sections


def scrub_pe_file(pe_path: Path) -> tuple[int, int]:
    """Scrub .rdata user-profile paths in-place. Returns (ascii_count, utf16_count)."""
    raw = pe_path.read_bytes()
    checksum_offset, orig_checksum, sections = parse_pe_sections(raw)
    buf = bytearray(raw)

    ascii_scrubbed = 0
    utf16_scrubbed = 0

    for name, raw_off, raw_size in sections:
        if name not in (".rdata", ".rodata"):
            continue
        sec_end = min(len(buf), raw_off + raw_size)
        sec_view = bytes(buf[raw_off:sec_end])

        # Scrub NUL-bounded ASCII path literals in-place.
        for m in ASCII_PATH_RE.finditer(sec_view):
            start = raw_off + m.start()
            end = raw_off + m.end()
            if start > raw_off and buf[start - 1] != 0:
                continue
            if end < sec_end and buf[end] != 0:
                continue
            orig_str = m.group(0).decode("ascii", errors="strict")
            repl_bytes = normalize_build_path(orig_str).encode("ascii")
            span = end - start
            if len(repl_bytes) > span:
                repl_bytes = repl_bytes[:span]
            buf[start:end] = repl_bytes + b"\x00" * (span - len(repl_bytes))
            ascii_scrubbed += 1

        # Refresh view and scrub NUL-bounded UTF-16LE path literals in-place.
        sec_view = bytes(buf[raw_off:sec_end])
        for m in UTF16LE_PATH_RE.finditer(sec_view):
            start = raw_off + m.start()
            end = raw_off + m.end()
            if start >= raw_off + 2 and buf[start - 2 : start] != b"\x00\x00":
                continue
            if end + 2 <= sec_end and buf[end : end + 2] != b"\x00\x00":
                continue
            orig_str = m.group(0).decode("utf-16le", errors="strict")
            repl_bytes = normalize_build_path(orig_str).encode("utf-16le")
            span = end - start
            if len(repl_bytes) > span:
                repl_bytes = repl_bytes[: span - (span % 2)]
            buf[start:end] = repl_bytes + b"\x00" * (span - len(repl_bytes))
            utf16_scrubbed += 1

    # Fail-closed full-file verification (covers Debug Directory, .data, .rdata, etc.).
    lowered = bytes(buf).lower()
    rem_ascii = len(VERIFY_ASCII_RE.findall(lowered))
    rem_utf16 = len(VERIFY_UTF16LE_RE.findall(lowered))
    if rem_ascii or rem_utf16:
        raise RuntimeError(
            f"Verification failed: {rem_ascii} ASCII + {rem_utf16} UTF-16LE "
            f"Windows user-profile path leaks remain in {pe_path.name}"
        )

    if ascii_scrubbed or utf16_scrubbed:
        if orig_checksum != 0:
            new_checksum = compute_pe_checksum(bytes(buf), checksum_offset)
            struct.pack_into("<I", buf, checksum_offset, new_checksum)
        pe_path.write_bytes(buf)

    return ascii_scrubbed, utf16_scrubbed


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="Scrub embedded Windows user-profile build paths from PE .rdata."
    )
    parser.add_argument("pe_file", type=Path, help="Path to PE executable to scrub")
    parser.add_argument(
        "--config",
        default="Release",
        help="Build configuration name (only Release/RelWithDebInfo are scrubbed)",
    )
    args = parser.parse_args(argv)

    if args.config.lower() not in ("release", "relwithdebinfo", "minsizerel"):
        return 0

    try:
        ascii_n, utf16_n = scrub_pe_file(args.pe_file)
    except Exception as exc:
        print(f"scrub_pe_build_paths: ERROR: {exc}", file=sys.stderr)
        return 1

    print(
        f"scrub_pe_build_paths: {args.pe_file.name}: "
        f"scrubbed {ascii_n} ASCII + {utf16_n} UTF-16LE .rdata paths (0 remaining)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
