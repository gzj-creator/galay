#!/usr/bin/env python3
"""Run mcpp from this checkout, including paths GCC's module mapper cannot quote."""

import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def project_dir() -> Path:
    if str(ROOT).isascii() and not any(c.isspace() for c in str(ROOT)):
        return ROOT
    # A symlink to the root itself would be resolved by getcwd(). Keep the
    # package directories real and point their inputs at the original files.
    key = hashlib.sha256(os.fsencode(ROOT)).hexdigest()[:16]
    directory = Path(tempfile.gettempdir()) / f"galay-mcpp-{os.getuid()}-{key}"
    directory.mkdir(mode=0o700, exist_ok=True)
    if directory.is_symlink() or directory.stat().st_uid != os.getuid() or directory.stat().st_mode & 0o077:
        raise SystemExit(f"Expected a private build directory at {directory}")
    for name in ("src", "test", "examples", "benchmark", "thirdparty", "include", "docs",
                 "scripts", "build.mcpp", "mcpp.toml", "mcpp.lock"):
        link = directory / name
        source = ROOT / name
        if not link.is_symlink():
            link.symlink_to(source)
        if link.readlink() != source:
            raise SystemExit(f"Unexpected link at {link}")
    return directory


def main() -> int:
    directory = project_dir()
    args = sys.argv[1:]
    if args == ["--project-dir"]:
        print(directory)
        return 0
    if args[:1] == ["--bin-dir"]:
        # Read this command's own result. The most recent build may have used
        # another feature set, and mcpp keeps more than one output directory.
        result = subprocess.run(["mcpp", "build", "--message-format", "json", *args[1:]],
                                cwd=directory, text=True, stdout=subprocess.PIPE)
        if result.returncode:
            print(result.stdout, file=sys.stderr)
            return result.returncode
        report = json.loads(result.stdout.splitlines()[-1])
        if report["kind"] != "mcpp.build" or report["data"]["status"] != "ok":
            raise SystemExit("mcpp did not return a successful build")
        print(Path(report["data"]["configuration"]["outputDir"]) / "bin")
        return 0
    os.chdir(directory)
    os.execvp("mcpp", ["mcpp", *args])


if __name__ == "__main__":
    sys.exit(main())
