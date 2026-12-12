"""Verify that the linked NRO has no dynamic relocation in a read-only segment.

`-Wl,-z,text` only rejects *symbol* relocations in read-only segments. The
AArch64 link uses packed relative relocations (.relr.dyn), so a PIE can still
end up with a read-only segment that needs relocating at load time, which
Horizon refuses. This decodes .relr.dyn and checks every relocated address
against the program headers.

    python port/tools/check_pie.py build_nro/TheDarkness
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys

DEFAULT_READELF = r"C:\devkitPro\devkitA64\bin\aarch64-none-elf-readelf.exe"


def readelf(exe: str, elf: str, *args: str) -> str:
    return subprocess.run([exe, "-W", *args, elf], capture_output=True, text=True).stdout


def relr_section_size(exe: str, elf: str) -> int:
    for line in readelf(exe, elf, "-S").splitlines():
        if ".relr.dyn" in line:
            parts = line.split()
            return int(parts[parts.index(".relr.dyn") + 4], 16)
    return 0


def relr_words(exe: str, elf: str) -> list[int]:
    words: list[int] = []
    for line in readelf(exe, elf, "-x", ".relr.dyn").splitlines():
        match = re.match(r"^\s+0x[0-9a-f]+\s+((?:[0-9a-f]{8}\s+){1,4})", line)
        if not match:
            continue
        groups = match.group(1).split()
        for i in range(0, len(groups) - 1, 2):
            low = int.from_bytes(bytes.fromhex(groups[i]), "little")
            high = int.from_bytes(bytes.fromhex(groups[i + 1]), "little")
            words.append(low | (high << 32))
    return words


def relr_addresses(words: list[int]) -> list[int]:
    """Decode the RELR stream: an even word is an address, an odd one a bitmap
    of the following 63 addresses starting at the previous address + 8."""
    addresses: list[int] = []
    base = 0
    for word in words:
        if not word & 1:
            addresses.append(word)
            base = word + 8
        else:
            for bit in range(1, 64):
                if word & (1 << bit):
                    addresses.append(base + (bit - 1) * 8)
            base += 63 * 8
    return addresses


def segments(exe: str, elf: str) -> list[tuple[int, int, str]]:
    result = []
    for line in readelf(exe, elf, "-l").splitlines():
        parts = line.split()
        if parts and parts[0] == "LOAD":
            start = int(parts[2], 16)
            result.append((start, start + int(parts[5], 16), "".join(parts[6:-1])))
    return result


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("elf", help="linked ELF/NRO to inspect")
    parser.add_argument("--readelf", default=os.environ.get("READELF", DEFAULT_READELF))
    args = parser.parse_args()

    if not os.path.exists(args.elf):
        print(f"missing {args.elf}", file=sys.stderr)
        return 2
    if not os.path.exists(args.readelf):
        print(f"readelf not found: {args.readelf} (set READELF=...)", file=sys.stderr)
        return 2

    size = relr_section_size(args.readelf, args.elf)
    words = relr_words(args.readelf, args.elf)
    if size and len(words) * 8 != size:
        print(f"could not parse .relr.dyn: {len(words)} words, section is {size} bytes",
              file=sys.stderr)
        return 2

    addresses = relr_addresses(words)
    segs = segments(args.readelf, args.elf)
    bad = sum(1 for a in addresses for s, e, f in segs if s <= a < e and "W" not in f)
    outside = sum(1 for a in addresses if not any(s <= a < e for s, e, _ in segs))

    print(f"dynamic relocations: {len(addresses)}")
    for start, end, flags in segs:
        print(f"  segment 0x{start:08x}-0x{end:08x} {flags}")
    print(f"in read-only segments: {bad}")
    print(f"outside every segment: {outside}")
    return 0 if not bad and not outside else 1


if __name__ == "__main__":
    sys.exit(main())
