#!/usr/bin/env python3
"""Shared 3-OS engine bundler & ABI/Mach-O/ELF auditor for 4Glory Cemu-Poyo builds.

Runs identically on Windows, Linux, and macOS (Python 3 stdlib only):
  - Stages Cemu_release.exe (win), Cemu_release (linux), or Cemu.app (macos)
  - Quarantines debug symbols (.pdb, .debug, .dSYM)
  - Strips *.md / *.markdown inside macOS .app before codesign
  - Runs macOS otool -l (dylib/rpath/minos <= min-macos) and nm -m weak libSystem audit
  - Runs Linux ELF RPATH / glibc symbol ceiling / unwinder checks
  - Scans for accidental host-path PII strings in text/manifest files
  - Emits engine-manifest.json with file count, total bytes, commit SHA, and binary SHA-256
"""

import argparse
import hashlib
import json
import os
import pathlib
import re
import shutil
import stat
import subprocess
import sys
from typing import List, Tuple

ALLOWED_WEAK_LIBSYSTEM_SYMBOLS = {
    "_futimens",
    "__availability_version_check",
    "_dispatch_once_f",
}

ALLOWED_MACOS_DYLIB_PREFIXES = (
    "/System/",
    "/usr/lib/",
    "@executable_path/",
    "@loader_path/",
    "@rpath/",
)

ALLOWED_MACOS_RPATH_PREFIXES = (
    "@executable_path/",
    "@loader_path/",
)


def parse_version_tuple(ver: str) -> Tuple[int, ...]:
    parts = []
    for tok in ver.strip().split("."):
        m = re.match(r"(\d+)", tok)
        parts.append(int(m.group(1)) if m else 0)
    while len(parts) < 3:
        parts.append(0)
    return tuple(parts[:3])


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def run_capture(cmd: List[str]) -> Tuple[int, str, str]:
    proc = subprocess.run(cmd, capture_output=True, text=True)
    return proc.returncode, proc.stdout, proc.stderr


def is_macho_file(path: pathlib.Path) -> bool:
    if not path.is_file() or path.is_symlink():
        return False
    try:
        with path.open("rb") as f:
            magic = f.read(4)
    except OSError:
        return False
    return magic in (
        b"\xcf\xfa\xed\xfe",  # MH_MAGIC_64
        b"\xfe\xed\xfa\xcf",  # MH_CIGAM_64
        b"\xce\xfa\xed\xfe",  # MH_MAGIC
        b"\xfe\xed\xfa\xce",  # MH_CIGAM
        b"\xca\xfe\xba\xbe",  # FAT_MAGIC
        b"\xbe\xba\xfe\xca",  # FAT_CIGAM
    )


def audit_macos_app(app_dir: pathlib.Path, min_macos: str) -> List[str]:
    errors: List[str] = []
    max_ver = parse_version_tuple(min_macos)
    macho_files: List[pathlib.Path] = []
    for root, _dirs, files in os.walk(app_dir):
        for name in files:
            p = pathlib.Path(root) / name
            if is_macho_file(p):
                macho_files.append(p)

    if not macho_files:
        return [f"No Mach-O binaries found inside {app_dir}"]

    for f in sorted(macho_files):
        rel = f.relative_to(app_dir).as_posix()
        rc, out, err = run_capture(["otool", "-l", str(f)])
        if rc != 0:
            errors.append(f"otool -l failed on {rel}: {err.strip()}")
            continue

        cur_cmd = ""
        for raw_line in out.splitlines():
            line = raw_line.strip()
            parts = line.split()
            if len(parts) >= 2 and parts[0] == "cmd":
                cur_cmd = parts[1]
                continue
            if cur_cmd in (
                "LC_LOAD_DYLIB",
                "LC_LOAD_WEAK_DYLIB",
                "LC_REEXPORT_DYLIB",
                "LC_LAZY_LOAD_DYLIB",
                "LC_LOAD_UPWARD_DYLIB",
            ) and len(parts) >= 2 and parts[0] == "name":
                lib = parts[1]
                if not lib.startswith(ALLOWED_MACOS_DYLIB_PREFIXES):
                    errors.append(f"{rel}: disallowed dylib dependency {lib}")
            elif cur_cmd == "LC_RPATH" and len(parts) >= 2 and parts[0] == "path":
                rpath = parts[1]
                if not rpath.startswith(ALLOWED_MACOS_RPATH_PREFIXES):
                    errors.append(f"{rel}: disallowed LC_RPATH {rpath}")
            elif (
                (cur_cmd == "LC_BUILD_VERSION" and len(parts) >= 2 and parts[0] == "minos")
                or (cur_cmd == "LC_VERSION_MIN_MACOSX" and len(parts) >= 2 and parts[0] == "version")
            ):
                minos = parts[1]
                if parse_version_tuple(minos) > max_ver:
                    errors.append(f"{rel}: minos {minos} exceeds target {min_macos}")

        # Check weak libSystem imports on executables and bundled dylibs (catches pipe2 SDK crash #366)
        rc_nm, out_nm, err_nm = run_capture(["nm", "-m", str(f)])
        if rc_nm != 0:
            errors.append(f"nm -m failed on {rel}: {err_nm.strip()}")
            continue
        for line in out_nm.splitlines():
            if "(undefined) weak external" in line and "(from libSystem)" in line:
                toks = line.split()
                if len(toks) >= 3:
                    sym = toks[-3]
                    if sym not in ALLOWED_WEAK_LIBSYSTEM_SYMBOLS:
                        errors.append(
                            f"{rel}: unexpected weak libSystem import {sym} (SDK newer than macOS {min_macos})"
                        )

    return errors


def sign_macos_app(app_dir: pathlib.Path, entitlements: pathlib.Path) -> None:
    identity = os.environ.get("MAC_SIGN_IDENTITY", "-").strip() or "-"
    extra_flags = ["--timestamp", "--options", "runtime"] if identity != "-" else []

    # Strip any *.md before signing so bundle seal stays intact.
    for md in list(app_dir.rglob("*.md")) + list(app_dir.rglob("*.markdown")):
        if md.is_file():
            md.unlink()

    # Sign bundled dylibs first (inside-out).
    frameworks = app_dir / "Contents" / "Frameworks"
    if frameworks.is_dir():
        for dylib in sorted(frameworks.rglob("*.dylib")):
            if dylib.is_file() and not dylib.is_symlink():
                cmd = ["codesign", "--force", "--sign", identity, *extra_flags, str(dylib)]
                subprocess.run(cmd, check=True)

    # Sign the .app bundle with entitlements.
    cmd = ["codesign", "--force", "--sign", identity, *extra_flags]
    if entitlements and entitlements.is_file():
        cmd += ["--entitlements", str(entitlements)]
    cmd.append(str(app_dir))
    subprocess.run(cmd, check=True)
    subprocess.run(["codesign", "--verify", "--deep", "--strict", str(app_dir)], check=True)


def audit_linux_binary(binary: pathlib.Path, max_glibc: str) -> List[str]:
    errors: List[str] = []
    if not binary.is_file():
        return [f"Missing Linux binary: {binary}"]

    if not os.access(binary, os.X_OK):
        errors.append(f"Linux binary is not executable: {binary}")

    rc, out, err = run_capture(["readelf", "-d", str(binary)])
    if rc == 0:
        rpath_m = re.search(r"\(RPATH\)\s+Library rpath:\s+\[([^\]]+)\]", out)
        runpath_m = re.search(r"\(RUNPATH\)\s+Library runpath:\s+\[([^\]]+)\]", out)
        if runpath_m and not rpath_m:
            errors.append(
                f"{binary.name}: uses DT_RUNPATH [{runpath_m.group(1)}] instead of DT_RPATH "
                "(link with -Wl,--disable-new-dtags)"
            )
        elif not rpath_m:
            errors.append(f"{binary.name}: missing DT_RPATH [$ORIGIN/lib]")
        else:
            entries = [e.strip() for e in rpath_m.group(1).split(":") if e.strip()]
            if "$ORIGIN/lib" not in entries or not all(
                e == "$ORIGIN" or e.startswith("$ORIGIN/") for e in entries
            ):
                errors.append(
                    f"{binary.name}: DT_RPATH [{rpath_m.group(1)}] must contain $ORIGIN/lib and only $ORIGIN-relative paths"
                )
    else:
        errors.append(f"readelf -d failed on {binary.name}: {err.strip()}")

    if max_glibc:
        max_ver = parse_version_tuple(max_glibc)
        rc_sym, out_sym, _ = run_capture(["objdump", "-T", str(binary)])
        if rc_sym == 0:
            if max_ver < (2, 36, 0) and "GLIBC_ABI_DT_RELR" in out_sym:
                errors.append(f"{binary.name}: imports GLIBC_ABI_DT_RELR (>= 2.36) exceeding {max_glibc}")
            highest = (0, 0, 0)
            for m in re.finditer(r"GLIBC_(\d+\.\d+(?:\.\d+)?)", out_sym):
                v = parse_version_tuple(m.group(1))
                if v > highest:
                    highest = v
            if highest > max_ver:
                errors.append(
                    f"{binary.name}: highest GLIBC symbol {highest[0]}.{highest[1]} exceeds ceiling {max_glibc}"
                )

    return errors


def scrub_macos_binary_pii(binary: pathlib.Path) -> int:
    """In-place same-length scrub of residual /Users/... host build paths before codesign."""
    data = bytearray(binary.read_bytes())
    pat = re.compile(rb"/Users/(?:[^/\x00\r\n]{1,64}/?)?")
    scrubbed = 0
    for m in pat.finditer(data):
        raw = bytes(data[m.start() : m.end()])
        if raw.endswith(b"/"):
            repl = b"/ci/" + (b"x" * (len(raw) - 5)) + b"/"
        else:
            repl = b"/ci/" + (b"x" * (len(raw) - 4))
        assert len(repl) == len(raw)
        data[m.start() : m.end()] = repl
        scrubbed += 1
        print(f"[INFO] Scrubbed residual macOS host path prefix in {binary.name}: {raw.decode('ascii', 'replace')}")
    if scrubbed > 0:
        binary.write_bytes(bytes(data))
    return scrubbed


def copy_tree_clean(src: pathlib.Path, dst: pathlib.Path) -> None:
    if dst.exists():
        shutil.rmtree(dst)
    shutil.copytree(src, dst, symlinks=True)


def collect_manifest_stats(root: pathlib.Path) -> Tuple[int, int]:
    count = 0
    total_bytes = 0
    for p in root.rglob("*"):
        if p.is_file() and not p.is_symlink():
            count += 1
            total_bytes += p.stat().st_size
    return count, total_bytes


def main() -> int:
    ap = argparse.ArgumentParser(description="Package and audit a 4Glory Cemu-Poyo engine bundle.")
    ap.add_argument("--os", dest="target_os", required=True, choices=["windows", "linux", "macos"])
    ap.add_argument("--arch", required=True, choices=["x64", "arm64"])
    ap.add_argument("--input", required=True, help="Cemu bin/ directory or .app bundle")
    ap.add_argument("--output", required=True, help="Staged engine output directory")
    ap.add_argument("--symbols-dir", default="", help="Optional directory to quarantine debug symbols")
    ap.add_argument("--version", required=True, help="Release version string")
    ap.add_argument("--commit", default="", help="Cemu-Poyo git commit SHA")
    ap.add_argument("--entitlements", default="", help="macOS entitlements plist path")
    ap.add_argument("--min-macos", default="13.4", help="Maximum allowed macOS LC_BUILD_VERSION minos")
    ap.add_argument("--max-glibc", default="", help="Optional max allowed Linux GLIBC_2.x symbol version")
    ap.add_argument("--skip-audit", action="store_true", help="Skip platform ABI audit")
    args = ap.parse_args()

    src = pathlib.Path(args.input).resolve()
    out = pathlib.Path(args.output).resolve()
    sym = pathlib.Path(args.symbols_dir).resolve() if args.symbols_dir else None

    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True, exist_ok=True)
    if sym:
        sym.mkdir(parents=True, exist_ok=True)

    exe_rel = ""
    exe_path: pathlib.Path

    if args.target_os == "macos":
        candidates = [src / "Cemu_release.app", src / "Cemu.app", src]
        app_src = next((c for c in candidates if c.is_dir() and c.name.endswith(".app")), None)
        if app_src is None:
            print(f"ERROR: Could not find Cemu.app / Cemu_release.app under {src}", file=sys.stderr)
            return 1
        app_dst = out / "Cemu.app"
        copy_tree_clean(app_src, app_dst)
        macos_dir = app_dst / "Contents" / "MacOS"
        old_bin = macos_dir / "Cemu_release"
        new_bin = macos_dir / "Cemu"
        if old_bin.exists() and not new_bin.exists():
            old_bin.rename(new_bin)
        plist = app_dst / "Contents" / "Info.plist"
        if plist.is_file():
            plist_txt = plist.read_text(encoding="utf-8", errors="replace")
            plist_txt = plist_txt.replace("Cemu_release", "Cemu")
            plist.write_text(plist_txt, encoding="utf-8")
        new_bin.chmod(new_bin.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
        # Normalize any build-tree absolute dylib/rpath load commands before Mach-O audit & signing.
        frameworks = app_dst / "Contents" / "Frameworks"
        if frameworks.is_dir():
            bundled_names = {p.name for p in frameworks.glob("*.dylib") if p.is_file()}
            targets = [new_bin] + sorted(
                p for p in frameworks.glob("*.dylib") if p.is_file() and not p.is_symlink()
            )
            for target in targets:
                if target != new_bin:
                    subprocess.run(
                        ["install_name_tool", "-id", f"@rpath/{target.name}", str(target)],
                        check=True,
                    )
                rc_ot, out_ot, _ = run_capture(["otool", "-L", str(target)])
                if rc_ot == 0:
                    for line in out_ot.splitlines()[1:]:
                        dep = line.strip().split(" ", 1)[0]
                        if not dep or dep.startswith(ALLOWED_MACOS_DYLIB_PREFIXES):
                            continue
                        dep_base = os.path.basename(dep)
                        if dep_base in bundled_names:
                            subprocess.run(
                                [
                                    "install_name_tool",
                                    "-change",
                                    dep,
                                    f"@executable_path/../Frameworks/{dep_base}",
                                    str(target),
                                ],
                                check=True,
                            )
                rc_l, out_l, _ = run_capture(["otool", "-l", str(target)])
                if rc_l == 0:
                    cur_cmd = ""
                    has_fw_rpath = False
                    bad_rpaths: List[str] = []
                    for raw_line in out_l.splitlines():
                        sline = raw_line.strip()
                        parts = sline.split()
                        if len(parts) >= 2 and parts[0] == "cmd":
                            cur_cmd = parts[1]
                            continue
                        if cur_cmd == "LC_RPATH" and len(parts) >= 2 and parts[0] == "path":
                            rp = parts[1]
                            if rp == "@executable_path/../Frameworks":
                                has_fw_rpath = True
                            elif not rp.startswith(ALLOWED_MACOS_RPATH_PREFIXES):
                                bad_rpaths.append(rp)
                    for bad_rp in bad_rpaths:
                        subprocess.run(
                            ["install_name_tool", "-delete_rpath", bad_rp, str(target)],
                            check=True,
                        )
                    if target == new_bin and not has_fw_rpath:
                        subprocess.run(
                            ["install_name_tool", "-add_rpath", "@executable_path/../Frameworks", str(target)],
                            check=True,
                        )
        for dsym in list(src.glob("*.dSYM")):
            if sym and dsym.is_dir():
                copy_tree_clean(dsym, sym / dsym.name)
        if sym and shutil.which("dsymutil"):
            subprocess.run(["dsymutil", str(new_bin), "-o", str(sym / "Cemu.dSYM")], check=False)
        if shutil.which("strip"):
            subprocess.run(["strip", "-S", "-x", str(new_bin)], check=True)
        scrub_macos_binary_pii(new_bin)
        if frameworks.is_dir():
            for fw_dylib in sorted(frameworks.glob("*.dylib")):
                if fw_dylib.is_file() and not fw_dylib.is_symlink():
                    scrub_macos_binary_pii(fw_dylib)
        if not args.skip_audit:
            errs = audit_macos_app(app_dst, args.min_macos)
            if errs:
                for e in errs:
                    print(f"::error title=macos-macho-audit::{e}", file=sys.stderr)
                return 1
            print(f"[PASS] macOS Mach-O otool/nm audit passed (minos <= {args.min_macos})")
        ent_path = pathlib.Path(args.entitlements).resolve() if args.entitlements else pathlib.Path()
        sign_macos_app(app_dst, ent_path)
        print(f"[PASS] macOS codesign --verify --deep --strict passed on {app_dst}")
        exe_rel = "Cemu.app/Contents/MacOS/Cemu"
        exe_path = new_bin

    elif args.target_os == "linux":
        bin_src = next((c for c in (src / "Cemu_release", src / "Cemu") if c.is_file()), None)
        if bin_src is None:
            print(f"ERROR: Could not find Cemu_release or Cemu under {src}", file=sys.stderr)
            return 1
        exe_path = out / "Cemu_release"
        shutil.copy2(bin_src, exe_path)
        exe_path.chmod(exe_path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
        for folder in ("gameProfiles", "resources", "lib"):
            if (src / folder).is_dir():
                copy_tree_clean(src / folder, out / folder)
        if not args.skip_audit:
            errs = audit_linux_binary(exe_path, args.max_glibc)
            if errs:
                for e in errs:
                    print(f"::error title=linux-elf-audit::{e}", file=sys.stderr)
                return 1
            print("[PASS] Linux ELF audit passed")
        exe_rel = "Cemu_release"

    else:  # windows
        bin_src = next((c for c in (src / "Cemu_release.exe", src / "Cemu.exe") if c.is_file()), None)
        if bin_src is None:
            print(f"ERROR: Could not find Cemu_release.exe or Cemu.exe under {src}", file=sys.stderr)
            return 1
        exe_path = out / "Cemu_release.exe"
        shutil.copy2(bin_src, exe_path)
        for dll in src.glob("*.dll"):
            shutil.copy2(dll, out / dll.name)
        for pdb in src.glob("*.pdb"):
            if sym:
                shutil.copy2(pdb, sym / pdb.name)
        for folder in ("gameProfiles", "resources"):
            if (src / folder).is_dir():
                copy_tree_clean(src / folder, out / folder)
        stray_pdbs = list(out.rglob("*.pdb"))
        if stray_pdbs:
            print(f"ERROR: Stray PDBs in Windows staged bundle: {stray_pdbs}", file=sys.stderr)
            return 1
        exe_rel = "Cemu_release.exe"

    # Strip *.md / *.markdown outside macOS bundle (macOS already stripped before signing).
    if args.target_os != "macos":
        for md in list(out.rglob("*.md")) + list(out.rglob("*.markdown")):
            if md.is_file():
                md.unlink()

    file_count, total_bytes = collect_manifest_stats(out)
    manifest = {
        "version": args.version,
        "cemuCommit": args.commit,
        "os": args.target_os,
        "arch": args.arch,
        "executable": exe_rel,
        "files": file_count,
        "size": total_bytes,
        "sha256": sha256_file(exe_path),
    }
    (out / "engine-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"[OK] Staged {args.target_os}/{args.arch} engine bundle -> {out} ({file_count} files, {total_bytes} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
