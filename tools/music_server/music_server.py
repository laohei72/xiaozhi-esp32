#!/usr/bin/env python3
"""LAN music server for Xiaozhi ESP32-S3.

Requires Python 3.10+ and FFmpeg on PATH for non-PCM source formats.
Raw 24 kHz mono s16le .pcm files are served directly; other formats are
converted into a separate PCM cache directory.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import subprocess
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import unquote, urlsplit

SAMPLE_RATE = 24000
CHANNELS = 1
BYTES_PER_SECOND = SAMPLE_RATE * CHANNELS * 2
MAX_TRACKS = 64
CHUNK_BYTES = 64 * 1024
# WMA is a source format only: FFmpeg decodes it into the same cached PCM
# stream used by the ESP32; the device never receives the original WMA bytes.
SUPPORTED_EXTENSIONS = {
    ".pcm", ".mp3", ".wav", ".flac", ".m4a", ".aac", ".ogg", ".opus",
    ".wma", ".aiff", ".ape"
}


class MusicLibrary:
    def __init__(self, music_dir: Path, cache_dir: Path, ffmpeg: str) -> None:
        self.music_dir = music_dir.resolve()
        self.cache_dir = cache_dir.resolve()
        self.ffmpeg = ffmpeg
        self.lock = threading.RLock()
        self.songs: dict[str, dict] = {}
        self.cache_dir.mkdir(parents=True, exist_ok=True)

    def refresh(self) -> list[dict]:
        with self.lock:
            if not self.music_dir.is_dir():
                raise RuntimeError(f"音乐目录不存在：{self.music_dir}")

            candidates = sorted(
                (p for p in self.music_dir.rglob("*")
                 if p.is_file() and p.suffix.lower() in SUPPORTED_EXTENSIONS),
                key=lambda p: p.relative_to(self.music_dir).as_posix().casefold(),
            )
            if len(candidates) > MAX_TRACKS:
                print(f"[WARN] 找到 {len(candidates)} 首歌曲，只提供前 {MAX_TRACKS} 首")
                candidates = candidates[:MAX_TRACKS]

            updated: dict[str, dict] = {}
            for source in candidates:
                try:
                    song = self._prepare_song(source)
                    updated[song["id"]] = song
                except Exception as exc:
                    print(f"[WARN] 跳过 {source.name}: {exc}")

            # Keep converted PCM caches as independent library entries when
            # their original source (for example an MP3) has been removed.
            # A source that still exists always wins, preventing duplicates.
            for pcm_path in sorted(self.cache_dir.glob("*.pcm")):
                song_id = pcm_path.stem
                if song_id in updated:
                    continue
                try:
                    stat = pcm_path.stat()
                    if stat.st_size <= 0 or stat.st_size % 2:
                        continue
                    meta_path = self.cache_dir / f"{song_id}.json"
                    meta = json.loads(meta_path.read_text(encoding="utf-8"))
                    title = meta.get("title")
                    if not isinstance(title, str) or not title.strip():
                        # Older cache metadata did not retain the title. Keep
                        # the audio available, but make the missing label clear.
                        title = f"缓存歌曲 {song_id}"
                    updated[song_id] = {
                        "id": song_id,
                        "title": title[:64],
                        "duration_ms": round(stat.st_size * 1000 / BYTES_PER_SECOND),
                        "size_bytes": stat.st_size,
                        "audio_url": f"/api/v1/songs/{song_id}/audio",
                        "_pcm_path": pcm_path,
                        "_source": meta.get("source_relative", ""),
                    }
                except (OSError, ValueError, TypeError):
                    continue

            self.songs = updated
            return list(updated.values())

    def _prepare_song(self, source: Path) -> dict:
        relative = source.relative_to(self.music_dir).as_posix()
        song_id = hashlib.sha256(relative.encode("utf-8")).hexdigest()[:16]
        stat = source.stat()

        # The project's .pcm files are already raw 24 kHz, mono, signed
        # 16-bit little-endian audio. Serve them in place: do not ask FFmpeg
        # to probe raw PCM and do not create a second cached copy.
        if source.suffix.lower() == ".pcm":
            if stat.st_size <= 0 or stat.st_size % 2:
                raise RuntimeError("PCM 文件长度必须大于 0 且为偶数字节")
            duration_ms = round(stat.st_size * 1000 / BYTES_PER_SECOND)
            return {
                "id": song_id,
                "title": source.stem[:64],
                "duration_ms": duration_ms,
                "size_bytes": stat.st_size,
                "audio_url": f"/api/v1/songs/{song_id}/audio",
                "_pcm_path": source,
                "_source": relative,
            }

        pcm_path = self.cache_dir / f"{song_id}.pcm"
        meta_path = self.cache_dir / f"{song_id}.json"

        valid_cache = False
        try:
            meta = json.loads(meta_path.read_text(encoding="utf-8"))
            valid_cache = (
                meta.get("source_size") == stat.st_size
                and meta.get("source_mtime_ns") == stat.st_mtime_ns
                and pcm_path.is_file()
                and pcm_path.stat().st_size > 0
                and pcm_path.stat().st_size % 2 == 0
            )
        except (OSError, ValueError, TypeError):
            valid_cache = False

        if not valid_cache:
            temp_pcm = self.cache_dir / f"{song_id}.{threading.get_ident()}.tmp"
            temp_meta = self.cache_dir / f"{song_id}.{threading.get_ident()}.json.tmp"
            command = [
                self.ffmpeg, "-nostdin", "-hide_banner", "-loglevel", "error", "-y",
                "-i", str(source), "-vn", "-ac", str(CHANNELS), "-ar", str(SAMPLE_RATE),
                "-c:a", "pcm_s16le", "-f", "s16le", str(temp_pcm),
            ]
            try:
                completed = subprocess.run(
                    command, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                    stderr=subprocess.PIPE, text=True, encoding="utf-8", errors="replace",
                    timeout=900, check=False,
                )
                if completed.returncode != 0:
                    detail = completed.stderr.strip()[-600:]
                    raise RuntimeError(detail or f"FFmpeg 退出码 {completed.returncode}")
                after = source.stat()
                if after.st_size != stat.st_size or after.st_mtime_ns != stat.st_mtime_ns:
                    raise RuntimeError("转码期间源文件发生变化，请重试")
                size_bytes = temp_pcm.stat().st_size
                if size_bytes <= 0 or size_bytes % 2:
                    raise RuntimeError("FFmpeg 输出的 PCM 文件长度无效")
                os.replace(temp_pcm, pcm_path)
                temp_meta.write_text(json.dumps({
                    "source_size": stat.st_size,
                    "source_mtime_ns": stat.st_mtime_ns,
                    "source_relative": relative,
                    "title": source.stem[:64],
                }, ensure_ascii=False), encoding="utf-8")
                os.replace(temp_meta, meta_path)
            finally:
                temp_pcm.unlink(missing_ok=True)
                temp_meta.unlink(missing_ok=True)

        # Upgrade metadata written by older server versions while the source
        # still exists, so a later source-file deletion can retain the title.
        try:
            existing_meta = json.loads(meta_path.read_text(encoding="utf-8"))
        except (OSError, ValueError, TypeError):
            existing_meta = {}
        expected_meta = {
            "source_size": stat.st_size,
            "source_mtime_ns": stat.st_mtime_ns,
            "source_relative": relative,
            "title": source.stem[:64],
        }
        if any(existing_meta.get(key) != value
               for key, value in expected_meta.items()):
            temp_meta = self.cache_dir / f"{song_id}.{threading.get_ident()}.json.tmp"
            try:
                temp_meta.write_text(
                    json.dumps(expected_meta, ensure_ascii=False), encoding="utf-8")
                os.replace(temp_meta, meta_path)
            finally:
                temp_meta.unlink(missing_ok=True)

        size_bytes = pcm_path.stat().st_size
        duration_ms = round(size_bytes * 1000 / BYTES_PER_SECOND)
        return {
            "id": song_id,
            "title": source.stem[:64],
            "duration_ms": duration_ms,
            "size_bytes": size_bytes,
            "audio_url": f"/api/v1/songs/{song_id}/audio",
            "_pcm_path": pcm_path,
            "_source": relative,
        }

    def list_json(self) -> bytes:
        songs = self.refresh()
        public_songs = [
            {key: song[key] for key in ("id", "title", "duration_ms", "size_bytes", "audio_url")}
            for song in songs
        ]
        payload = {
            "version": 1,
            "format": {
                "codec": "pcm_s16le",
                "sample_rate": SAMPLE_RATE,
                "channels": CHANNELS,
            },
            "songs": public_songs,
        }
        return json.dumps(payload, ensure_ascii=False, separators=(",", ":")).encode("utf-8")

    def get_pcm_path(self, song_id: str) -> Path | None:
        with self.lock:
            song = self.songs.get(song_id)
            return song["_pcm_path"] if song else None


class MusicRequestHandler(BaseHTTPRequestHandler):
    server_version = "XiaozhiMusic/1.0"
    protocol_version = "HTTP/1.1"

    @property
    def library(self) -> MusicLibrary:
        return self.server.library  # type: ignore[attr-defined]

    def _send_json(self, status: int, payload: dict) -> None:
        body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)
        self.close_connection = True

    def do_GET(self) -> None:
        path = unquote(urlsplit(self.path).path)
        if path == "/api/v1/songs":
            try:
                body = self.library.list_json()
            except Exception as exc:
                self._send_json(500, {"error": "library_scan_failed", "message": str(exc)})
                return
            self.send_response(200)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)
            return

        match = re.fullmatch(r"/api/v1/songs/([0-9a-f]{16})/audio", path)
        if match is None:
            self._send_json(404, {"error": "not_found"})
            return

        pcm_path = self.library.get_pcm_path(match.group(1))
        if pcm_path is None or not pcm_path.is_file():
            self._send_json(404, {"error": "song_not_found"})
            return

        size = pcm_path.stat().st_size
        range_header = self.headers.get("Range")
        start = 0
        if range_header:
            parsed = re.fullmatch(r"bytes=(\d+)-(\d*)", range_header.strip())
            if parsed is None:
                self.send_response(416)
                self.send_header("Content-Range", f"bytes */{size}")
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            start = int(parsed.group(1))
            end_text = parsed.group(2)
            end = int(end_text) if end_text else size - 1
            if start >= size or end < start or end >= size or start % 2:
                self.send_response(416)
                self.send_header("Content-Range", f"bytes */{size}")
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            length = end - start + 1
            status = 206
        else:
            end = size - 1
            length = size
            status = 200

        self.send_response(status)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(length))
        self.send_header("Accept-Ranges", "bytes")
        if status == 206:
            self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
        self.send_header("Cache-Control", "no-store")
        self.end_headers()

        try:
            with pcm_path.open("rb") as audio:
                audio.seek(start)
                remaining = length
                while remaining:
                    block = audio.read(min(CHUNK_BYTES, remaining))
                    if not block:
                        break
                    self.wfile.write(block)
                    remaining -= len(block)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def log_message(self, fmt: str, *args) -> None:
        print(f"[HTTP] {self.address_string()} - {fmt % args}")


def main() -> int:
    parser = argparse.ArgumentParser(
        description="为小智 ESP32 提供局域网歌曲列表和 24kHz PCM HTTP 流"
    )
    parser.add_argument("--music-dir", type=Path, default=Path("music"),
                        help="原始歌曲目录（默认：当前目录下 music）")
    parser.add_argument("--cache-dir", type=Path, default=Path(".xiaozhi_music_cache"),
                        help="PCM 转码缓存目录（默认：当前目录下 .xiaozhi_music_cache）")
    parser.add_argument("--host", default="0.0.0.0",
                        help="监听地址；默认监听本机所有网卡以供局域网设备访问")
    parser.add_argument("--port", type=int, default=8765, help="HTTP 端口（默认 8765）")
    parser.add_argument("--ffmpeg", default="ffmpeg", help="FFmpeg 可执行文件路径")
    args = parser.parse_args()

    if not 1 <= args.port <= 65535:
        parser.error("--port 必须在 1 到 65535 之间")

    library = MusicLibrary(args.music_dir, args.cache_dir, args.ffmpeg)
    try:
        initial_songs = library.refresh()
    except Exception as exc:
        parser.error(str(exc))

    server = ThreadingHTTPServer((args.host, args.port), MusicRequestHandler)
    server.library = library  # type: ignore[attr-defined]
    print(f"音乐目录：{library.music_dir}")
    print(f"PCM 缓存：{library.cache_dir}")
    print(f"曲目数量：{len(initial_songs)}")
    print(f"监听地址：http://{args.host}:{args.port}")
    print("曲库接口：/api/v1/songs")
    print("按 Ctrl+C 停止服务")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\n正在停止音乐服务器...")
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
