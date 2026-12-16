"""Behavioral tests for CLI flag parsing, help/version output, and validation."""

from __future__ import annotations

import pytest

from tests.conftest import FueEnv


def test_version_prints_fue_prefix_and_exits_zero(fue: FueEnv) -> None:
    res = fue.run(["--version"])
    assert res.returncode == 0
    assert res.stdout.startswith("fue ")
    assert res.stderr == ""


@pytest.mark.parametrize("flag", ["-h", "--help"])
def test_help_flags_print_usage_and_exit_zero(fue: FueEnv, flag: str) -> None:
    res = fue.run([flag])
    assert res.returncode == 0
    assert "Usage:" in res.stdout
    assert "--csv" in res.stdout
    assert "--count-only" in res.stdout
    assert res.stderr == ""


def test_missing_target_path_fails(fue: FueEnv) -> None:
    res = fue.run([])
    assert res.returncode != 0
    assert "Missing target path" in res.stderr


def test_multiple_target_paths_fails(fue: FueEnv) -> None:
    other = fue.sandbox / "other"
    other.mkdir()
    res = fue.run([str(fue.root), str(other)])
    assert res.returncode != 0
    assert "Multiple target paths" in res.stderr


def test_unknown_option_fails(fue: FueEnv) -> None:
    res = fue.run(["--definitely-not-a-flag", str(fue.root)])
    assert res.returncode != 0
    assert "Unknown option" in res.stderr


def test_nonexistent_path_fails(fue: FueEnv) -> None:
    res = fue.run([str(fue.root / "does_not_exist")])
    assert res.returncode != 0
    assert "Error resolving path" in res.stderr


def test_broken_symlink_as_target_fails(fue: FueEnv) -> None:
    broken = fue.root / "dangling"
    broken.symlink_to(fue.root / "missing_target")
    res = fue.run([str(broken)])
    assert res.returncode != 0
    assert "Error resolving path" in res.stderr


@pytest.mark.parametrize(
    "args",
    [
        ["-j"],
        ["-j", "0"],
        ["-j", "-2"],
        ["-j", "257"],
        ["--threads", "abc"],
    ],
    ids=["missing", "zero", "negative", "too-high", "non-int"],
)
def test_invalid_thread_counts_are_rejected(fue: FueEnv, args: list[str]) -> None:
    full_args = args if len(args) == 1 else [*args, str(fue.root)]
    res = fue.run(full_args)
    assert res.returncode != 0
    assert res.stderr != ""


@pytest.mark.parametrize(
    "args",
    [
        ["-d"],
        ["-d", "0"],
        ["-d", "-1"],
        ["--depth", "99999"],
        ["--depth", "two"],
    ],
    ids=["missing", "zero", "negative", "too-high", "non-int"],
)
def test_invalid_depth_values_are_rejected(fue: FueEnv, args: list[str]) -> None:
    full_args = args if len(args) == 1 else [*args, str(fue.root)]
    res = fue.run(full_args)
    assert res.returncode != 0
    assert res.stderr != ""


@pytest.mark.parametrize(
    "args",
    [
        ["--top"],
        ["--top", "-1"],
        ["--top", "1000001"],
        ["--top", "ten"],
    ],
    ids=["missing", "negative", "too-high", "non-int"],
)
def test_invalid_top_values_are_rejected(fue: FueEnv, args: list[str]) -> None:
    full_args = args if len(args) == 1 else [*args, str(fue.root)]
    res = fue.run(full_args)
    assert res.returncode != 0
    assert res.stderr != ""


def test_count_only_with_positive_top_is_rejected(fue: FueEnv) -> None:
    res = fue.run(["--count-only", "--top", "5", str(fue.root)])
    assert res.returncode != 0
    assert "--top" in res.stderr


def test_count_only_with_top_zero_is_allowed(fue: FueEnv) -> None:
    res = fue.run(["--count-only", "--top", "0", str(fue.root)])
    assert res.returncode == 0, res.stderr


def test_tui_combined_with_csv_is_rejected(fue: FueEnv) -> None:
    res = fue.run(["--tui", "--csv", str(fue.root)])
    assert res.returncode != 0
    assert res.stderr != ""


def test_tui_without_interactive_terminal_is_rejected(fue: FueEnv) -> None:
    # subprocess.run pipes stdin/stdout so neither is a TTY.
    res = fue.run(["--tui", str(fue.root)])
    assert res.returncode != 0
    assert "interactive terminal" in res.stderr or "without --tui support" in res.stderr


def test_tui_without_target_path_defaults_to_cwd(fue: FueEnv) -> None:
    # Without a path, --tui defaults to "." rather than failing with missing path.
    res = fue.run(["--tui"])
    assert res.returncode != 0
    assert "Missing target path" not in res.stderr
    assert "interactive terminal" in res.stderr or "without --tui support" in res.stderr


def test_allow_delete_without_tui_is_rejected(fue: FueEnv) -> None:
    res = fue.run(["--allow-delete", str(fue.root)])
    assert res.returncode != 0
    assert "--allow-delete" in res.stderr
    assert "--tui" in res.stderr
