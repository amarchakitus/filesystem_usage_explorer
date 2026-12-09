"""Behavioral tests for result caching, invalidation, and cache file safety."""

from __future__ import annotations

import os
import stat
import unittest

from tests.helpers import FueTestCase, parse_csv_rows, write_file


class TestResultCache(FueTestCase):
    def test_first_run_creates_private_cache_file_and_second_run_hits_it(self) -> None:
        write_file(self.root / "initial.bin", 8192)

        first = self.run_fue([str(self.root)])
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertNotIn("Cache loaded", first.stdout)

        cache_files = list(self.cache_dir.glob("fue_cache_*.bin"))
        self.assertEqual(len(cache_files), 1)
        mode = stat.S_IMODE(os.lstat(cache_files[0]).st_mode)
        self.assertEqual(mode, 0o600)

        # Mutate the directory after caching; a cached run must still report the old count.
        write_file(self.root / "added_later.bin", 16384)

        second = self.run_fue([str(self.root)])
        self.assertEqual(second.returncode, 0, second.stderr)
        self.assertIn("Cache loaded. Cache age:", second.stdout)
        self.assertIn("Regular Files Count:      1", second.stdout)

    def test_csv_cache_hit_writes_notice_to_stderr_and_keeps_stdout_valid_csv(self) -> None:
        write_file(self.root / "a.bin", 4096)

        first = self.run_fue(["--csv", str(self.root)])
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertEqual(first.stderr, "")

        second = self.run_fue(["--csv", str(self.root)])
        self.assertEqual(second.returncode, 0, second.stderr)
        self.assertIn("Cache hit. Cache age:", second.stderr)
        self.assertEqual(second.stdout, first.stdout)
        self.assertEqual(len(parse_csv_rows(second.stdout)), 1)

    def test_no_cache_bypasses_reading_but_refreshes_cache(self) -> None:
        write_file(self.root / "one.bin", 4096)
        self.assertEqual(self.run_fue(["--csv", str(self.root)]).returncode, 0)

        write_file(self.root / "two.bin", 4096)
        fresh = self.run_fue(["--no-cache", "--csv", str(self.root)])
        self.assertEqual(fresh.returncode, 0, fresh.stderr)
        self.assertEqual(fresh.stderr, "")
        self.assertEqual(int(parse_csv_rows(fresh.stdout)[0]["reg_files"]), 2)

        # Subsequent cached run should now observe the refreshed count of 2.
        cached = self.run_fue(["--csv", str(self.root)])
        self.assertEqual(cached.returncode, 0, cached.stderr)
        self.assertIn("Cache hit.", cached.stderr)
        self.assertEqual(int(parse_csv_rows(cached.stdout)[0]["reg_files"]), 2)

    def test_depth_and_top_always_rescan_and_refresh_cache(self) -> None:
        write_file(self.root / "sub" / "one.bin", 4096)
        self.assertEqual(self.run_fue(["--csv", str(self.root)]).returncode, 0)

        # Add a file and run --depth 1: must rescan and update the cache to 2 files.
        write_file(self.root / "sub" / "two.bin", 4096)
        res_depth = self.run_fue(["--depth", "1", "--csv", str(self.root)])
        self.assertEqual(res_depth.returncode, 0, res_depth.stderr)
        self.assertEqual(int(parse_csv_rows(res_depth.stdout)[0]["reg_files"]), 2)

        cached_after_depth = self.run_fue(["--csv", str(self.root)])
        self.assertIn("Cache hit.", cached_after_depth.stderr)
        self.assertEqual(int(parse_csv_rows(cached_after_depth.stdout)[0]["reg_files"]), 2)

        # Add another file and run --top 1: must rescan and update the cache to 3 files.
        write_file(self.root / "sub" / "three.bin", 8192)
        res_top = self.run_fue(["--top", "1", "--csv", str(self.root)])
        self.assertEqual(res_top.returncode, 0, res_top.stderr)

        cached_after_top = self.run_fue(["--csv", str(self.root)])
        self.assertIn("Cache hit.", cached_after_top.stderr)
        self.assertEqual(int(parse_csv_rows(cached_after_top.stdout)[0]["reg_files"]), 3)

    def test_corrupt_or_incompatible_cache_is_ignored_and_replaced(self) -> None:
        write_file(self.root / "item.bin", 4096)
        self.assertEqual(self.run_fue(["--csv", str(self.root)]).returncode, 0)

        cache_file = next(self.cache_dir.glob("fue_cache_*.bin"))
        original = bytearray(cache_file.read_bytes())

        # Case 1: truncated cache file
        cache_file.write_bytes(b"short")
        res = self.run_fue(["--csv", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertNotIn("Cache hit", res.stderr)
        self.assertEqual(int(parse_csv_rows(res.stdout)[0]["reg_files"]), 1)

        # Case 2: wrong magic/version header
        bad_header = bytearray(original)
        bad_header[0:8] = b"\x00" * 8
        cache_file.write_bytes(bad_header)
        res = self.run_fue(["--csv", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertNotIn("Cache hit", res.stderr)

        # Cache should now be repaired and usable on the next run.
        repaired = self.run_fue(["--csv", str(self.root)])
        self.assertIn("Cache hit.", repaired.stderr)

    def test_symlink_at_cache_path_is_not_followed(self) -> None:
        write_file(self.root / "item.bin", 4096)
        # Run once to discover the exact cache filename for this canonical path.
        self.assertEqual(self.run_fue(["--csv", str(self.root)]).returncode, 0)
        cache_file = next(self.cache_dir.glob("fue_cache_*.bin"))
        cache_file.unlink()

        victim = self.sandbox / "victim.txt"
        victim.write_text("do not overwrite")
        cache_file.symlink_to(victim)

        res = self.run_fue(["--csv", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertNotIn("Cache hit", res.stderr)
        self.assertEqual(victim.read_text(), "do not overwrite")
        self.assertTrue(cache_file.is_symlink())


if __name__ == "__main__":
    unittest.main()
