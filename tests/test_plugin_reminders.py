"""Plugin never-raise regression tests (M-22).

Run: python3 -m unittest tests.test_plugin_reminders
"""

import importlib.util
import os
import tempfile
import unittest
from pathlib import Path

_PLUGIN = (Path(__file__).resolve().parent.parent
           / "plugins/realmheart-companion/__init__.py")
_spec = importlib.util.spec_from_file_location("realmheart_companion", _PLUGIN)
plugin = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(plugin)


class ParseDueTsTests(unittest.TestCase):
    def test_inf_nan_bool_rejected_without_raising(self):
        self.assertIsNone(plugin._parse_due_ts({"due_ts": float("inf")}))
        self.assertIsNone(plugin._parse_due_ts({"due_ts": float("nan")}))
        self.assertIsNone(plugin._parse_due_ts({"due_ts": True}))
        self.assertIsNone(plugin._parse_due_ts({"due_ts": "tomorrow"}))

    def test_valid_values_still_parse(self):
        self.assertEqual(plugin._parse_due_ts({"due_ts": 1700000000}), 1700000000)
        self.assertEqual(plugin._parse_due_ts({"due_ts": 1700000000.9}), 1700000000)
        self.assertIsNotNone(plugin._parse_due_ts({"due": "2030-01-01T10:00:00"}))


class ReminderHandlerTests(unittest.TestCase):
    def test_add_with_inf_due_is_clean_error(self):
        out = plugin._reminder_add({"title": "x", "due_ts": float("inf")})
        self.assertTrue(out.startswith("Error: reminder_add needs due_ts"))

    def test_unwritable_store_is_bounded_error_not_exception(self):
        with tempfile.TemporaryDirectory() as temp:
            blocker = Path(temp) / "blocker"
            blocker.write_text("not a dir", encoding="utf-8")
            old = os.environ.get("XDG_CONFIG_HOME")
            os.environ["XDG_CONFIG_HOME"] = str(blocker)  # parent mkdir must fail
            try:
                out = plugin._reminder_add({"title": "x", "due_ts": 1700000000})
                self.assertTrue(out.startswith("Error:"), out)
                out2 = plugin._reminder_delete({"id": "rem-whatever"})
                self.assertTrue(out2.startswith("Error:"), out2)
            finally:
                if old is None:
                    os.environ.pop("XDG_CONFIG_HOME", None)
                else:
                    os.environ["XDG_CONFIG_HOME"] = old


if __name__ == "__main__":
    unittest.main()
