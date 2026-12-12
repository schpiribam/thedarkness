"""Summarise the Xbox imports still stubbed by the Switch platform layer."""
import collections
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
stub = ROOT / "port/platform/generated/xbox_imports_stub.cpp"
gen = ROOT / "build_native/generated/ppc_imports.cpp"

DEF = re.compile(r"PPC_FUNC\((__imp__\w+)\)")


def families(path: Path) -> collections.Counter:
    out = collections.Counter()
    for name in DEF.findall(path.read_text(encoding="utf-8")):
        stem = name[len("__imp__"):]
        if stem.startswith(("Nt", "Ke", "Rtl", "Ex", "Ob", "Mm", "Io", "Fs", "Hal", "Ki", "Kf")):
            key = re.match(r"(Kf|Ki|Nt|Ke|Rtl|Ex|Ob|Mm|Io|Fs|Hal)", stem).group(1)
        elif stem.startswith("Xam"):
            key = "Xam"
        elif stem.startswith("NetDll"):
            key = "NetDll"
        elif stem.startswith("Vd"):
            key = "Vd"
        elif stem.startswith("XAudio"):
            key = "XAudio"
        elif stem.startswith("XMA"):
            key = "XMA"
        elif stem.startswith("XMsg"):
            key = "XMsg"
        elif stem.startswith("Xex"):
            key = "Xex"
        elif stem.startswith("XNotify"):
            key = "XNotify"
        elif stem.startswith("XGet"):
            key = "XGet"
        else:
            key = "CRT / other"
        out[key] += 1
    return out


for label, path in (
    ("STILL STUBBED BY THE SWITCH PORT", stub),
    ("STUBBED BY THE GENERATOR (both builds)", gen),
):
    fam = families(path)
    print(f"{label}: {sum(fam.values())}")
    for key, count in fam.most_common():
        print(f"    {key:<12} {count}")
    print()
