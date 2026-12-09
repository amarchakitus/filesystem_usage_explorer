"""Behavioral tests for CLI flag parsing, help/version output, and validation."""

from __future__ import annotations

import unittest

from tests.helpers import FueTestCase


class TestCliArguments(FueTestCase):
    def test_version_prints_fue_prefix_and_exits_zero(self) -> None:
        res = self.run_fue(["--version"])
        self.assertEqual(res.returncode, 0)
        self.assertTrue(res.stdout.startswith("fue "), f"unexpected stdout: {res.stdout!r}")
        self.assertEqual(res.stderr, "")

    def test_help_flags_print_usage_and_exit_zero(self) -> None:
        for flag in ("-h", "--help"):
            with self.subTest(flag=flag):
                res = self.run_fue([flag])
                self.assertEqual(res.returncode, 0)
                self.assertIn("Usage:", res.stdout)
                self.assertIn("--csv", res.stdout)
                self.assertIn("--count-only", res.stdout)
                self.assertEqual(res.stderr, "")

    def test_missing_target_path_fails(self) -> None:
        res = self.run_fue([])
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("Missing target path", res.stderr)

    def test_multiple_target_paths_fails(self) -> None:
        other = self.sandbox / "other"
        other.mkdir()
        res = self.run_fue([str(self.root), str(other)])
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("Multiple target paths", res.stderr)

    def test_unknown_option_fails(self) -> None:
        res = self.run_fue(["--definitely-not-a-flag", str(self.root)])
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("Unknown option", res.stderr)

    def test_nonexistent_path_fails(self) -> None:
        missing = self.root / "does_not_exist"
        res = self.run_fue([str(missing)])
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("Error resolving path", res.stderr)

    def test_broken_symlink_as_target_fails(self) -> None:
        broken = self.root / "dangling"
        broken.symlink_to(self.root / "missing_target")
        res = self.run_fue([str(broken)])
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("Error resolving path", res.stderr)

    def test_invalid_thread_counts_are_rejected(self) -> None:
        bad_cases = [
            ["-j"],
            ["-j", "0", str(self.root)],
            ["-j", "-2", str(self.root)],
            ["-j", "257", str(self.root)],
            ["--threads", "abc", str(self.root)],
        ]
        for args in bad_cases:
            with self.subTest(args=args):
                res = self.run_fue(args)
                self.assertNotEqual(res.returncode, 0)
                self.assertNotEqual(res.stderr, "")

    def test_invalid_depth_values_are_rejected(self) -> None:
        bad_cases = [
            ["-d"],
            ["-d", "0", str(self.root)],
            ["-d", "-1", str(self.root)],
            ["--depth", "99999", str(self.root)],
            ["--depth", "two", str(self.root)],
        ]
        for args in bad_cases:
            with self.subTest(args=args):
                res = self.run_fue(args)
                self.assertNotEqual(res.returncode, 0)
                self.assertNotEqual(res.stderr, "")

    def test_invalid_top_values_are_rejected(self) -> None:
        bad_cases = [
            ["--top"],
            ["--top", "-1", str(self.root)],
            ["--top", "1000001", str(self.root)],
            ["--top", "ten", str(self.root)],
        ]
        for args in bad_cases:
            with self.subTest(args=args):
                res = self.run_fue(args)
                self.assertNotEqual(res.returncode, 0)
                self.assertNotEqual(res.stderr, "")

    def test_count_only_with_positive_top_is_rejected(self) -> None:
        res = self.run_fue(["--count-only", "--top", "5", str(self.root)])
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("--top", res.stderr)

    def test_count_only_with_top_zero_is_allowed(self) -> None:
        res = self.run_fue(["--count-only", "--top", "0", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)

    def test_tui_combined_with_csv_is_rejected(self) -> None:
        res = self.run_fue(["--tui", "--csv", str(self.root)])
        self.assertNotEqual(res.returncode, 0)
        self.assertNotEqual(res.stderr, "")

    def test_tui_without_interactive_terminal_is_rejected(self) -> None:
        # subprocess.run pipes stdin/stdout so neither is a TTY.
        res = self.run_fue(["--tui", str(self.root)])
        self.assertNotEqual(res.returncode, 0)
        self.assertTrue(
            "interactive terminal" in res.stderr or "without --tui support" in res.stderr,
            f"unexpected stderr: {res.stderr!r}",
        )


if __name__ == "__main__":
    unittest.main()
