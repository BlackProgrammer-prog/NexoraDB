#!/usr/bin/env python3
"""Explicit release-engineering publication; never called by database/updater."""
import argparse
import json
import hashlib
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--verifier", type=Path, required=True)
    parser.add_argument("--gh", type=Path, required=True)
    parser.add_argument("--trust", type=Path, required=True)
    parser.add_argument("--envelope", type=Path, required=True)
    parser.add_argument("--repository", default="BlackProgrammer-prog/NexoraDB")
    parser.add_argument("--wheelhouse", type=Path, required=True)
    parser.add_argument("--publish", action="store_true")
    args = parser.parse_args()
    if not args.verifier.is_absolute() or not args.gh.is_absolute():
        parser.error("Explicit executable paths are required")
    verified = subprocess.run([str(args.verifier), "verify", "--trust", str(args.trust),
                               "--envelope", str(args.envelope)], check=True, text=True, capture_output=True)
    version = json.loads(verified.stdout)["version"]
    payload = json.loads(json.loads(args.envelope.read_text())["signed"])
    expected = {a["filename"]: a for a in payload["artifacts"]}
    for wheel in payload.get("python_environment", {}).get("wheels", []):
        expected[wheel["filename"]] = wheel
    for name, artifact in expected.items():
        if Path(name).name != name:
            raise ValueError("Artifact filename escapes wheelhouse")
        file = args.wheelhouse / name
        if file.is_symlink() or file.stat().st_size != artifact["size"] or hashlib.sha256(file.read_bytes()).hexdigest() != artifact["sha256"]:
            raise ValueError("Artifact differs from authenticated manifest: " + name)
    artifacts = [str(args.envelope), *(str(args.wheelhouse / name) for name in sorted(expected))]
    command = [str(args.gh), "release", "upload", "v" + version, "--repo", args.repository, *artifacts]
    if args.publish:
        subprocess.run(command, check=True)
    else:
        print(json.dumps(dict(verified_version=version, command=command, published=False)))


if __name__ == "__main__":
    main()
