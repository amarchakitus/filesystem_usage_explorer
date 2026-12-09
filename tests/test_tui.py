"""Behavioral tests for the interactive TUI (`fue --tui`) over a real PTY."""

from __future__ import annotations

import tempfile
import unittest
from pathlib import Path

from tests.helpers import FueTestCase, PtySession, fue_has_tui_support, write_file


def _skip_if_no_tui() -> bool:
    with tempfile.TemporaryDirectory(prefix="fue_tui_probe_") as tmp:
        return not fue_has_tui_support(Path(tmp))


@unittest.skipIf(_skip_if_no_tui(), "Binary was built with WITH_TUI=no")
class TestInteractiveTui(FueTestCase):
    def test_tui_renders_root_listing_and_quits_cleanly(self) -> None:
        write_file(self.root / "alpha" / "a.bin", 32768)
        write_file(self.root / "topfile.txt", 4096)

        with PtySession(["--no-cache", "--tui", str(self.root)], tmpdir=self.cache_dir) as pty:
            screen = pty.wait_for("Enter open")
            self.assertIn("alpha/", screen)
            self.assertIn("topfile.txt", screen)
            self.assertIn("[sort: size]", screen)

            pty.send(b"q")
            self.assertEqual(pty.wait_exit(), 0)

    def test_tui_navigates_into_directory_loads_files_and_returns(self) -> None:
        write_file(self.root / "bigdir" / "inside_file.dat", 65536)
        write_file(self.root / "small.txt", 1024)

        with PtySession(["--no-cache", "--tui", str(self.root)], tmpdir=self.cache_dir) as pty:
            pty.wait_for("Enter open")

            # `bigdir/` is largest, so it starts selected at row 0. Enter it.
            pty.send(b"\r")
            inside = pty.wait_for("inside_file.dat")
            self.assertIn("..", inside)

            # Go back up to root with `h`.
            pty.send(b"h")
            back = pty.wait_for("small.txt")
            self.assertIn("bigdir/", back)

            pty.send(b"q")
            self.assertEqual(pty.wait_exit(), 0)

    def test_tui_switches_sort_modes(self) -> None:
        write_file(self.root / "dir_a" / "f1.bin", 32768)
        write_file(self.root / "dir_b" / "f2.bin", 4096)

        with PtySession(["--no-cache", "--tui", str(self.root)], tmpdir=self.cache_dir) as pty:
            pty.wait_for("Enter open")
            self.assertIn("[sort: size]", pty.text)

            pty.send(b"n")
            pty.wait_for("[sort: name]")

            pty.send(b"c")
            pty.wait_for("[sort: items]")

            pty.send(b"s")
            pty.wait_for("[sort: size]")

            pty.send(b"q")
            self.assertEqual(pty.wait_exit(), 0)

    def test_tui_info_and_help_popups_open_and_dismiss(self) -> None:
        write_file(self.root / "sample.bin", 8192)

        with PtySession(["--no-cache", "--tui", str(self.root)], tmpdir=self.cache_dir) as pty:
            pty.wait_for("Enter open")

            # Open info popup (`i`) and dismiss it.
            pty.send(b"i")
            info = pty.wait_for("press any key")
            self.assertIn("Info", info)
            self.assertIn("regular file", info)
            pty.send(b" ")
            pty.wait_until(
                lambda s: "press any key" not in s and "sample.bin" in s,
                description="Info popup to dismiss",
            )

            # Open help popup (`?`) and dismiss it.
            pty.send(b"?")
            help_box = pty.wait_for("Read-only:")
            self.assertIn("Help", help_box)
            pty.send(b" ")
            pty.wait_until(
                lambda s: "Read-only:" not in s and "sample.bin" in s,
                description="Help popup to dismiss",
            )

            pty.send(b"q")
            self.assertEqual(pty.wait_exit(), 0)

    def test_tui_largest_files_view_and_jump_to_directory(self) -> None:
        write_file(self.root / "deep" / "sub" / "giant.bin", 131072)
        write_file(self.root / "other" / "tiny.txt", 1024)

        with PtySession(["--no-cache", "--tui", str(self.root)], tmpdir=self.cache_dir) as pty:
            pty.wait_for("Enter open")

            # Open largest files view (`L`).
            pty.send(b"L")
            top_screen = pty.wait_for("deep/sub/giant.bin")
            self.assertIn("Largest files under", top_screen)

            # Press Enter to jump directly into `deep/sub` with `giant.bin` visible.
            pty.send(b"\r")
            jumped = pty.wait_until(
                lambda s: "Enter open" in s and "/deep/sub" in s,
                description="jump from largest-files view into /deep/sub",
            )
            self.assertIn("giant.bin", jumped)

            pty.send(b"q")
            self.assertEqual(pty.wait_exit(), 0)

    def test_tui_count_only_hides_sizes_and_defaults_to_item_sort(self) -> None:
        write_file(self.root / "many" / "a.txt", 16)
        write_file(self.root / "many" / "b.txt", 16)

        with PtySession(
            ["--count-only", "--tui", str(self.root)], tmpdir=self.cache_dir
        ) as pty:
            # Wait for the bottom status line so the full initial frame has rendered.
            screen = pty.wait_for("q quit")
            self.assertIn("(--count-only: no sizes)", screen)
            self.assertIn("[sort: items]", screen)
            self.assertIn("many/", screen)
            self.assertNotIn("Allocated", screen)

            pty.send(b"q")
            self.assertEqual(pty.wait_exit(), 0)


if __name__ == "__main__":
    unittest.main()
