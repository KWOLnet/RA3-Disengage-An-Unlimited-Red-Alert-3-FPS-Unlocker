"""Build the standalone GUI using the installed VS x86 compiler and Windows SDK."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile

from install import HERE, DLL

REFERENCE_SHA = "bbb20686222678209dd16f11fbd8f2025072fe3f2d851eecefd83639c5aec0fd"


def reference_sites(original, profile):
    """Compile the fixed-address engine profile from the developer's reference image."""
    if hashlib.sha256(original).hexdigest() != REFERENCE_SHA:
        raise ValueError("Use the original 1.12 developer reference to build this engine profile")
    pe, = struct.unpack_from("<I", original, 60)
    optional = pe+24
    sections = optional+224
    base = 0x400000
    names = ["FrameUpdate", "NativeWait", "StockScene", "GamePresent",
             "AdvancePose", "BuildPose", "DrawTransform", "HealthAnchor",
             "ProjectHealth", "FxStep", "FxBirth", "ParticlePhysics", "DrawEffect",
             "PumpReplay", "ReplayGate", "SlopePose", "DrawableJitter", "EffectCurve", "ShroudStep",
             "DebrisTransform", "DynamicsBones", "DynamicsBlend", "DockBone", "ReadDisplayBone",
             "LaserScene", "SelectionFeedback", "PollNativeWait", "UpdateTargetCursor", "DrawTargetDecal"]
    calls = {}
    profile["names"] = names
    profile["sites"] = []
    profile["defaults"] = (len(original), struct.unpack_from("<I", original, optional+56)[0],
                           struct.unpack_from("<I", original, optional+64)[0],
                           *struct.unpack_from("<II", original, optional+104), struct.unpack_from("<I", original, sections+8)[0])

    def call(addr, name):
        calls[addr] = name
        return b"\xe8" + bytes(4)

    def site(addr, expected, change, pointer=None):
        pos = addr-base
        old = bytes.fromhex(expected)
        assert original[pos:pos+len(old)] == old and len(change) <= len(old)
        new = change.ljust(len(old), b"\x90")
        if pointer is not None:
            name = pointer
            operand, absolute = 0, 1
        else:
            [(insn, name)] = [(pc, n) for pc, n in calls.items() if addr <= pc < addr+len(old)]
            operand, absolute = insn-addr+1, 0
        profile["sites"].append((pos, old, new, operand, names.index(name), absolute))

    site(0x6295b0, "8b 17 8b 42 14 8b cf ff d0",
         b"\x8b\xcf" + call(0x6295b2, "FrameUpdate"))
    site(0x6297e0, "80 3d 62 2f ce 00 00",
         call(0x6297e0, "NativeWait") + b"\x85\xc0")
    # Native SleepEx, peer comparison, rate adjustment and deadline comparison
    # stay in place. ESI holds the interval chosen by the engine for this wait.
    site(0x629863, "83 c4 04 e8 e5 b8 f1 ff",
         b"\x59\x8b\xce" + call(0x629866, "PollNativeWait"))
    site(0x5fecc9, "e8 82 e6 ff ff", call(0x5fecc9, "StockScene"))
    site(0x9b5650, "e8 eb 7a fe ff", call(0x9b5650, "AdvancePose"))
    site(0x9b565f, "e8 1c fc ff ff", call(0x9b565f, "BuildPose"))
    site(0x53f180, "e8 db 9a fe ff", call(0x53f180, "DrawTransform"))
    site(0x535e87, "e8 14 ce ff ff", call(0x535e87,"SlopePose"))
    for address, old in [(0x53f26c,"e8 ef 18 0c 00"),(0x53f2a4,"e8 b7 18 0c 00"),
                         (0x53f2dc,"e8 7f 18 0c 00"),(0x53f362,"e8 f9 17 0c 00")]:
        site(address,old,call(address,"DrawableJitter"))
    site(0x6c3eb3,"e8 88 cd f3 ff",call(0x6c3eb3,"EffectCurve"))
    site(0x6c25c3,"e8 08 20 2f 00",call(0x6c25c3,"DebrisTransform"))
    site(0x911035, "e8 f6 71 fd ff", call(0x911035, "DynamicsBones"))
    site(0x8e8567, "e8 c4 29 0b 00", call(0x8e8567, "DynamicsBlend"))
    site(0x7b189c, "e8 6f dd 1e 00", call(0x7b189c, "DockBone"))
    for address in (0x8e9bfe, 0x8eec0c, 0x8eed0d, 0x8eed6b, 0x8ef205, 0x8f7bbf):
        native = b"\xe8" + struct.pack("<i", 0x8e9a60 - address - 5)
        site(address, native.hex(), call(address, "ReadDisplayBone"))
    site(0x8edb60, "e8 7b b1 ff ff", call(0x8edb60, "LaserScene"))
    site(0xc7d334, "e0 a9 a7 00", bytes(4), pointer="SelectionFeedback")
    site(0xad11a4, "e8 b7 37 fb ff", call(0xad11a4, "UpdateTargetCursor"))
    site(0x9212ab, "e8 60 eb ff ff", call(0x9212ab, "DrawTargetDecal"))
    site(0x5ea53a, "85 c0 89 44 24 1c db 44 24 1c 7d 06 d8 05 74 8f be 00 d8 0d ac b2 c0 00 e8 59 94 ee ff",
         bytes.fromhex("8b c8 8b d5") + call(0x5ea53e,"ShroudStep"))
    for address, old in [(0x52ea8f, "e8 0c 8d ff ff"), (0x527a42, "e8 59 fd ff ff")]:
        site(address, old, call(address, "HealthAnchor"))
    for address, old in [(0x52ea9e, "e8 3d 5e 0a 00"), (0x527a51, "e8 8a ce 0a 00")]:
        site(address, old, call(address, "ProjectHealth"))
    site(0x5f43ad, "e8 7e d9 0d 00", call(0x5f43ad, "FxStep"))
    site(0x62090b, "e8 80 c0 31 00", call(0x62090b, "PumpReplay"))
    site(0x93b58b, "2b 8e 84 0b 00 00 3b cf", call(0x93b58b, "ReplayGate"))
    for address, old in [(0x6c177f, "e8 ac ed ff ff"), (0x6cc573, "e8 b8 3f ff ff")]:
        site(address, old, call(address, "FxBirth"))
    site(0xc191ec, "40 10 6c 00", bytes(4), pointer="ParticlePhysics")
    site(0x5bf0d7, "8b 06 8d 4f 7c 51 8b 4c 24 20 8d 97 c8 00 00 00 52 8b 50 18 51 8b ce ff d2",
         bytes.fromhex("8d 4f 7c 51 8d 97 c8 00 00 00 52 ff 74 24 24 8b ce 8b 55 fc")
         + call(0x5bf0eb, "DrawEffect"))
    site(0x9c6485, "8b 51 44 6a 00 6a 00 6a 00 6a 00 50 ff d2",
         b"\x50" + call(0x9c6486, "GamePresent"))


def engine_profile(original, dll):
    profile = {}
    reference_sites(original, profile)
    return encode_profile(original, dll, profile)


def encode_profile(original, dll, profile, sources="", fixed_data=()):
    pe, = struct.unpack_from("<I", original, 60)
    section_count, = struct.unpack_from("<H", original, pe+6)
    optional_size, = struct.unpack_from("<H", original, pe+20)
    optional = pe+24
    base, = struct.unpack_from("<I", original, optional+28)
    sections = []
    for i in range(section_count):
        h = optional+optional_size+40*i
        size, va, raw_size, raw = struct.unpack_from("<4I", original, h+8)
        flags, = struct.unpack_from("<I", original, h+36)
        sections.append((va, size, raw, raw_size, flags))
    # The current engine DLL calls these addresses directly. Record local code
    # signatures or section permissions, never a checksum of the user's image.
    addresses = sorted({int(m,16)-base for m in re.findall(r"\b0x([0-9a-fA-F]+)\b", sources)})
    anchors = []
    for rva in addresses:
        for va, size, raw, raw_size, flags in sections:
            if va <= rva < va+size:
                perms = flags & 0xe0000000
                n = 24 if perms & 0x20000000 else (0 if perms & 0x80000000 else 4)
                pos = raw+rva-va
                assert not n or rva-va+n <= raw_size
                anchors.append((rva, perms, original[pos:pos+n]))
                break
    for address, count in fixed_data:
        rva = address-base
        va, _, raw, _, flags = next(s for s in sections if s[0] <= rva < s[0]+s[1])
        anchors.append((rva, flags & 0xe0000000, original[raw+rva-va:raw+rva-va+count]))
    names, sites = profile["names"], profile["sites"]
    out = bytearray(b"R3P2"+hashlib.sha256(dll).digest())
    out.extend(struct.pack("<10I", base, *profile["defaults"], len(names), len(sites), len(anchors)))
    for name in names:
        b = name.encode("ascii")
        out.extend(struct.pack("<I", len(b))+b)
    for rva, before, after, operand, index, absolute in sites:
        out.extend(struct.pack("<5I",rva,len(before),operand,index,absolute)+before+after)
    for rva, flags, sample in anchors:
        out.extend(struct.pack("<3I",rva,flags,len(sample))+sample)
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("original_game", type=Path)
    args = parser.parse_args()
    original = args.original_game.read_bytes()
    vswhere = Path(os.environ["ProgramFiles(x86)"]) / "Microsoft Visual Studio/Installer/vswhere.exe"
    vs = subprocess.check_output([str(vswhere), "-latest", "-products", "*", "-requires",
                                  "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                                  "-property", "installationPath"], text=True).strip()
    vcvars = Path(vs) / "VC/Auxiliary/Build/vcvars32.bat"
    if not vcvars.is_file():
        raise FileNotFoundError("Visual Studio x86 C++ tools")
    with tempfile.TemporaryDirectory(prefix="ra3-patcher-") as tmp:
        work = Path(tmp)
        for name in ("patcher.cpp", "game_image.h", "frame_limit.h", "patch_target.h", "patcher.rc", "patcher.manifest", "ra3-layout-1.1.bin", DLL):
            shutil.copyfile(HERE / name, work / name)
        (work / "patch-delta.bin").write_bytes(engine_profile(original, (work / DLL).read_bytes()))
        script = work / "compile.cmd"
        script.write_text(
            '@echo off\ncall "%RA3_VCVARS%" >nul || exit /b 1\n'
            'rc /nologo /fo patcher.res patcher.rc || exit /b 1\n'
            'cl /nologo /W4 /O2 /MT /EHsc /std:c++17 /I. /utf-8 /DUNICODE /D_UNICODE patcher.cpp patcher.res '
            '/Fe:RA3-FramePatcher.exe /link /SUBSYSTEM:WINDOWS /MANIFEST:NO bcrypt.lib user32.lib '
            'comdlg32.lib shell32.lib\nexit /b %ERRORLEVEL%\n', encoding="ascii")
        subprocess.run(["cmd.exe", "/d", "/c", "compile.cmd"], cwd=work, check=True,
                       env={**os.environ, "RA3_VCVARS": str(vcvars)})
        destination = HERE / "RA3 Disengage.exe"
        staged = destination.with_suffix(".exe.tmp")
        shutil.copyfile(work / "RA3-FramePatcher.exe", staged)
        staged.replace(destination)
        print(destination)


if __name__ == "__main__":
    main()
