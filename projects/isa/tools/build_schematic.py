#!/usr/bin/env python3
"""Builds an interactive ossschem RTL schematic webpage for the ISA processor.

Locates `ossschem` from `--ossschem` / `$OSSSCHEM`, `PATH`, or a local cache
directory, optionally downloading the official GitHub release archive when not
already present. Requires Verilator 5.046 or newer (`verilator --json-only`).
"""
import argparse
import os
import platform
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
from pathlib import Path

OSSSCHEM_VERSION = "0.9.0"
OSSSCHEM_REPO = "markusdd/ossschem"

ISA_ROOT = Path(__file__).resolve().parent.parent
REPO_ROOT = ISA_ROOT.parent.parent
RTL_DIR = ISA_ROOT / "rtl"

DEFAULT_SOURCES = [
    "isa.sv",
    "extend.sv",
    "alu.sv",
    "bitwise.sv",
    "decoder.sv",
    "regfile.sv",
    "boot.sv",
    "csr.sv",
    "mem_stage.sv",
    "fp_common.sv",
    "fp_unary.sv",
    "fp_binary.sv",
    "interrupt_controller.sv",
    "processor.sv",
]


def detect_platform():
    system = platform.system().lower()
    machine = platform.machine().lower()

    if system == "darwin":
        os_name = "darwin"
    elif system == "linux":
        os_name = "linux"
    else:
        raise RuntimeError(f"Unsupported OS for auto-fetch: {platform.system()}")

    if machine in ("arm64", "aarch64"):
        arch_name = "arm64"
    elif machine in ("x86_64", "amd64"):
        arch_name = "x64"
    else:
        raise RuntimeError(f"Unsupported architecture for auto-fetch: {platform.machine()}")

    return os_name, arch_name


def cached_binary_path(cache_dir: Path, version: str, os_name: str, arch_name: str) -> Path:
    return cache_dir / f"ossschem-{version}-{os_name}-{arch_name}" / "bin" / "ossschem"


def fetch_ossschem(cache_dir: Path, version: str) -> Path:
    os_name, arch_name = detect_platform()
    install_dir = cache_dir / f"ossschem-{version}-{os_name}-{arch_name}"
    binary = install_dir / "bin" / "ossschem"
    if binary.is_file():
        return binary

    asset_name = f"ossschem-{version}-{os_name}-{arch_name}.tar.gz"
    url = f"https://github.com/{OSSSCHEM_REPO}/releases/download/v{version}/{asset_name}"
    cache_dir.mkdir(parents=True, exist_ok=True)

    print(f"Downloading {url} ...", flush=True)
    tmp_dir = Path(tempfile.mkdtemp(prefix="ossschem-", dir=cache_dir))
    archive_path = tmp_dir / asset_name
    try:
        urllib.request.urlretrieve(url, archive_path)
        extract_dir = tmp_dir / "extract"
        extract_dir.mkdir()
        with tarfile.open(archive_path, "r:gz") as tar:
            if sys.version_info >= (3, 12):
                tar.extractall(extract_dir, filter="data")
            else:
                tar.extractall(extract_dir)

        extracted_root = extract_dir / f"ossschem-{version}-{os_name}-{arch_name}"
        if not extracted_root.is_dir():
            # Fallback if archive unpacks directly into extract_dir or a single child dir.
            children = [p for p in extract_dir.iterdir() if p.is_dir()]
            if len(children) == 1 and (children[0] / "bin" / "ossschem").is_file():
                extracted_root = children[0]
            elif (extract_dir / "bin" / "ossschem").is_file():
                extracted_root = extract_dir
            else:
                raise RuntimeError(f"Could not locate bin/ossschem inside {asset_name}")

        if install_dir.exists():
            shutil.rmtree(install_dir)
        shutil.move(str(extracted_root), str(install_dir))
    finally:
        shutil.rmtree(tmp_dir, ignore_errors=True)

    if not binary.is_file():
        raise RuntimeError(f"Expected ossschem executable at {binary}")
    return binary


def resolve_ossschem(explicit: str | None, cache_dir: Path, version: str, allow_fetch: bool) -> Path:
    if explicit:
        path = Path(explicit)
        if not path.is_file():
            raise RuntimeError(f"Specified ossschem binary does not exist: {path}")
        return path

    env_path = os.environ.get("OSSSCHEM")
    if env_path:
        path = Path(env_path)
        if not path.is_file():
            raise RuntimeError(f"OSSSCHEM environment variable points to missing file: {path}")
        return path

    on_path = shutil.which("ossschem")
    if on_path:
        return Path(on_path)

    os_name, arch_name = detect_platform()
    cached = cached_binary_path(cache_dir, version, os_name, arch_name)
    if cached.is_file():
        return cached

    if not allow_fetch:
        raise RuntimeError(
            "ossschem not found on PATH, $OSSSCHEM, or in cache "
            f"({cached}). Install ossschem or rerun without --no-fetch."
        )

    return fetch_ossschem(cache_dir, version)


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--top", default="processor", help="Top-level SystemVerilog module (default: processor)")
    parser.add_argument(
        "--out-dir",
        type=Path,
        default=REPO_ROOT / "build" / "isa-schematic",
        help="Output directory for index.html and schematic assets (default: build/isa-schematic)",
    )
    parser.add_argument(
        "--cache-dir",
        type=Path,
        default=REPO_ROOT / "build" / ".ossschem",
        help="Cache directory for auto-fetched ossschem releases (default: build/.ossschem)",
    )
    parser.add_argument(
        "--version",
        default=os.environ.get("OSSSCHEM_VERSION", OSSSCHEM_VERSION),
        help=f"ossschem release version when auto-fetching (default: {OSSSCHEM_VERSION})",
    )
    parser.add_argument("--ossschem", help="Explicit path to the ossschem executable")
    parser.add_argument("--verilator", help="Explicit path to the verilator executable (5.046+)")
    parser.add_argument("--open", action="store_true", help="Open the generated index.html in a browser")
    parser.add_argument("--no-fetch", action="store_true", help="Do not download ossschem if missing")
    parser.add_argument(
        "--fetch-only",
        action="store_true",
        help="Ensure ossschem is available in cache and exit without building the schematic",
    )
    parser.add_argument(
        "sources",
        nargs="*",
        help="Ordered SystemVerilog source files (default: ISA processor RTL sources)",
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()

    try:
        ossschem_bin = resolve_ossschem(args.ossschem, args.cache_dir, args.version, not args.no_fetch)
    except Exception as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    if args.fetch_only:
        print(ossschem_bin)
        return 0

    sources = [Path(s) for s in args.sources] if args.sources else [RTL_DIR / name for name in DEFAULT_SOURCES]
    missing = [s for s in sources if not s.is_file()]
    if missing:
        print(f"error: missing RTL source(s): {', '.join(str(m) for m in missing)}", file=sys.stderr)
        return 1

    args.out_dir.mkdir(parents=True, exist_ok=True)
    cmd = [str(ossschem_bin), "build", "--top", args.top, "--out-dir", str(args.out_dir)]
    if args.open:
        cmd.append("--open")
    if args.verilator:
        cmd.extend(["--verilator", args.verilator])
    cmd.extend(str(s) for s in sources)

    print("Running:", " ".join(cmd), flush=True)
    result = subprocess.run(cmd, check=False)
    if result.returncode != 0:
        return result.returncode

    index_html = args.out_dir / "index.html"
    if index_html.is_file():
        print(f"Schematic webpage written to: {index_html}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
