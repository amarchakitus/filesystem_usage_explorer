"""Behavioral tests for the interactive TUI (`fue --tui`) over a real PTY."""

from __future__ import annotations

import re
import shutil

import pytest

from tests.conftest import FueEnv
from tests.helpers import parse_csv_rows, write_file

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


def test_tui_defaults_to_current_working_directory(fue: FueEnv) -> None:
    write_file(fue.root / "cwd_dir" / "a.bin", 32768)
    write_file(fue.root / "cwd_file.txt", 4096)

    with fue.pty(["--no-cache", "--tui"], cwd=fue.root) as pty:
        screen = pty.wait_for("Enter open")
        assert str(fue.root.resolve()) in screen
        assert "cwd_dir/" in screen
        assert "cwd_file.txt" in screen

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


def test_tui_rescan_highlighted_dir_updates_subtree_totals_top_and_cache(fue: FueEnv) -> None:
    write_file(fue.root / "alpha" / "a.bin", 8192)
    write_file(fue.root / "beta" / "b.bin", 16384)

    with fue.pty(["--tui", "-j", "4", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        # Sort by name, then jump to row 0 (`alpha/`).
        pty.send(b"n")
        pty.wait_for("[sort: name]")
        pty.send(b"g")

        # Mutate both `alpha` and `beta` on disk while the TUI is running,
        # then press `r` ONLY on `alpha/`.
        write_file(fue.root / "alpha" / "nested" / "huge.bin", 131072)
        write_file(fue.root / "beta" / "unseen.bin", 65536)

        pty.send(b"r")
        pty.wait_for("Rescanned alpha/")

        # Enter `alpha/` — newly discovered `nested/` subdir must appear.
        pty.send(b"\r")
        inside_alpha = pty.wait_for("nested/")
        assert "a.bin" in inside_alpha

        # Largest files view (`L`) must include `alpha/nested/huge.bin` and NOT `beta/unseen.bin`.
        pty.send(b"L")
        top_screen = pty.wait_for("Left/L back")
        assert "alpha/nested/huge.bin" in top_screen
        assert "beta/unseen.bin" not in top_screen

        pty.send(b"q")
        assert pty.wait_exit() == 0

    # Quitting after a rescan refreshes the on-disk v2 cache with the updated totals.
    cached = fue.run(["--csv", str(fue.root)])
    assert cached.returncode == 0
    assert "Cache hit" in cached.stderr
    row = parse_csv_rows(cached.stdout)[0]
    # 3 reg files known to the rescanned tree: alpha/a.bin, alpha/nested/huge.bin, beta/b.bin
    assert int(row["reg_files"]) == 3


def test_tui_rescan_current_dir_with_uppercase_R_and_count_only(fue: FueEnv) -> None:
    write_file(fue.root / "dir_a" / "f1.txt", 16)

    with fue.pty(["--count-only", "--tui", "-j", "4", str(fue.root)]) as pty:
        pty.wait_for("q quit")
        # Enter `dir_a/`.
        pty.send(b"\r")
        pty.wait_for("f1.txt")

        # Add 3 files + a subdir with 1 file inside `dir_a/` and press `R`.
        for name in ("f2.txt", "f3.txt", "f4.txt"):
            write_file(fue.root / "dir_a" / name, 16)
        write_file(fue.root / "dir_a" / "sub" / "f5.txt", 16)

        pty.send(b"R")
        rescanned = pty.wait_for("Rescanned dir_a/ (6 items)")
        assert "sub/" in rescanned
        assert "f4.txt" in rescanned

        pty.send(b"q")
        assert pty.wait_exit() == 0


def test_tui_rescan_externally_deleted_dir_removes_it_from_view(fue: FueEnv) -> None:
    gone = fue.root / "aaa_gone"
    write_file(gone / "old.bin", 16384)
    write_file(fue.root / "zzz_stay" / "keep.bin", 8192)

    with fue.pty(["--no-cache", "--tui", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        pty.send(b"n")
        pty.wait_for("[sort: name]")

        shutil.rmtree(gone)
        pty.send(b"r")
        screen = pty.wait_for("no longer exists (removed from view)")
        listing = "\n".join(screen.splitlines()[:-1])
        assert "aaa_gone/" not in listing
        assert "zzz_stay/" in listing

        pty.send(b"q")
        assert pty.wait_exit() == 0


def test_tui_rescan_on_regular_file_shows_hint(fue: FueEnv) -> None:
    write_file(fue.root / "only_file.txt", 4096)

    with fue.pty(["--no-cache", "--tui", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        pty.send(b"r")
        pty.wait_for("Highlight a directory to rescan (or press R to rescan current dir).")

        pty.send(b"q")
        assert pty.wait_exit() == 0


def test_tui_rescan_clears_marks_inside_rescanned_dir_only(fue: FueEnv) -> None:
    write_file(fue.root / "dir_a" / "a.bin", 8192)
    write_file(fue.root / "dir_b" / "b.bin", 16384)

    with fue.pty(["--no-cache", "--tui", "--allow-delete", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        pty.send(b"n")
        pty.wait_for("[sort: name]")
        pty.send(b"g")

        # Mark both `dir_a/` and `dir_b/`.
        pty.send(b" ")
        pty.wait_for("[marked: 1")
        pty.send(b"j")
        pty.send(b" ")
        pty.wait_for("[marked: 2")

        # Move back to `dir_a/` and rescan it: its mark is cleared, `dir_b/` stays marked.
        pty.send(b"k")
        pty.send(b"r")
        screen = pty.wait_for("cleared 1 mark(s)")
        assert "[marked: 1" in screen

        pty.send(b"q")
        assert pty.wait_exit() == 0


def _has_ansi_color_sgr(raw: str) -> bool:
    """Return True if raw PTY output contains any ANSI foreground/background color SGR code."""
    for match in re.finditer(r"\x1b\[([0-9;]*)m", raw):
        params = [int(p) for p in match.group(1).split(";") if p.isdigit()]
        if any(30 <= p <= 38 or 40 <= p <= 48 or 90 <= p <= 97 or 100 <= p <= 107 for p in params):
            return True
    return False


def test_tui_emits_colors_on_color_terminal_and_respects_no_color(fue: FueEnv) -> None:
    write_file(fue.root / "big_dir" / "huge.bin", 65536)
    write_file(fue.root / "small.txt", 1024)
    (fue.root / "link_a").symlink_to("small.txt")

    with fue.pty(
        ["--no-cache", "--tui", str(fue.root)],
        extra_env={"TERM": "xterm-256color"},
    ) as pty:
        screen = pty.wait_for("Enter open")
        assert "big_dir/" in screen
        assert _has_ansi_color_sgr(pty.raw)
        pty.send(b"q")
        assert pty.wait_exit() == 0

    with fue.pty(
        ["--no-cache", "--tui", str(fue.root)],
        extra_env={"TERM": "xterm-256color", "NO_COLOR": "1"},
    ) as pty:
        screen = pty.wait_for("Enter open")
        assert "big_dir/" in screen
        assert not _has_ansi_color_sgr(pty.raw)
        pty.send(b"q")
        assert pty.wait_exit() == 0
