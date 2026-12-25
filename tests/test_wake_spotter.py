"""Unit tests for the companion wake-spotter helper's matcher logic.

Run: python3 -m unittest tests.test_wake_spotter
     (from the repo root; not registered in ctest, matching the
     proactivity/installer Python suites' manual-discover convention)
"""

import array
import importlib.util
import math
import unittest
from pathlib import Path

_HELPER = Path(__file__).resolve().parent.parent / "assets/companion/wake_spotter.py"
_spec = importlib.util.spec_from_file_location("wake_spotter", _HELPER)
wake_spotter = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(wake_spotter)


class PhraseMatcherTests(unittest.TestCase):
    def test_default_phrase_matchers(self):
        targets, greetings = wake_spotter.phrase_matchers("Hey Assistant")
        self.assertIn("assistant", targets)
        self.assertIn("hey", greetings)

    def test_exact_wake_fires(self):
        targets, greetings = wake_spotter.phrase_matchers("Hey Assistant")
        self.assertTrue(wake_spotter.window_matches("hey assistant what time is it", targets, greetings))

    def test_asr_variant_fires(self):
        targets, greetings = wake_spotter.phrase_matchers("Hey Assistant")
        self.assertTrue(wake_spotter.window_matches("hello hellum", targets, greetings))

    def test_target_first_fires_without_greeting(self):
        targets, greetings = wake_spotter.phrase_matchers("Hey Hermes")
        self.assertTrue(wake_spotter.window_matches("hermes open the_trunk", targets, greetings))

    def test_m18_no_lumish_prefix_false_positives(self):
        # Regression: "hey here..." must NOT false-wake for "Hey Hermes"
        # (shared 3-letter prefix "her"), and a greeting+same-prefix
        # token must not fire for "Hey Assistant" either.
        targets, greetings = wake_spotter.phrase_matchers("Hey Hermes")
        self.assertFalse(wake_spotter.window_matches("hey here come here", targets, greetings))
        targets, greetings = wake_spotter.phrase_matchers("Hey Assistant")
        self.assertFalse(wake_spotter.window_matches("hello luggage rack", targets, greetings))

    def test_no_target_no_match(self):
        targets, greetings = wake_spotter.phrase_matchers("Hey Assistant")
        self.assertFalse(wake_spotter.window_matches("hey there friend", targets, greetings))
        self.assertFalse(wake_spotter.window_matches("", targets, greetings))


class EnergyGateTests(unittest.TestCase):
    """M-14 duty-cycle gate: silence never reaches the server."""

    def _tone(self, amplitude: int, seconds: float = 1.0) -> array.array:
        n = int(wake_spotter.SAMPLE_RATE * seconds)
        return array.array(
            "h",
            (int(amplitude * math.sin(2 * math.pi * 220 * i / wake_spotter.SAMPLE_RATE))
             for i in range(n)))

    def test_silence_gate_closed(self):
        silence = array.array("h", bytes(2 * wake_spotter.SAMPLE_RATE))
        self.assertEqual(wake_spotter.window_rms(silence), 0.0)
        self.assertFalse(wake_spotter.energy_gate_open(silence))

    def test_loud_tone_gate_open(self):
        tone = self._tone(12000)
        self.assertGreater(wake_spotter.window_rms(tone), 0.2)
        self.assertTrue(wake_spotter.energy_gate_open(tone))

    def test_quiet_but_real_speech_level_open(self):
        # Constant 1000 (~-30 dBFS RMS) is quiet speech level — must pass.
        quiet = array.array("h", [1000] * wake_spotter.SAMPLE_RATE)
        self.assertAlmostEqual(wake_spotter.window_rms(quiet), 1000 / 32768, places=5)
        self.assertTrue(wake_spotter.energy_gate_open(quiet))

    def test_near_silence_gate_closed(self):
        # Constant 50 (~-56 dBFS) is below the conservative floor.
        faint = array.array("h", [50] * wake_spotter.SAMPLE_RATE)
        self.assertFalse(wake_spotter.energy_gate_open(faint))

    def test_empty_window_closed(self):
        self.assertFalse(wake_spotter.energy_gate_open(array.array("h")))


class BacklogDropTests(unittest.TestCase):
    """Starvation drop: pre-conversation ring audio must not replay."""

    def test_drop_after_long_starvation_with_backlog(self):
        self.assertTrue(
            wake_spotter.should_drop_backlog(now=100.0, last_read_at=90.0,
                                             total=50000, processed_until=16000))

    def test_no_drop_while_feed_is_live(self):
        self.assertFalse(
            wake_spotter.should_drop_backlog(now=100.0, last_read_at=99.5,
                                             total=50000, processed_until=16000))

    def test_no_drop_without_backlog(self):
        self.assertFalse(
            wake_spotter.should_drop_backlog(now=100.0, last_read_at=90.0,
                                             total=16000, processed_until=16000))
        self.assertFalse(
            wake_spotter.should_drop_backlog(now=100.0, last_read_at=90.0,
                                             total=10000, processed_until=16000))


if __name__ == "__main__":
    unittest.main()
