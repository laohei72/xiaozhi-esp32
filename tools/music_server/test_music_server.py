#!/usr/bin/env python3
"""Protocol tests for music_server.py; no FFmpeg installation is required."""
from __future__ import annotations

import hashlib
import json
import subprocess
import sys
import tempfile
import threading
import unittest
from unittest.mock import patch
from http.server import ThreadingHTTPServer
from pathlib import Path
from urllib.error import HTTPError
from urllib.request import Request, urlopen

sys.path.insert(0, str(Path(__file__).resolve().parent))
from music_server import MusicLibrary, MusicRequestHandler


class FakeLibrary:
    def __init__(self, pcm_path: Path) -> None:
        self.pcm_path = pcm_path

    def list_json(self) -> bytes:
        return json.dumps({
            "version": 1,
            "format": {"codec": "pcm_s16le", "sample_rate": 24000, "channels": 1},
            "songs": [{
                "id": "0123456789abcdef",
                "title": "test",
                "duration_ms": 1,
                "size_bytes": self.pcm_path.stat().st_size,
                "audio_url": "/api/v1/songs/0123456789abcdef/audio",
            }],
        }).encode("utf-8")

    def get_pcm_path(self, song_id: str) -> Path | None:
        if song_id == "0123456789abcdef":
            return self.pcm_path
        return None


class MusicServerProtocolTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.temp_dir = tempfile.TemporaryDirectory()
        pcm_path = Path(cls.temp_dir.name) / "test.pcm"
        cls.pcm_bytes = bytes(range(32))
        pcm_path.write_bytes(cls.pcm_bytes)

        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), MusicRequestHandler)
        cls.server.library = FakeLibrary(pcm_path)
        cls.thread = threading.Thread(target=cls.server.serve_forever, daemon=True)
        cls.thread.start()
        cls.base_url = f"http://127.0.0.1:{cls.server.server_port}"

    @classmethod
    def tearDownClass(cls) -> None:
        cls.server.shutdown()
        cls.server.server_close()
        cls.thread.join(timeout=2)
        cls.temp_dir.cleanup()

    def test_library_contract(self) -> None:
        with urlopen(self.base_url + "/api/v1/songs", timeout=3) as response:
            self.assertEqual(response.status, 200)
            payload = json.loads(response.read().decode("utf-8"))
        self.assertEqual(payload["version"], 1)
        self.assertEqual(payload["format"]["codec"], "pcm_s16le")
        self.assertEqual(payload["format"]["sample_rate"], 24000)
        self.assertEqual(payload["format"]["channels"], 1)
        self.assertEqual(payload["songs"][0]["size_bytes"], len(self.pcm_bytes))

    def test_full_audio_response(self) -> None:
        with urlopen(self.base_url + "/api/v1/songs/0123456789abcdef/audio", timeout=3) as response:
            self.assertEqual(response.status, 200)
            self.assertEqual(response.headers.get("Accept-Ranges"), "bytes")
            self.assertEqual(response.read(), self.pcm_bytes)

    def test_open_ended_range_response(self) -> None:
        request = Request(
            self.base_url + "/api/v1/songs/0123456789abcdef/audio",
            headers={"Range": "bytes=8-"},
        )
        with urlopen(request, timeout=3) as response:
            self.assertEqual(response.status, 206)
            self.assertEqual(response.headers.get("Content-Range"), "bytes 8-31/32")
            self.assertEqual(int(response.headers["Content-Length"]), 24)
            self.assertEqual(response.read(), self.pcm_bytes[8:])

    def test_odd_pcm_offset_is_rejected(self) -> None:
        request = Request(
            self.base_url + "/api/v1/songs/0123456789abcdef/audio",
            headers={"Range": "bytes=3-"},
        )
        with self.assertRaises(HTTPError) as raised:
            urlopen(request, timeout=3)
        self.assertEqual(raised.exception.code, 416)

    def test_raw_pcm_source_is_listed_without_transcoding(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            music_dir = root / "music"
            cache_dir = root / "cache"
            music_dir.mkdir()
            source = music_dir / "原始PCM.pcm"
            pcm_bytes = bytes(range(256)) * 100
            source.write_bytes(pcm_bytes)

            # A nonexistent FFmpeg executable proves raw PCM is passed through.
            library = MusicLibrary(music_dir, cache_dir, "ffmpeg-must-not-run")
            songs = library.refresh()

            self.assertEqual(len(songs), 1)
            song = songs[0]
            self.assertEqual(song["title"], "原始PCM")
            self.assertEqual(song["size_bytes"], len(pcm_bytes))
            self.assertEqual(song["duration_ms"], round(len(pcm_bytes) * 1000 / 48000))
            self.assertEqual(library.get_pcm_path(song["id"]), source)
            self.assertEqual(list(cache_dir.iterdir()), [])

            payload = json.loads(library.list_json().decode("utf-8"))
            self.assertEqual(len(payload["songs"]), 1)
            self.assertEqual(payload["songs"][0]["id"], song["id"])

    def test_converted_pcm_cache_remains_listed_after_source_removal(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            music_dir = root / "music"
            cache_dir = root / "cache"
            music_dir.mkdir()
            cache_dir.mkdir()
            song_id = "0123456789abcdef"
            pcm_path = cache_dir / f"{song_id}.pcm"
            pcm_bytes = bytes(range(256)) * 100
            pcm_path.write_bytes(pcm_bytes)
            (cache_dir / f"{song_id}.json").write_text(json.dumps({
                "source_size": 1234,
                "source_mtime_ns": 5678,
                "source_relative": "removed-song.mp3",
                "title": "删除源文件后仍保留",
            }), encoding="utf-8")

            library = MusicLibrary(music_dir, cache_dir, "ffmpeg-must-not-run")
            songs = library.refresh()

            self.assertEqual(len(songs), 1)
            self.assertEqual(songs[0]["id"], song_id)
            self.assertEqual(songs[0]["title"], "删除源文件后仍保留")
            self.assertEqual(library.get_pcm_path(song_id), pcm_path)
            payload = json.loads(library.list_json().decode("utf-8"))
            self.assertEqual(payload["songs"][0]["title"], "删除源文件后仍保留")

    def test_existing_cache_metadata_is_upgraded_before_source_removal(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            music_dir = root / "music"
            cache_dir = root / "cache"
            music_dir.mkdir()
            cache_dir.mkdir()
            source = music_dir / "legacy.mp3"
            source.write_bytes(b"source")
            song_id = hashlib.sha256(b"legacy.mp3").hexdigest()[:16]
            pcm_path = cache_dir / f"{song_id}.pcm"
            pcm_path.write_bytes(bytes(range(32)))
            (cache_dir / f"{song_id}.json").write_text(json.dumps({
                "source_size": source.stat().st_size,
                "source_mtime_ns": source.stat().st_mtime_ns,
            }), encoding="utf-8")

            library = MusicLibrary(music_dir, cache_dir, "ffmpeg-must-not-run")
            songs = library.refresh()
            self.assertEqual(songs[0]["title"], "legacy")
            source.unlink()

            orphaned = library.refresh()
            self.assertEqual(len(orphaned), 1)
            self.assertEqual(orphaned[0]["title"], "legacy")
            self.assertEqual(library.get_pcm_path(song_id), pcm_path)

    def test_legacy_orphan_cache_without_title_is_still_available(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            music_dir = root / "music"
            cache_dir = root / "cache"
            music_dir.mkdir()
            cache_dir.mkdir()
            song_id = "fedcba9876543210"
            (cache_dir / f"{song_id}.pcm").write_bytes(bytes(range(32)))
            (cache_dir / f"{song_id}.json").write_text("{}", encoding="utf-8")

            library = MusicLibrary(music_dir, cache_dir, "ffmpeg-must-not-run")
            songs = library.refresh()
            self.assertEqual(len(songs), 1)
            self.assertEqual(songs[0]["title"], f"缓存歌曲 {song_id}")

    def test_invalid_odd_length_pcm_is_skipped(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            music_dir = root / "music"
            music_dir.mkdir()
            (music_dir / "invalid.pcm").write_bytes(b"odd")
            library = MusicLibrary(music_dir, root / "cache", "ffmpeg-must-not-run")
            self.assertEqual(library.refresh(), [])

    def test_unknown_song_is_not_found(self) -> None:
        with self.assertRaises(HTTPError) as raised:
            urlopen(self.base_url + "/api/v1/songs/ffffffffffffffff/audio", timeout=3)
        self.assertEqual(raised.exception.code, 404)



    def test_wma_source_is_scanned_transcoded_and_cached(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            music_dir = root / "music"
            cache_dir = root / "cache"
            music_dir.mkdir()
            source = music_dir / "经典歌曲.wma"
            source.write_bytes(b"fake WMA source; FFmpeg is mocked")
            expected_pcm = bytes(range(256)) * 20
            calls = []

            def fake_ffmpeg(command, **kwargs):
                calls.append(command)
                self.assertIn(str(source), command)
                self.assertEqual(command[command.index("-ac") + 1], "1")
                self.assertEqual(command[command.index("-ar") + 1], "24000")
                self.assertEqual(command[command.index("-c:a") + 1], "pcm_s16le")
                Path(command[-1]).write_bytes(expected_pcm)
                return subprocess.CompletedProcess(
                    command, 0, stdout="", stderr=""
                )

            library = MusicLibrary(music_dir, cache_dir, "fake-ffmpeg")
            with patch("music_server.subprocess.run", side_effect=fake_ffmpeg):
                songs = library.refresh()
                self.assertEqual(len(songs), 1)
                song = songs[0]
                self.assertEqual(song["title"], "经典歌曲")
                self.assertEqual(song["size_bytes"], len(expected_pcm))
                pcm_path = library.get_pcm_path(song["id"])
                self.assertIsNotNone(pcm_path)
                self.assertEqual(pcm_path.read_bytes(), expected_pcm)
                self.assertEqual(len(calls), 1)

                # An unchanged WMA source must reuse its PCM cache.
                refreshed = library.refresh()
                self.assertEqual(len(refreshed), 1)
                self.assertEqual(refreshed[0]["id"], song["id"])
                self.assertEqual(len(calls), 1)

if __name__ == "__main__":
    unittest.main(verbosity=2)
