"""Behavioral and safety tests for interactive TUI deletion.

ALL fixtures in this module are synthetic files created strictly inside pytest's
isolated per-test temporary directory (`fue.sandbox` / `fue.root`).
"""

from __future__ import annotations

import pytest

from tests.conftest import FueEnv
from tests.helpers import parse_csv_rows, write_file

pytestmark = pytest.mark.usefixtures("require_tui")


def test_tui_is_read_only_without_allow_delete(fue: FueEnv) -> None:
    target = write_file(fue.root / "protected.bin", 16384)

    with fue.pty(["--no-cache", "--tui", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        for key in (b" ", b"d", b"M", b"\t", b"D", b"\x12"):
            pty.send(key)
            screen = pty.wait_for("Read-only mode: press W to unlock deletion")
            assert "Marked for deletion" not in screen
            assert "CONFIRM PERMANENT DELETION" not in screen
            assert "[marked:" not in screen

        pty.send(b"q")
        assert pty.wait_exit() == 0

    assert target.exists()


def test_unlock_deletion_mode_cancelled_stays_read_only(fue: FueEnv) -> None:
    target = write_file(fue.root / "still_protected.bin", 16384)

    with fue.pty(["--no-cache", "--tui", str(fue.root)]) as pty:
        pty.wait_for("Enter open")

        # Cancel unlock with Esc.
        pty.send(b"W")
        pty.wait_for("Type 'yes'")
        pty.send(b"\x1b")
        pty.wait_for("Staying in read-only mode")

        # Cancel unlock with wrong input.
        pty.send(b"W")
        pty.wait_for("Type 'yes'")
        pty.send(b"no\r")
        pty.wait_for("Staying in read-only mode")

        # Marking must still be disabled.
        pty.send(b" ")
        pty.wait_for("Read-only mode: press W to unlock deletion")

        pty.send(b"q")
        assert pty.wait_exit() == 0

    assert target.exists()


def test_unlock_deletion_mode_mid_session_allows_mark_and_delete(fue: FueEnv) -> None:
    victim = write_file(fue.root / "unlocked_delete.bin", 32768)
    survivor = write_file(fue.root / "keep.bin", 4096)

    # Start WITHOUT --allow-delete (read-only by default).
    with fue.pty(["--no-cache", "--tui", str(fue.root)]) as pty:
        pty.wait_for("Enter open")

        # Unlock deletion mode after confirmation.
        pty.send(b"W")
        modal = pty.wait_for("Type 'yes'")
        assert "ENABLE DELETION MODE" in modal
        pty.send(b"yes\r")
        pty.wait_for("Deletion mode enabled")

        # Now mark, review, and confirm deletion of `unlocked_delete.bin`.
        pty.send(b" ")
        pty.wait_for("[marked: 1")
        pty.send(b"M")
        pty.wait_for("D/Ctrl-R delete marked")
        pty.send(b"D")
        pty.wait_for("Type 'yes'")
        pty.send(b"yes\r")
        pty.wait_for("Deleted 1 marked item(s)")

        pty.send(b"q")
        assert pty.wait_exit() == 0

    assert not victim.exists()
    assert survivor.exists()


def test_relock_read_only_mode_with_W_clears_marks(fue: FueEnv) -> None:
    target = write_file(fue.root / "keep_me.bin", 16384)

    with fue.pty(["--no-cache", "--tui", "--allow-delete", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        pty.send(b" ")
        pty.wait_for("[marked: 1")

        # Pressing W while unlocked immediately returns to read-only and clears marks.
        pty.send(b"W")
        screen = pty.wait_for("Returned to read-only mode")
        assert "[marked:" not in screen

        # Marking is now blocked again.
        pty.send(b" ")
        pty.wait_for("Read-only mode: press W to unlock deletion")

        pty.send(b"q")
        assert pty.wait_exit() == 0

    assert target.exists()


def test_marking_and_quitting_does_not_delete_anything(fue: FueEnv) -> None:
    target = write_file(fue.root / "keep_me.bin", 16384)

    with fue.pty(["--no-cache", "--tui", "--allow-delete", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        pty.send(b" ")
        pty.wait_for("[marked: 1")

        pty.send(b"q")
        assert pty.wait_exit() == 0

    assert target.exists()
    assert target.stat().st_size == 16384


def test_delete_key_outside_marked_view_never_deletes_or_prompts(fue: FueEnv) -> None:
    target = write_file(fue.root / "safe.bin", 16384)

    with fue.pty(["--no-cache", "--tui", "--allow-delete", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        # Mark the file, then press D and Ctrl-R from the normal directory view.
        pty.send(b" ")
        pty.wait_for("[marked: 1")

        pty.send(b"D")
        screen = pty.wait_for("Press M (or Tab) to review")
        assert "CONFIRM PERMANENT DELETION" not in screen

        pty.send(b"\x12")  # Ctrl-R
        screen = pty.wait_for("Press M (or Tab) to review")
        assert "CONFIRM PERMANENT DELETION" not in screen

        pty.send(b"q")
        assert pty.wait_exit() == 0

    assert target.exists()


def test_cancelling_confirmation_with_escape_preserves_files(fue: FueEnv) -> None:
    target = write_file(fue.root / "precious.bin", 16384)

    with fue.pty(["--no-cache", "--tui", "--allow-delete", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        pty.send(b" ")
        pty.wait_for("[marked: 1")

        pty.send(b"M")
        pty.wait_for("D/Ctrl-R delete marked")

        pty.send(b"D")
        pty.wait_for("Type 'yes'")

        pty.send(b"\x1b")  # Esc
        pty.wait_for("Deletion cancelled")

        pty.send(b"q")
        assert pty.wait_exit() == 0

    assert target.exists()


@pytest.mark.parametrize("bad_input", ["", "y", "ye", "YES", "no"])
def test_wrong_confirmation_input_cancels_safely(fue: FueEnv, bad_input: str) -> None:
    target = write_file(fue.root / "still_here.bin", 16384)

    with fue.pty(["--no-cache", "--tui", "--allow-delete", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        pty.send(b"d")
        pty.wait_for("[marked: 1")

        pty.send(b"\t")  # Tab opens Marked review view
        pty.wait_for("D/Ctrl-R delete marked")

        pty.send(b"\x12")  # Ctrl-R opens confirmation modal
        pty.wait_for("Type 'yes'")

        pty.send((bad_input + "\r").encode("ascii"))
        pty.wait_for("Deletion cancelled")

        pty.send(b"q")
        assert pty.wait_exit() == 0

    assert target.exists()


def test_confirmed_single_file_deletion_removes_only_marked_file_and_updates_cache(
    fue: FueEnv,
) -> None:
    victim = write_file(fue.root / "delete_me.bin", 65536)
    survivor = write_file(fue.root / "keep_me.bin", 4096)

    with fue.pty(["--no-cache", "--tui", "--allow-delete", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        # `delete_me.bin` is largest, so it starts selected at row 0.
        pty.send(b" ")
        pty.wait_for("[marked: 1")

        pty.send(b"M")
        marked_screen = pty.wait_for("D/Ctrl-R delete marked")
        assert "Marked for deletion under" in marked_screen
        assert "delete_me.bin" in marked_screen
        assert "keep_me.bin" not in marked_screen

        pty.send(b"D")
        confirm_screen = pty.wait_for("Type 'yes'")
        assert "CONFIRM PERMANENT DELETION" in confirm_screen
        assert "delete_me.bin" in confirm_screen

        pty.send(b"yes\r")
        pty.wait_for("Deleted 1 marked item(s)")

        # Returning to root shows `keep_me.bin` and no longer shows `delete_me.bin`.
        pty.send(b"M")
        back = pty.wait_for("Enter open")
        assert "keep_me.bin" in back
        assert "delete_me.bin" not in back

        pty.send(b"q")
        assert pty.wait_exit() == 0

    assert not victim.exists()
    assert survivor.exists()

    # The cache written on TUI exit must reflect the post-deletion count (1 file).
    cached = fue.run(["--csv", str(fue.root)])
    assert cached.returncode == 0, cached.stderr
    assert "Cache hit." in cached.stderr
    assert int(parse_csv_rows(cached.stdout)[0]["reg_files"]) == 1


def test_confirmed_directory_deletion_removes_subtree_and_preserves_siblings(fue: FueEnv) -> None:
    doomed_dir = fue.root / "old_run"
    write_file(doomed_dir / "nested" / "deep" / "a.bin", 65536)
    write_file(doomed_dir / "b.bin", 32768)
    safe_dir = fue.root / "good_run"
    safe_file = write_file(safe_dir / "keep.bin", 4096)

    with fue.pty(["--no-cache", "--tui", "--allow-delete", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        # `old_run/` is largest -> selected at row 0.
        pty.send(b" ")
        pty.wait_for("[marked: 1")

        pty.send(b"M")
        marked = pty.wait_for("D/Ctrl-R delete marked")
        assert "old_run/" in marked

        pty.send(b"D")
        pty.wait_for("Type 'yes'")
        pty.send(b"yes\r")
        pty.wait_for("Deleted 1 marked item(s)")

        pty.send(b"M")
        back = pty.wait_for("Enter open")
        assert "good_run/" in back
        assert "old_run/" not in back

        pty.send(b"q")
        assert pty.wait_exit() == 0

    assert not doomed_dir.exists()
    assert safe_file.exists()


def test_deleting_symlinks_to_external_directory_never_touches_target(fue: FueEnv) -> None:
    # Create an external directory outside `fue.root` (still inside pytest's tmp_path).
    external_dir = fue.sandbox / "external_precious"
    external_file = write_file(external_dir / "do_not_touch.txt", 4096)

    # Both a top-level symlink and a symlink nested inside a directory to be deleted.
    top_link = fue.root / "link_to_external"
    top_link.symlink_to(external_dir)
    marked_dir = fue.root / "dir_with_symlink"
    write_file(marked_dir / "local.bin", 32768)
    (marked_dir / "nested_link").symlink_to(external_dir)

    with fue.pty(["--no-cache", "--tui", "--allow-delete", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        # Mark row 0 (`dir_with_symlink/`) -> cursor advances to row 1 (`link_to_external`), mark it too.
        pty.send(b" ")
        pty.wait_for("[marked: 1")
        pty.send(b" ")
        pty.wait_for("[marked: 2")

        pty.send(b"M")
        pty.wait_for("D/Ctrl-R delete marked")
        pty.send(b"D")
        pty.wait_for("Type 'yes'")
        pty.send(b"yes\r")
        pty.wait_for("Deleted 2 marked item(s)")

        pty.send(b"q")
        assert pty.wait_exit() == 0

    assert not marked_dir.exists()
    assert not top_link.exists() and not top_link.is_symlink()
    # Critical invariant: the external target directory and its contents are untouched!
    assert external_dir.is_dir()
    assert external_file.exists()
    assert external_file.stat().st_size == 4096


def test_marking_parent_subsumes_child_marks_and_blocks_duplicate_child_mark(fue: FueEnv) -> None:
    write_file(fue.root / "folder" / "child.bin", 32768)

    with fue.pty(["--no-cache", "--tui", "--allow-delete", str(fue.root)]) as pty:
        pty.wait_for("Enter open")

        # Enter `folder/`, mark `child.bin` (row 1 after `..`).
        pty.send(b"\r")
        pty.wait_for("child.bin")
        pty.send(b"j")
        pty.send(b" ")
        pty.wait_for("[marked: 1")

        # Return to root and mark `folder/` — should subsume `folder/child.bin`, keeping count at 1.
        pty.send(b"h")
        pty.wait_for("folder/")
        pty.send(b" ")
        pty.wait_for("M review marked (1)")

        # Re-enter `folder/` and try to mark `child.bin` — rejected because parent is marked.
        pty.send(b"\r")
        pty.wait_for("child.bin")
        pty.send(b"j")
        pty.send(b" ")
        pty.wait_for("Already covered by a marked parent directory")

        pty.send(b"q")
        assert pty.wait_exit() == 0


def test_unmark_and_clear_all_in_marked_view(fue: FueEnv) -> None:
    f1 = write_file(fue.root / "first.bin", 65536)
    f2 = write_file(fue.root / "second.bin", 32768)

    with fue.pty(["--no-cache", "--tui", "--allow-delete", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        pty.send(b" ")
        pty.wait_for("[marked: 1")
        pty.send(b" ")
        pty.wait_for("[marked: 2")

        # Open Marked view and unmark `first.bin` (largest, row 0).
        pty.send(b"M")
        marked = pty.wait_for("D/Ctrl-R delete marked")
        assert "first.bin" in marked
        pty.send(b" ")
        pty.wait_until(
            lambda s: "first.bin" not in s and "second.bin" in s,
            description="first.bin to be unmarked",
        )

        # Confirm deletion -> only `second.bin` should be removed.
        pty.send(b"D")
        pty.wait_for("Type 'yes'")
        pty.send(b"yes\r")
        pty.wait_for("Deleted 1 marked item(s)")

        # Go back, mark `first.bin`, open Marked view, and test `C` (clear all).
        pty.send(b"M")
        back = pty.wait_for("Enter open")
        assert "first.bin" in back
        pty.send(b" ")
        pty.wait_for("M review marked (1)")
        pty.send(b"M")
        pty.wait_for("D/Ctrl-R delete marked")
        pty.send(b"C")
        pty.wait_for("Cleared all marked items")

        pty.send(b"q")
        assert pty.wait_exit() == 0

    assert f1.exists()
    assert not f2.exists()


def test_mark_from_largest_files_view_and_delete(fue: FueEnv) -> None:
    giant = write_file(fue.root / "deep" / "giant.bin", 131072)
    small = write_file(fue.root / "small.bin", 4096)

    with fue.pty(["--no-cache", "--tui", "--allow-delete", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        pty.send(b"L")
        top_screen = pty.wait_for("Left/L back")
        assert "deep/giant.bin" in top_screen

        # Mark `deep/giant.bin` directly from the Largest files view.
        pty.send(b" ")
        pty.wait_for("M marked (1)")

        # Open Marked view, confirm delete.
        pty.send(b"M")
        pty.wait_for("D/Ctrl-R delete marked")
        pty.send(b"D")
        pty.wait_for("Type 'yes'")
        pty.send(b"yes\r")
        pty.wait_for("Deleted 1 marked item(s)")

        # Verify `deep/giant.bin` is also pruned from `L` view.
        pty.send(b"L")
        top_after = pty.wait_for("Left/L back")
        assert "small.bin" in top_after
        assert "deep/giant.bin" not in top_after

        pty.send(b"q")
        assert pty.wait_exit() == 0

    assert not giant.exists()
    assert small.exists()


def test_cannot_mark_parent_dotdot_entry(fue: FueEnv) -> None:
    write_file(fue.root / "sub" / "item.bin", 4096)

    with fue.pty(["--no-cache", "--tui", "--allow-delete", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        pty.send(b"\r")
        pty.wait_for("item.bin")

        # Row 0 inside `sub/` is `..`.
        pty.send(b" ")
        pty.wait_for("Cannot mark '..'")

        pty.send(b"q")
        assert pty.wait_exit() == 0


def test_delete_in_count_only_mode_removes_file_and_invalidates_cache(fue: FueEnv) -> None:
    victim = write_file(fue.root / "remove_me.txt", 4096)
    survivor = write_file(fue.root / "keep_me.txt", 4096)

    # Seed a cache first (2 regular files).
    assert fue.run(["--csv", str(fue.root)]).returncode == 0
    assert list(fue.cache_dir.glob("fue_cache_*.bin"))

    with fue.pty(["--count-only", "--tui", "--allow-delete", str(fue.root)]) as pty:
        pty.wait_for("q quit")
        # Sort by name so `keep_me.txt` is row 0 and `remove_me.txt` is row 1.
        pty.send(b"n")
        pty.wait_for("[sort: name]")
        pty.send(b"j")
        pty.send(b" ")
        pty.wait_for("[marked: 1")

        pty.send(b"M")
        marked = pty.wait_for("D/Ctrl-R delete marked")
        assert "remove_me.txt" in marked
        pty.send(b"D")
        pty.wait_for("Type 'yes'")
        pty.send(b"yes\r")
        pty.wait_for("Deleted 1 marked item(s)")

        pty.send(b"q")
        assert pty.wait_exit() == 0

    assert not victim.exists()
    assert survivor.exists()
    # Stale cache must have been invalidated so next normal run rescans and sees 1 file.
    res = fue.run(["--csv", str(fue.root)])
    assert "Cache hit" not in res.stderr
    assert int(parse_csv_rows(res.stdout)[0]["reg_files"]) == 1


def test_permission_denied_during_delete_reports_error_cleanly(
    fue: FueEnv, require_non_root: None
) -> None:
    locked_parent = fue.root / "readonly_dir"
    trapped = write_file(locked_parent / "stuck.bin", 16384)
    # Remove write permission on `readonly_dir` so unlinking `stuck.bin` fails with EACCES.
    fue.chmod_temporarily(locked_parent, 0o500)

    with fue.pty(["--no-cache", "--tui", "--allow-delete", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        pty.send(b" ")
        pty.wait_for("[marked: 1")

        pty.send(b"M")
        marked = pty.wait_for("D/Ctrl-R delete marked")
        assert "readonly_dir/" in marked
        pty.send(b"D")
        pty.wait_for("Type 'yes'")
        pty.send(b"yes\r")

        err_popup = pty.wait_for("press any key")
        assert "Delete finished with errors" in err_popup
        assert "Permission denied" in err_popup

        # Dismiss error popup and quit cleanly.
        pty.send(b" ")
        pty.wait_until(
            lambda s: "press any key" not in s and "Deleted 0 entries; 1 failed" in s,
            description="error popup to dismiss",
        )
        pty.send(b"q")
        assert pty.wait_exit() == 0

    assert trapped.exists()


def test_parallel_flat_directory_batch_delete_removes_all_files(fue: FueEnv) -> None:
    """Deleting a large flat directory with -j 8 exercises parallel unlink batches."""
    flat = fue.root / "aaa_flat_many"
    flat.mkdir()
    num_files = 600
    for i in range(num_files):
        (flat / f"f_{i:04d}.dat").write_bytes(b"x")
    survivor = write_file(fue.root / "zzz_keep.txt", 128)

    with fue.pty(["--no-cache", "--tui", "--allow-delete", "-j", "8", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        pty.send(b"n")
        pty.wait_for("[sort: name]")
        pty.send(b" ")
        pty.wait_for("[marked: 1")

        pty.send(b"M")
        marked = pty.wait_for("D/Ctrl-R delete marked")
        assert "aaa_flat_many/" in marked
        pty.send(b"D")
        pty.wait_for("Type 'yes'")
        pty.send(b"yes\r")
        pty.wait_for(f"Deleted 1 marked item(s) ({num_files + 1} entries")

        pty.send(b"q")
        assert pty.wait_exit() == 0

    assert not flat.exists()
    assert survivor.exists()


def test_parallel_bushy_tree_delete_never_follows_embedded_symlinks(
    fue: FueEnv, tmp_path: Path
) -> None:
    """Parallel subtree deletion (-j 8) removes nested dirs/links without crossing symlinks."""
    outside = tmp_path / "outside_safe_target"
    outside_file = write_file(outside / "precious.dat", 4096)

    bushy = fue.root / "aaa_bushy"
    expected_entries = 1  # bushy itself
    for b in range(6):
        branch = bushy / f"b_{b}"
        for sub in range(4):
            leaf = branch / f"s_{sub}" / "deep"
            leaf.mkdir(parents=True)
            expected_entries += 2  # s_{sub} + deep
            for f in range(5):
                (leaf / f"chunk_{f}.bin").write_bytes(b"data")
                expected_entries += 1
        expected_entries += 1  # b_{b}
        (branch / "escape_link").symlink_to(outside)
        expected_entries += 1

    survivor = write_file(fue.root / "zzz_keep.txt", 128)

    with fue.pty(
        ["--no-cache", "--count-only", "--tui", "--allow-delete", "-j", "8", str(fue.root)]
    ) as pty:
        pty.wait_for("q quit")
        pty.send(b"n")
        pty.wait_for("[sort: name]")
        pty.send(b" ")
        pty.wait_for("[marked: 1")

        pty.send(b"M")
        marked = pty.wait_for("D/Ctrl-R delete marked")
        assert "aaa_bushy/" in marked
        pty.send(b"D")
        pty.wait_for("Type 'yes'")
        pty.send(b"yes\r")
        pty.wait_for(f"Deleted 1 marked item(s) ({expected_entries} entries removed)")

        pty.send(b"q")
        assert pty.wait_exit() == 0

    assert not bushy.exists()
    assert survivor.exists()
    assert outside.is_dir()
    assert outside_file.read_bytes() == b"\x00" * 4096 or outside_file.stat().st_size == 4096


def test_parallel_partial_permission_error_preserves_ancestors_and_removes_siblings(
    fue: FueEnv, require_non_root: None
) -> None:
    """In a parallel subtree delete, removable siblings are deleted while locked branch fails cleanly."""
    parent = fue.root / "aaa_mixed"
    good_a = write_file(parent / "good_a" / "ok1.bin", 4096)
    good_b = write_file(parent / "good_b" / "nested" / "ok2.bin", 4096)
    locked_dir = parent / "locked"
    trapped = write_file(locked_dir / "stuck.bin", 4096)
    fue.chmod_temporarily(locked_dir, 0o500)

    with fue.pty(["--no-cache", "--tui", "--allow-delete", "-j", "4", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        pty.send(b" ")
        pty.wait_for("[marked: 1")

        pty.send(b"M")
        marked = pty.wait_for("D/Ctrl-R delete marked")
        assert "aaa_mixed/" in marked
        pty.send(b"D")
        pty.wait_for("Type 'yes'")
        pty.send(b"yes\r")

        err_popup = pty.wait_for("press any key")
        assert "Delete finished with errors" in err_popup
        assert "Permission denied" in err_popup

        pty.send(b" ")
        pty.wait_until(
            lambda s: "press any key" not in s and "1 failed" in s,
            description="error popup to dismiss with failure count",
        )
        pty.send(b"q")
        assert pty.wait_exit() == 0

    assert not good_a.exists()
    assert not good_b.exists()
    assert not (parent / "good_a").exists()
    assert not (parent / "good_b").exists()
    assert trapped.exists()
    assert parent.is_dir()
