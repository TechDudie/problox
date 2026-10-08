#!/usr/bin/env python3
"""Patch a downloaded Roblox app and ad hoc sign it as org.smsd.roblox."""
from __future__ import annotations

import argparse
import hashlib
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import tempfile

LIBRARY = "roblox-proxy.dylib"
LOAD_PATH = ("@loader_path/" + LIBRARY).encode()
EXECUTABLES = (
    "Contents/MacOS/RobloxPlayer",
    "Contents/MacOS/RobloxCrashHandler",
    "Contents/MacOS/RobloxMenuBar.app/Contents/MacOS/RobloxMenuBar",
    "Contents/MacOS/RobloxPlayerInstaller.app/Contents/MacOS/RobloxPlayerInstaller",
)


def run(*args: str | Path) -> subprocess.CompletedProcess:
    result = subprocess.run([str(a) for a in args], capture_output=True)
    if result.returncode:
        raise RuntimeError(result.stderr.decode(errors="replace").strip() or str(args))
    return result


def slices(data: bytes | bytearray) -> list[tuple[int, int]]:
    if data[:4] == b"\xcf\xfa\xed\xfe":
        return [(0, len(data))]
    if data[:4] not in (b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf"):
        raise ValueError("Expected a thin or universal 64-bit Mach-O executable")
    count = struct.unpack_from(">I", data, 4)[0]
    wide = data[:4] == b"\xca\xfe\xba\xbf"
    width = 32 if wide else 20
    if count > 16 or 8 + count * width > len(data):
        raise ValueError("Invalid universal Mach-O header")
    result = []
    for i in range(count):
        offset, size = struct.unpack_from(">QQ" if wide else ">II", data, 8 + i * width + 8)
        if offset < 8 + count * width or size < 32 or offset + size > len(data):
            raise ValueError("Invalid universal Mach-O slice")
        if any(offset < start + length and start < offset + size for start, length in result):
            raise ValueError("Overlapping universal Mach-O slices")
        result.append((offset, size))
    return result


def commands(data: bytes | bytearray, base: int, size: int) -> list[tuple[int, int, int]]:
    if data[base:base + 4] != b"\xcf\xfa\xed\xfe" or size < 32:
        raise ValueError("Expected a 64-bit Mach-O slice")
    _, cpu, _, kind, count, length, _, _ = struct.unpack_from("<8I", data, base)
    if cpu not in (0x1000007, 0x100000c) or kind != 2 or length > size - 32:
        raise ValueError("Unsupported executable architecture or load commands")
    cursor, end = base + 32, base + 32 + length
    result = []
    for _ in range(count):
        if cursor + 8 > end:
            raise ValueError("Truncated load command")
        command, width = struct.unpack_from("<2I", data, cursor)
        if width < 8 or width % 8 or cursor + width > end:
            raise ValueError("Invalid load command size")
        result.append((cursor, command, width))
        cursor += width
    if cursor != end:
        raise ValueError("Unexpected load command padding")
    return result


def loaded(data: bytes | bytearray, base: int, size: int) -> bool:
    found = 0
    for offset, command, width in commands(data, base, size):
        if command == 0xc:
            if width < 24:
                raise ValueError("Truncated dylib command")
            name = struct.unpack_from("<I", data, offset + 8)[0]
            if name < 24 or name >= width:
                raise ValueError("Invalid dylib name offset")
            value = data[offset + name:offset + width]
            if b"\0" not in value:
                raise ValueError("Unterminated dylib name")
            found += value.split(b"\0", 1)[0] == LOAD_PATH
    if found > 1:
        raise ValueError("Duplicate SOCKS5 library dependency")
    return found == 1


def link(file: Path) -> None:
    data = bytearray(file.read_bytes())
    for base, size in slices(data):
        if loaded(data, base, size):
            continue
        count, length = struct.unpack_from("<2I", data, base + 16)
        end, first = base + 32 + length, base + size
        for offset, command, width in commands(data, base, size):
            if command == 0x19:
                if width < 72:
                    raise ValueError("Truncated segment command")
                nsects = struct.unpack_from("<I", data, offset + 64)[0]
                if width != 72 + 80 * nsects:
                    raise ValueError("Invalid Mach-O section table")
                for i in range(nsects):
                    section = offset + 72 + 80 * i
                    section_size, start, flags = (
                        struct.unpack_from("<Q", data, section + 40)[0],
                        struct.unpack_from("<I", data, section + 48)[0],
                        struct.unpack_from("<I", data, section + 64)[0],
                    )
                    if start and section_size and flags & 0xff not in (1, 0xc, 0x12):
                        if start + section_size > size:
                            raise ValueError("Mach-O section outside its slice")
                        first = min(first, base + start)
        width = (24 + len(LOAD_PATH) + 1 + 7) & ~7
        if first - end < width or any(data[end:end + width]):
            raise ValueError(f"Insufficient unused Mach-O header space in {file.name}")
        command = struct.pack("<6I", 0xc, width, 24, 0, 0x10000, 0x10000) + LOAD_PATH + b"\0"
        data[end:end + width] = command.ljust(width, b"\0")
        struct.pack_into("<2I", data, base + 16, count + 1, length + width)
    file.write_bytes(data)



def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("library", type=Path)
    args = parser.parse_args()
    app, library = args.app.resolve(), args.library.resolve()
    run("codesign", "--verify", "--deep", "--strict", app)
    run("lipo", app / EXECUTABLES[0], "-verify_arch", "arm64")
    run("codesign", "--verify", "--strict", library)
    entitlements = {}
    for relative in EXECUTABLES:
        executable = app / relative
        value = run("codesign", "-d", "--entitlements", "-", "--xml", executable).stdout
        entitlements[executable] = plistlib.loads(value) if value.strip() else {}

    info_file = app / "Contents/Info.plist"
    info = plistlib.loads(info_file.read_bytes())
    info.update(CFBundleIdentifier="org.smsd.roblox", CFBundleName="Problox", CFBundleDisplayName="Problox")
    if int(info.get("LSMinimumSystemVersion", "0").split(".")[0]) < 14:
        info["LSMinimumSystemVersion"] = "14.0"
    info_file.write_bytes(plistlib.dumps(info))
    for executable in entitlements:
        link(executable)
        shutil.copy2(library, executable.parent / LIBRARY)

    with tempfile.TemporaryDirectory(prefix="problox-sign-") as temporary:
        for executable, value in entitlements.items():
            entitlement_file = Path(temporary) / "entitlements.plist"
            entitlement_file.write_bytes(plistlib.dumps(value))
            run("codesign", "--force", "--sign", "-", "--options", "0", "--timestamp=none",
                "--entitlements", entitlement_file, executable)
        bundles = [app, *(app / "Contents/MacOS").glob("*.app")]
        for bundle in sorted(bundles, key=lambda p: len(p.parts), reverse=True):
            run("codesign", "--force", "--sign", "-", "--options", "0", "--timestamp=none",
                "--preserve-metadata=entitlements", bundle)

    expected = hashlib.sha256(library.read_bytes()).digest()
    for executable in entitlements:
        data = executable.read_bytes()
        if not all(loaded(data, base, size) for base, size in slices(data)):
            raise RuntimeError(f"Proxy dependency missing from {executable.name}")
        if hashlib.sha256((executable.parent / LIBRARY).read_bytes()).digest() != expected:
            raise RuntimeError(f"Proxy library mismatch in {executable.name}")
    run("codesign", "--verify", "--deep", "--strict", app)
    signature = run("codesign", "-d", "--verbose=2", app).stderr.splitlines()
    if b"Identifier=org.smsd.roblox" not in signature:
        raise RuntimeError("Unexpected signing identifier")
    print("Patched and signed Problox.app as org.smsd.roblox")


if __name__ == "__main__":
    main()
