"""Behavioral tests for the interactive TUI (`fue --tui`) over a real PTY."""

from __future__ import annotations

import pytest

from tests.conftest import FueEnv
from tests.helpers import write_file

pytestmark = pytest.mark.usefixtures("require_tui")


def test_tui_renders_root_listing_and_quits_cleanly(fue: FueEnv) -> None:
    write_file(fue.root / "alpha" / "a.bin", 32768)
    write_file(fue.root / "topfile.txt", 4096)

    with fue.pty(["--no-cache", "--tui", str(fue.root)]) as pty:
        screen = pty.wait_for("Enter open")
        assert "alpha/" in screen
        assert "topfile.txt" in screen
        assert "[sort: size]" in screen

        pty.send(b"q")
        assert pty.wait_exit() == 0


def test_tui_navigates_into_directory_loads_files_and_returns(fue: FueEnv) -> None:
    write_file(fue.root / "bigdir" / "inside_file.dat", 65536)
    write_file(fue.root / "small.txt", 1024)

    with fue.pty(["--no-cache", "--tui", str(fue.root)]) as pty:
        pty.wait_for("Enter open")

        # `bigdir/` is largest, so it starts selected at row 0. Enter it.
        pty.send(b"\r")
        inside = pty.wait_for("inside_file.dat")
        assert ".." in inside

        # Go back up to root with `h`.
        pty.send(b"h")
        back = pty.wait_for("small.txt")
        assert "bigdir/" in back

        pty.send(b"q")
        assert pty.wait_exit() == 0


def test_tui_switches_sort_modes(fue: FueEnv) -> None:
    write_file(fue.root / "dir_a" / "f1.bin", 32768)
    write_file(fue.root / "dir_b" / "f2.bin", 4096)

    with fue.pty(["--no-cache", "--tui", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        assert "[sort: size]" in pty.text

        pty.send(b"n")
        pty.wait_for("[sort: name]")

        pty.send(b"c")
        pty.wait_for("[sort: items]")

        pty.send(b"s")
        pty.wait_for("[sort: size]")

        pty.send(b"q")
        assert pty.wait_exit() == 0


def test_tui_info_and_help_popups_open_and_dismiss(fue: FueEnv) -> None:
    write_file(fue.root / "sample.bin", 8192)

    with fue.pty(["--no-cache", "--tui", str(fue.root)]) as pty:
        pty.wait_for("Enter open")

        # Open info popup (`i`) and dismiss it.
        pty.send(b"i")
        info = pty.wait_for("press any key")
        assert "Info" in info
        assert "regular file" in info
        pty.send(b" ")
        pty.wait_until(
            lambda s: "press any key" not in s and "sample.bin" in s,
            description="Info popup to dismiss",
        )

        # Open help popup (`?`) and dismiss it.
        pty.send(b"?")
        help_box = pty.wait_for("press any key")
        assert "Help" in help_box
        assert "Read-only mode:" in help_box
        pty.send(b" ")
        pty.wait_until(
            lambda s: "press any key" not in s and "sample.bin" in s,
            description="Help popup to dismiss",
        )

        pty.send(b"q")
        assert pty.wait_exit() == 0


def test_tui_largest_files_view_and_jump_to_directory(fue: FueEnv) -> None:
    write_file(fue.root / "deep" / "sub" / "giant.bin", 131072)
    write_file(fue.root / "other" / "tiny.txt", 1024)

    with fue.pty(["--no-cache", "--tui", str(fue.root)]) as pty:
        pty.wait_for("Enter open")

        # Open largest files view (`L`).
        pty.send(b"L")
        top_screen = pty.wait_for("Left/L back")
        assert "Largest files under" in top_screen
        assert "deep/sub/giant.bin" in top_screen

        # Press Enter to jump directly into `deep/sub` with `giant.bin` visible.
        pty.send(b"\r")
        jumped = pty.wait_until(
            lambda s: "Enter open" in s and "/deep/sub" in s,
            description="jump from largest-files view into /deep/sub",
        )
        assert "giant.bin" in jumped

        pty.send(b"q")
        assert pty.wait_exit() == 0


def test_tui_count_only_hides_sizes_and_defaults_to_item_sort(fue: FueEnv) -> None:
    write_file(fue.root / "many" / "a.txt", 16)
    write_file(fue.root / "many" / "b.txt", 16)

    with fue.pty(["--count-only", "--tui", str(fue.root)]) as pty:
        # Wait for the bottom status line so the full initial frame has rendered.
        screen = pty.wait_for("q quit")
        assert "(--count-only: no sizes)" in screen
        assert "[sort: items]" in screen
        assert "many/" in screen
        assert "Allocated" not in screen

        pty.send(b"q")
        assert pty.wait_exit() == 0
