"""Unit tests for the companion wake-spotter helper's matcher logic.

Run: python3 -m unittest tests.test_wake_spotter
     (from the repo root; not registered in ctest, matching the
     proactivity/installer Python suites' manual-discover convention)
"""

import importlib.util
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


if __name__ == "__main__":
    unittest.main()
