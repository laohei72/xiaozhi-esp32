"""Regression checks for the asynchronous MCP music-library lookup contract."""

import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]


class MusicLibraryMcpContractTest(unittest.TestCase):
    def test_ready_snapshot_is_reusable_across_mcp_list_calls(self):
        source = (ROOT / "main" / "application.cc").read_text(encoding="utf-8")
        start = source.index("bool Application::MusicMcpList(")
        end = source.index("\nvoid Application::", start + 1)
        method = source[start:end]

        self.assertIn("music_library_list_ready_for_mcp_", method)
        self.assertNotIn("music_library_list_ready_for_mcp_ = false", method)
        self.assertIn('cJSON_AddStringToObject(root.get(), "status", "ready")', method)

    def test_all_successful_fetch_paths_publish_the_shared_snapshot(self):
        source = (ROOT / "main" / "application.cc").read_text(encoding="utf-8")
        self.assertIn("music_test_songs_ = songs;\\n                    music_library_list_ready_for_mcp_ = true;", source)
        self.assertGreaterEqual(source.count("music_library_list_ready_for_mcp_ = true;"), 3)

    def test_music_list_loading_guidance_retries_once_in_same_request(self):
        source = (ROOT / "main" / "music" / "music_tools.cc").read_text(encoding="utf-8")
        self.assertIn("Retry self.music.list once within the same user request", source)
        self.assertNotIn("wait for the user to ask again", source)

    def test_music_alarm_requires_ready_song_id_before_create(self):
        source = (ROOT / "main" / "reminder" / "reminder_tools.cc").read_text(encoding="utf-8")
        self.assertIn("do not create the reminder until status=ready", source)
        self.assertIn("Never create action=speak when the user asked for scheduled music playback", source)


if __name__ == "__main__":
    unittest.main()
