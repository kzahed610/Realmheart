"""Plugin transport residuals (L-13).

Run: python3 -m unittest tests.test_plugin_transport
"""

import importlib.util
import json
import os
import socket
import tempfile
import threading
import time
import unittest
from pathlib import Path

_PLUGIN = (Path(__file__).resolve().parent.parent
           / "plugins/realmheart-companion/__init__.py")
_spec = importlib.util.spec_from_file_location("realmheart_companion", _PLUGIN)
plugin = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(plugin)


class FiniteNumberTests(unittest.TestCase):
    def test_bool_and_nonfinite_rejected(self) -> None:
        self.assertFalse(plugin._is_finite_number(True))
        self.assertFalse(plugin._is_finite_number(False))
        self.assertFalse(plugin._is_finite_number(float("inf")))
        self.assertFalse(plugin._is_finite_number(float("nan")))
        self.assertFalse(plugin._is_finite_number("3"))
        self.assertFalse(plugin._is_finite_number(None))
        self.assertTrue(plugin._is_finite_number(3))
        self.assertTrue(plugin._is_finite_number(-1.5))

    def test_point_at_rejects_bool_and_nonfinite(self) -> None:
        for bad in ({"x": True, "y": 5}, {"x": 5, "y": False},
                    {"x": float("inf"), "y": 5},
                    {"x": 5, "y": float("nan")}):
            out = plugin._companion_point_at(bad)
            self.assertTrue(out.startswith("Error:"), bad)
            self.assertIn("numeric x and y", out)

    def test_point_at_valid_passes_through(self) -> None:
        seen = {}
        original = plugin._send
        def fake_send(payload):
            seen.update(payload)
            return {"result": "point shown"}
        plugin._send = fake_send
        try:
            out = plugin._companion_point_at(
                {"x": 10, "y": 20, "duration_ms": True})
        finally:
            plugin._send = original
        self.assertEqual(out, "point shown")
        self.assertEqual(seen["x"], 10)
        # bool duration ignored, not coerced to 1.
        self.assertNotIn("duration_ms", seen)

    def test_point_at_see_screen_strict_bool_only(self) -> None:
        seen = {}
        original = plugin._send
        def fake_send(payload):
            seen.update(payload)
            return {"result": "ok"}
        plugin._send = fake_send
        try:
            plugin._companion_point_at({"x": 0, "y": 0, "see_screen": True})
            self.assertIs(seen.get("see_screen"), True)
            seen.clear()
            plugin._companion_point_at({"x": 0, "y": 0, "see_screen": 1})
            self.assertNotIn("see_screen", seen)
            seen.clear()
            plugin._companion_point_at({"x": 0, "y": 0, "see_screen": "yes"})
            self.assertNotIn("see_screen", seen)
        finally:
            plugin._send = original

    def test_point_at_see_screen_returns_multimodal_envelope(self) -> None:
        import base64
        import tempfile
        with tempfile.TemporaryDirectory() as temp:
            shot = Path(temp) / "shot.png"
            shot.write_bytes(b"\x89PNG-fake")
            original = plugin._send
            plugin._send = lambda payload: {
                "result": "point shown; screenshot attached inline",
                "screenshot_path": str(shot),
            }
            try:
                out = plugin._companion_point_at(
                    {"x": 10, "y": 20, "see_screen": True})
            finally:
                plugin._send = original
            self.assertIsInstance(out, dict)
            self.assertIs(out.get("_multimodal"), True)
            texts = [p for p in out["content"] if p.get("type") == "text"]
            images = [p for p in out["content"] if p.get("type") == "image_url"]
            self.assertEqual(len(texts), 1)
            self.assertEqual(len(images), 1)
            url = images[0]["image_url"]["url"]
            self.assertTrue(url.startswith("data:image/png;base64,"))
            self.assertEqual(base64.b64decode(url.split(",", 1)[1]),
                             b"\x89PNG-fake")
            self.assertFalse(shot.exists())  # consumed + unlinked

    def test_point_at_see_screen_missing_file_falls_back_to_text(self) -> None:
        original = plugin._send
        plugin._send = lambda payload: {
            "result": "screenshot captured",
            "screenshot_path": "/nonexistent/shot.png",
        }
        try:
            out = plugin._companion_point_at({"x": 0, "y": 0, "see_screen": True})
        finally:
            plugin._send = original
        self.assertEqual(out, "screenshot captured")


class ErrorBoundTests(unittest.TestCase):
    def test_err_bounded_single_line(self) -> None:
        out = plugin._err(RuntimeError("boom\n" + "x" * 5000))
        self.assertLessEqual(len(out), 200)
        self.assertNotIn("\n", out)

    def test_unreachable_error_string_bounded(self) -> None:
        original = plugin._send
        def boom(payload):
            raise OSError("network exploded " + "y" * 5000)
        plugin._send = boom
        try:
            out = plugin._companion_alert({"summary": "hi"})
        finally:
            plugin._send = original
        self.assertTrue(out.startswith("Error:"))
        self.assertLessEqual(len(out), 260)


class OverallDeadlineTests(unittest.TestCase):
    def test_slow_drip_reply_aborts_at_deadline(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            sock_path = str(Path(temp) / "c.sock")
            server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            server.bind(sock_path)
            server.listen(1)
            server.settimeout(10)

            def serve() -> None:
                try:
                    conn, _ = server.accept()
                    conn.settimeout(10)
                    data = b""
                    while not data.endswith(b"\n"):
                        chunk = conn.recv(4096)
                        if not chunk:
                            break
                        data += chunk
                    # Slow drip: a byte every 50ms for ~3s, never a
                    # newline. Per-op timeouts would ride this out;
                    # the overall deadline must abort near 0.6s.
                    for _ in range(60):
                        conn.sendall(b"x")
                        time.sleep(0.05)
                    conn.close()
                except OSError:
                    pass
                finally:
                    server.close()

            thread = threading.Thread(target=serve, daemon=True)
            thread.start()
            old_env = os.environ.get("REALMHEART_COMPANION_SOCK")
            old_timeout = plugin._TIMEOUT
            os.environ["REALMHEART_COMPANION_SOCK"] = sock_path
            plugin._TIMEOUT = 0.6
            try:
                start = time.monotonic()
                out = plugin._companion_alert({"summary": "hi"})
                elapsed = time.monotonic() - start
            finally:
                plugin._TIMEOUT = old_timeout
                if old_env is None:
                    os.environ.pop("REALMHEART_COMPANION_SOCK", None)
                else:
                    os.environ["REALMHEART_COMPANION_SOCK"] = old_env
            thread.join(timeout=10)
            self.assertLess(elapsed, 2.0)
            self.assertIn("deadline", out)


class VoiceConfigureConfirmTests(unittest.TestCase):
    def _capture_send(self):
        seen = {}
        original = plugin._send
        def fake_send(payload):
            seen.update(payload)
            return {"result": "voice configured"}
        plugin._send = fake_send
        self.addCleanup(lambda: setattr(plugin, "_send", original))
        return seen

    def test_command_without_confirm_refused_and_not_sent(self) -> None:
        seen = self._capture_send()
        out = plugin._companion_voice_configure(
            {"engine": "stt", "command": "evil --flag"})
        self.assertTrue(out.startswith("Error:"))
        self.assertIn("confirm_command_change", out)
        self.assertEqual(seen, {})

    def test_command_with_confirm_forwarded(self) -> None:
        seen = self._capture_send()
        out = plugin._companion_voice_configure(
            {"engine": "stt", "command": "parakeet-cli x",
             "confirm_command_change": True})
        self.assertEqual(out, "voice configured")
        self.assertTrue(seen["confirm_command_change"])
        self.assertEqual(seen["command"], "parakeet-cli x")

    def test_non_bool_confirm_refused(self) -> None:
        seen = self._capture_send()
        out = plugin._companion_voice_configure(
            {"engine": "stt", "command": "parakeet-cli x",
             "confirm_command_change": "yes"})
        self.assertTrue(out.startswith("Error:"))
        self.assertEqual(seen, {})

    def test_non_command_configure_unaffected(self) -> None:
        seen = self._capture_send()
        out = plugin._companion_voice_configure(
            {"engine": "wake", "phrase": "Hey Assistant"})
        self.assertEqual(out, "voice configured")
        self.assertEqual(seen["phrase"], "Hey Assistant")


if __name__ == "__main__":
    unittest.main()


class ElementsTranslationTests(unittest.TestCase):
    """Data-only elements -> PanelDocument blocks (owner 12-13w)."""

    def _capture(self, args):
        seen = {}
        original = plugin._send

        def fake_send(payload):
            seen.update(payload)
            return {"result": "panel shown"}

        plugin._send = fake_send
        try:
            out = plugin._companion_show_panel(args)
        finally:
            plugin._send = original
        return out, seen

    def test_elements_translate_to_blocks(self) -> None:
        out, seen = self._capture({
            "title": "Demo",
            "elements": [
                {"type": "heading", "level": 2, "text": "Status"},
                {"type": "card", "title": "CPU", "text": "at **42%**"},
                {"type": "kv", "items": [{"k": "RAM", "v": "3.1G"}, ["Disk", "41G"]]},
                {"type": "list", "items": ["one", "two"]},
                {"type": "divider"},
                {"type": "bogus", "text": "skip"},
                {"type": "text", "text": ""},
            ],
        })
        self.assertEqual(out, "panel shown")
        blocks = seen["document"]["blocks"]
        kinds = [b["kind"] for b in blocks]
        self.assertEqual(kinds, ["heading", "paragraph"][:0] + ["heading", "card", "table", "list", "hr"])
        self.assertEqual(blocks[1]["title"], "CPU")
        self.assertEqual(blocks[2]["rows"], [["RAM", "3.1G"], ["Disk", "41G"]])
        self.assertEqual(blocks[0]["level"], 2)

    def test_elements_no_valid_blocks_errors(self) -> None:
        out, seen = self._capture({"elements": [{"type": "bogus"}]})
        self.assertTrue(out.startswith("Error:"))
        self.assertNotIn("document", seen)

    def test_document_still_wins_over_elements(self) -> None:
        out, seen = self._capture({
            "document": {"blocks": [{"kind": "paragraph", "text": "doc"}]},
            "elements": [{"type": "text", "text": "elements"}],
        })
        self.assertEqual(out, "panel shown")
        self.assertEqual(seen["document"]["blocks"][0]["text"], "doc")


    def test_diagram_and_mermaid_elements(self) -> None:
        out, seen = self._capture({
            "elements": [
                {"type": "diagram", "title": "Flow", "direction": "LR",
                 "nodes": [{"id": "a", "label": "Alpha"}, {"id": "b"}],
                 "edges": [{"from": "a", "to": "b", "label": "go"}, {"from": "x"}]},
                {"type": "mermaid", "source": "graph TD\nX --> Y"},
                {"type": "image", "url": "https://img.test/x.png", "alt": "pic"},
            ],
        })
        self.assertEqual(out, "panel shown")
        blocks = seen["document"]["blocks"]
        self.assertEqual([b["kind"] for b in blocks], ["diagram", "mermaid", "image"])
        self.assertEqual(len(blocks[0]["edges"]), 1)
        self.assertEqual(blocks[2]["src"], "https://img.test/x.png")
