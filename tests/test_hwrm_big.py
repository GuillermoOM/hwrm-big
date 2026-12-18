#!/usr/bin/env python3
"""hwrm_big against a retail archive: list, info, cat and extract agree with each other.

Needs the retail Data directory (HWRM_RETAIL_DATA, else HWRM_ROOT/Data); exits 77 (skipped) without it.
Usage: test_hwrm_big.py <path to hwrm_big>
"""
import os
import subprocess
import sys
import tempfile
from pathlib import Path


def run(tool, *args, ok=0):
    p = subprocess.run([tool, *args], capture_output=True)
    assert p.returncode == ok, f"{args}: rc={p.returncode}\n{p.stderr.decode(errors='replace')}"
    return p


def main():
    tool = sys.argv[1]
    data = os.environ.get("HWRM_RETAIL_DATA") or (
        os.path.join(os.environ["HWRM_ROOT"], "Data") if os.environ.get("HWRM_ROOT") else "")
    archive = Path(data) / "English.big"
    if not archive.is_file():
        print("skipped: retail English.big not found")
        return 77
    a = str(archive)

    info = run(tool, "info", "-a", a).stdout.decode()
    assert "index hash verified" in info, info
    count = int(info.split("version 2, ")[1].split(" files")[0])

    names = run(tool, "list", "-a", a).stdout.decode().splitlines()
    assert len(names) == count, (len(names), count)

    with tempfile.TemporaryDirectory() as out:
        run(tool, "extract", "-a", a, "-o", out, "-q")
        extracted = sorted(str(p.relative_to(out)).replace(os.sep, "/")
                           for p in Path(out).rglob("*") if p.is_file())
        assert extracted == sorted(names), "extract wrote a different set than list"
        for name in names:
            assert (Path(out) / name).read_bytes() == run(tool, "cat", "-a", a, name).stdout, name

        # A wildcard and a directory name select a subset; a name no file has selects nothing.
        first = names[0]
        ext = first.rsplit(".", 1)[-1]
        sub = run(tool, "list", "-a", a, f"*.{ext.upper()}").stdout.decode().splitlines()
        assert sub and all(n.endswith("." + ext) for n in sub) and set(sub) <= set(names)
        run(tool, "list", "-a", a, "no/such/file.xyz", ok=1)

        # A path that climbs out is refused, and nothing is written for it.
        run(tool, "extract", "-a", a, "../escape", "-o", out + "/o", ok=1)
        assert not (Path(out) / "escape").exists()
    print("ok")
    return 0


sys.exit(main())
