#!/usr/bin/env python3
"""Build a DFPlayer TF-card song index from the E:\\ directory layout.

Expected layout:
    E:\\
      01-cijiumen\\
        001-song title.mp3
        004-another-song.mp3

Only the standard library is required.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import sys
import tempfile
from pathlib import Path
from typing import Any

FOLDER_RE = re.compile(r"^(\d{2})-(.+)$")
TRACK_RE = re.compile(r"^(\d{3})-(.+)\.mp3$", re.IGNORECASE)


def build_index(root: Path) -> tuple[dict[str, Any], list[str], list[str]]:
    """Return (index, errors, warnings) after scanning one directory level."""
    errors: list[str] = []
    warnings: list[str] = []
    songs: list[dict[str, Any]] = []
    folder_numbers: dict[int, str] = {}

    if not root.exists():
        return {}, [f"音乐根目录不存在：{root}"], warnings
    if not root.is_dir():
        return {}, [f"音乐根路径不是目录：{root}"], warnings

    try:
        top_level = sorted(root.iterdir(), key=lambda p: p.name.casefold())
    except OSError as exc:
        return {}, [f"无法读取音乐根目录：{exc}"], warnings

    for folder_path in top_level:
        if not folder_path.is_dir():
            continue

        # Ignore unrelated directories in E:\\, but report folders that look
        # like numbered music folders and have an invalid format.
        if not re.match(r"^\d+-", folder_path.name):
            continue

        folder_match = FOLDER_RE.fullmatch(folder_path.name)
        if not folder_match:
            errors.append(
                f"目录命名不符合“两位数字-目录名称”：{folder_path.name}"
            )
            continue

        folder_number = int(folder_match.group(1))
        folder_name = folder_match.group(2)
        if not 1 <= folder_number <= 99:
            errors.append(f"目录编号必须在01到99之间：{folder_path.name}")
            continue

        previous_folder = folder_numbers.get(folder_number)
        if previous_folder is not None:
            errors.append(
                f"目录编号重复：{previous_folder} 与 {folder_path.name} "
                f"都使用编号 {folder_number:02d}"
            )
            continue
        folder_numbers[folder_number] = folder_path.name

        try:
            files = sorted(folder_path.iterdir(), key=lambda p: p.name.casefold())
        except OSError as exc:
            errors.append(f"无法读取目录 {folder_path.name}：{exc}")
            continue

        seen_tracks: dict[int, str] = {}
        folder_song_count = 0

        for file_path in files:
            if not file_path.is_file() or file_path.suffix.casefold() != ".mp3":
                continue

            match = TRACK_RE.fullmatch(file_path.name)
            if not match:
                errors.append(
                    f"MP3文件命名不符合“三位数字-歌曲名称.mp3”："
                    f"{folder_path.name}\\{file_path.name}"
                )
                continue

            track_number = int(match.group(1))
            title = match.group(2)
            if not 1 <= track_number <= 255:
                errors.append(
                    f"曲目编号必须在001到255之间："
                    f"{folder_path.name}\\{file_path.name}"
                )
                continue
            if not title.strip():
                errors.append(
                    f"歌曲名称为空：{folder_path.name}\\{file_path.name}"
                )
                continue

            previous_file = seen_tracks.get(track_number)
            if previous_file is not None:
                errors.append(
                    f"目录 {folder_path.name} 内曲目编号重复："
                    f"{previous_file} 与 {file_path.name}"
                )
                continue
            seen_tracks[track_number] = file_path.name

            songs.append(
                {
                    "folder": folder_number,
                    "folder_name": folder_name,
                    "track": track_number,
                    "name": title,
                    "filename": file_path.name,
                }
            )
            folder_song_count += 1

        if folder_song_count == 0:
            warnings.append(f"目录没有找到有效MP3歌曲：{folder_path.name}")

    songs.sort(key=lambda item: (item["folder"], item["track"]))
    index = {
        "version": 1,
        "source_root": str(root),
        "song_count": len(songs),
        "songs": songs,
    }
    return index, errors, warnings


def write_json_atomic(output: Path, index: dict[str, Any]) -> None:
    output.parent.mkdir(parents=True, exist_ok=True)
    temp_name: str | None = None
    try:
        with tempfile.NamedTemporaryFile(
            "w",
            encoding="utf-8",
            newline="\n",
            dir=output.parent,
            prefix=output.name + ".",
            suffix=".tmp",
            delete=False,
        ) as temp_file:
            temp_name = temp_file.name
            json.dump(index, temp_file, ensure_ascii=False, indent=2)
            temp_file.write("\n")
            temp_file.flush()
            os.fsync(temp_file.fileno())
        os.replace(temp_name, output)
    finally:
        if temp_name and os.path.exists(temp_name):
            os.unlink(temp_name)


def main() -> int:
    parser = argparse.ArgumentParser(
        description="扫描E盘TF卡音乐目录，生成DFPlayer歌曲名称索引。"
    )
    parser.add_argument(
        "--root",
        type=Path,
        default=Path(r"E:\\"),
        help=r"音乐根目录，默认 E:\ ",
    )
    parser.add_argument(
        "--output",
        type=Path,
        default=Path(__file__).with_name("song_index.json"),
        help="输出JSON路径，默认写到本脚本目录下的song_index.json",
    )
    parser.add_argument(
        "--check-only",
        action="store_true",
        help="只扫描和检查，不写入JSON文件",
    )
    args = parser.parse_args()

    index, errors, warnings = build_index(args.root)

    print(f"扫描目录：{args.root}")
    print(f"识别歌曲：{index.get('song_count', 0)} 首")
    for warning in warnings:
        print(f"警告：{warning}")
    for error in errors:
        print(f"错误：{error}")

    if errors:
        print(f"\n检查未通过：共发现 {len(errors)} 个错误，没有生成或覆盖索引文件。")
        return 2

    if args.check_only:
        print("\n检查通过（未写入文件）。")
        return 0

    try:
        write_json_atomic(args.output, index)
    except OSError as exc:
        print(f"\n写入索引失败：{exc}")
        return 3

    print(f"\n生成成功：{args.output}")
    print(f"歌曲总数：{index['song_count']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
