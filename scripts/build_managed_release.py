#!/usr/bin/env python3
"""Assemble a non-relocatable managed runtime's authenticated wheelhouse metadata.

Run during release engineering, with the exact target interpreter. No service or
installed environment is modified. Feed the output to nexora-release manifest/sign.
"""
import argparse
from email.parser import BytesParser
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import zipfile


def describe(wheel, base_url):
    with zipfile.ZipFile(wheel) as archive:
        entries = [name for name in archive.namelist() if name.endswith(".dist-info/METADATA")]
        if len(entries) != 1:
            raise ValueError("Wheel must contain exactly one distribution metadata record")
        metadata = BytesParser().parsebytes(archive.read(entries[0]))
    return dict(name=metadata["Name"], version=metadata["Version"], filename=wheel.name,
                url=base_url.rstrip("/") + "/" + wheel.name,
                sha256=hashlib.sha256(wheel.read_bytes()).hexdigest(), size=wheel.stat().st_size)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--wheel", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--base-url", required=True)
    parser.add_argument("--existing-wheelhouse", type=Path)
    args = parser.parse_args()
    if not args.base_url.startswith("https://"):
        parser.error("A public HTTPS artifact base URL is required")
    args.output.mkdir(parents=True, exist_ok=False)
    wheelhouse = args.output / "wheelhouse"
    wheelhouse.mkdir()
    import shutil
    if args.existing_wheelhouse:
        for wheel in args.existing_wheelhouse.glob("*.whl"):
            shutil.copy2(wheel, wheelhouse / wheel.name)
        shutil.copy2(args.wheel, wheelhouse / args.wheel.name)
    else:
        subprocess.run([sys.executable, "-I", "-m", "pip", "--isolated", "download", "--only-binary=:all:",
                        "--dest", str(wheelhouse), str(args.wheel.resolve())], check=True)
    records = [describe(w, args.base_url) for w in sorted(wheelhouse.glob("*.whl"))]
    primary = [r for r in records if r["name"].lower().replace("-", "") == "nexoradatabase"]
    if len(primary) != 1:
        raise ValueError("Exactly one NexoraDataBase wheel is required")
    plan = dict(schema=1, python=f"{sys.version_info.major}.{sys.version_info.minor}",
                wheels=[r for r in records if r is not primary[0]])
    (args.output / "python-environment.json").write_text(json.dumps(plan, indent=2) + "\n")
    (args.output / "application-artifact.json").write_text(json.dumps(primary[0], indent=2) + "\n")
    print(json.dumps(dict(wheels=len(records), version=primary[0]["version"], relocatable=False)))


if __name__ == "__main__":
    main()
