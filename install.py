"""Install a side-by-side executable using the same patcher as the GUI."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
DLL = "RA3Frame112.dll"


def patched_files(original):
    with tempfile.TemporaryDirectory(prefix="ra3-image-") as tmp:
        target = Path(tmp) / "selected.game"
        target.write_bytes(original)
        subprocess.run([str(HERE / "RA3 Disengage.exe"), "--patch", str(target)], check=True)
        return target.read_bytes(), (target.parent / DLL).read_bytes()


def make_image(original):
    return patched_files(original)[0]


def publish(path, data):
    if path.is_file() and path.read_bytes() == data:
        return
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as out:
        tmp = Path(out.name)
        out.write(data)
    try:
        os.replace(tmp, path)
    finally:
        tmp.unlink(missing_ok=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("game_root", type=Path)
    args = parser.parse_args()
    root = args.game_root.resolve()
    data = root / "Data"
    patched, helper = patched_files((data / "ra3_1.12.game").read_bytes())
    publish(data / DLL, helper)
    publish(data / "ra3_1.12.fps.exe", patched)
    publish(root / "RA3-Uncapped.cmd", (HERE / "RA3-Uncapped.cmd").read_bytes())
    print(root / "RA3-Uncapped.cmd")
