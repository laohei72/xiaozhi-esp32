#!/usr/bin/env python3
"""Generate authoritative per-build metadata for the Xiaozhi application image."""
from datetime import datetime, timedelta, timezone
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent
BUILD_DIR = ROOT / "build" / "generated"
HEADER = BUILD_DIR / "xiaozhi_build_info.h"

def main() -> int:
    cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    match = re.search(r'^\s*set\(PROJECT_VER\s+"([^"]+)"\s*\)', cmake, re.MULTILINE)
    if not match:
        raise RuntimeError("PROJECT_VER was not found in CMakeLists.txt")
    version = match.group(1)

    now = datetime.now(timezone(timedelta(hours=8)))
    build_date = now.strftime("%Y-%m-%d")
    build_time = now.strftime("%H:%M:%S")
    build_datetime = now.strftime("%Y-%m-%d %H:%M:%S")

    try:
        git_commit = subprocess.check_output(
            ["git", "rev-parse", "--short=12", "HEAD"],
            cwd=ROOT, stderr=subprocess.DEVNULL, text=True
        ).strip()
    except (OSError, subprocess.CalledProcessError):
        git_commit = "unknown"

    values = {
        "XIAOZHI_BUILD_VERSION": version,
        "XIAOZHI_BUILD_DATE": build_date,
        "XIAOZHI_BUILD_TIME": build_time,
        "XIAOZHI_BUILD_DATETIME": build_datetime,
        "XIAOZHI_GIT_COMMIT": git_commit,
    }
    lines = ["#pragma once", ""]
    for key, value in values.items():
        lines.append(f'#define {key} "{value}"')
    content = "\n".join(lines) + "\n"

    BUILD_DIR.mkdir(parents=True, exist_ok=True)
    if not HEADER.exists() or HEADER.read_text(encoding="utf-8") != content:
        HEADER.write_text(content, encoding="utf-8")

    print(
        "[Xiaozhi] Build metadata: "
        f"{version} | {build_datetime} (UTC+8) | {git_commit} | {HEADER}",
        flush=True,
    )
    return 0

if __name__ == "__main__":
    sys.exit(main())
