from __future__ import annotations

import tempfile
import unittest
from pathlib import Path

from tools.music_index.generate_index import build_index, write_json_atomic


class BuildIndexTests(unittest.TestCase):
    def test_extracts_folder_track_and_preserves_full_unicode_title(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            folder = root / "01-cijiumen"
            folder.mkdir()
            (folder / "004-小米儿Slap-辞·九门回忆 (（越南语版）).mp3").write_bytes(b"")
            (folder / "001-彩云追月.mp3").write_bytes(b"")

            index, errors, warnings = build_index(root)

            self.assertEqual(errors, [])
            self.assertEqual(warnings, [])
            self.assertEqual(index["song_count"], 2)
            self.assertEqual(index["songs"][0]["folder"], 1)
            self.assertEqual(index["songs"][0]["folder_name"], "cijiumen")
            self.assertEqual(index["songs"][0]["track"], 1)
            self.assertEqual(index["songs"][0]["name"], "彩云追月")
            self.assertEqual(index["songs"][1]["track"], 4)
            self.assertEqual(
                index["songs"][1]["name"],
                "小米儿Slap-辞·九门回忆 (（越南语版）)",
            )

    def test_ignores_unrelated_root_directories(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            (root / "System Volume Information").mkdir()
            (root / "普通文件夹").mkdir()
            index, errors, _ = build_index(root)
            self.assertEqual(errors, [])
            self.assertEqual(index["song_count"], 0)

    def test_rejects_duplicate_track_numbers(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            folder = root / "01-cijiumen"
            folder.mkdir()
            (folder / "004-song-a.mp3").write_bytes(b"")
            (folder / "004-song-b.mp3").write_bytes(b"")

            _, errors, _ = build_index(root)
            self.assertTrue(any("曲目编号重复" in error for error in errors))

    def test_rejects_malformed_mp3_names(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            folder = root / "01-cijiumen"
            folder.mkdir()
            (folder / "song-without-number.mp3").write_bytes(b"")

            _, errors, _ = build_index(root)
            self.assertTrue(any("MP3文件命名不符合" in error for error in errors))

    def test_writes_utf8_json_atomically(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            folder = root / "01-cijiumen"
            folder.mkdir()
            (folder / "004-辞·九门回忆.mp3").write_bytes(b"")
            index, errors, _ = build_index(root)
            self.assertEqual(errors, [])

            output = root / "out" / "song_index.json"
            write_json_atomic(output, index)
            saved = output.read_text(encoding="utf-8")
            self.assertIn("辞·九门回忆", saved)
            self.assertNotIn("\\u8f9e", saved)


if __name__ == "__main__":
    unittest.main()
