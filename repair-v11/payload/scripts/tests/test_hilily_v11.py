import pathlib
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]


class HiLilyV11Tests(unittest.TestCase):
    @unittest.skipUnless(shutil.which("g++"), "host compiler unavailable")
    def test_jitter_buffer_lifecycle(self):
        source = r'''
#include "tts_jitter_buffer.h"
#include <cassert>
int main() {
    TtsJitterBuffer j;
    assert(j.WaitUs(0, 1) == 0);
    j.Begin(60);
    assert(j.WaitUs(1000, 0) == 0);
    j.OnPacket(1000);
    assert(j.WaitUs(1000, 1) == 600000);
    for (int i = 1; i < 10; ++i) j.OnPacket(1000 + i * 60000);
    assert(j.WaitUs(541000, 10) == 0);
    assert(j.Received() == 10);
    j.OnDrained();
    assert(j.Rebuffers() == 1 && j.TargetMs() == 720);
    // A pause does not expire the next buffer before data arrives.
    assert(j.WaitUs(10000000, 0) == 0);
    j.OnPacket(10001000);
    assert(j.WaitUs(10001000, 1) == 720000);
    assert(j.MaxRxGapMs() > 9000);
    assert(j.WaitUs(10721000, 1) == 0);
    j.OnDrained();
    assert(j.TargetMs() == 840);
    j.OnPacket(11000000);
    j.End();
    // Short tails and local UI audio cannot wait for a full prebuffer.
    assert(j.WaitUs(11000000, 1) == 0);
    assert(!j.Active());
    j.Reset();
    assert(j.Rebuffers() == 0 && j.Received() == 0);
    j.Begin(20);
    j.OnPacket(10);
    assert(j.WaitUs(20, 29) > 0);
    assert(j.WaitUs(30, 30) == 0);
    for (int i = 0; i < 10; ++i) {
        j.OnDrained(); j.OnPacket(1000 + i * 1000);
        assert(j.WaitUs(1000 + i * 1000, 80) == 0);
    }
    assert(j.TargetMs() == TtsJitterBuffer::kMaximumMs);
}
'''
        with tempfile.TemporaryDirectory() as path:
            path = pathlib.Path(path)
            (path / "test.cc").write_text(source)
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT / "main/audio"), str(path / "test.cc"),
                            "-o", str(path / "test")], check=True)
            subprocess.run([str(path / "test")], check=True)

    def test_voice_hard_stop_and_deferred_playback(self):
        code = (ROOT / "main/audio/player/stream_media_player.cc").read_text()
        entry = code[code.index("void StreamMediaPlayer::SetVoiceInteractionActive"):
                     code.index("void StreamMediaPlayer::PlayerTaskEntry")]
        self.assertIn("stop_requested_.store(true)", entry)
        self.assertIn("worker_lookup_cancel_requested_.store(true)", entry)
        self.assertIn("StreamPlayerState::Stopped", entry)
        self.assertNotIn("StreamPlayerState::Playing", entry)
        self.assertIn("if (!active || previous) return;", entry)
        self.assertIn("voice_interaction_paused_.load() || player_task_handle_", code)

    def test_build_rejects_missing_wakenet(self):
        with tempfile.TemporaryDirectory() as path:
            path = pathlib.Path(path)
            sdk = path / "sdkconfig"
            sdk.write_text('CONFIG_IDF_TARGET="esp32s3"\nCONFIG_USE_AFE_WAKE_WORD=y\nCONFIG_SR_WN_WN9_HILILI_TTS=y\n')
            result = subprocess.run(["python", str(ROOT / "scripts/build_default_assets.py"),
                "--sdkconfig", str(sdk), "--output", str(path / "assets.bin"),
                "--esp_sr_model_path", str(path / "missing"), "--noto_fonts_path", str(path)],
                capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("selected model files are missing", result.stdout)
            self.assertFalse((path / "assets.bin").exists())


if __name__ == "__main__":
    unittest.main()
