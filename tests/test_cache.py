"""Behavioral tests for result caching, invalidation, and cache file safety."""

from __future__ import annotations

import os
import stat

from tests.conftest import FueEnv
from tests.helpers import parse_csv_rows, write_file


def test_first_run_creates_private_cache_file_and_second_run_hits_it(fue: FueEnv) -> None:
    write_file(fue.root / "initial.bin", 8192)

    first = fue.run([str(fue.root)])
    assert first.returncode == 0, first.stderr
    assert "Cache loaded" not in first.stdout

    cache_files = list(fue.cache_dir.glob("fue_cache_*.bin"))
    assert len(cache_files) == 1
    assert stat.S_IMODE(os.lstat(cache_files[0]).st_mode) == 0o600

    # Mutate the directory after caching; a cached run must still report the old count.
    write_file(fue.root / "added_later.bin", 16384)

    second = fue.run([str(fue.root)])
    assert second.returncode == 0, second.stderr
    assert "Cache loaded. Cache age:" in second.stdout
    assert "Regular Files Count:      1" in second.stdout


def test_csv_cache_hit_writes_notice_to_stderr_and_keeps_stdout_valid_csv(fue: FueEnv) -> None:
    write_file(fue.root / "a.bin", 4096)

    first = fue.run(["--csv", str(fue.root)])
    assert first.returncode == 0, first.stderr
    assert first.stderr == ""

    second = fue.run(["--csv", str(fue.root)])
    assert second.returncode == 0, second.stderr
    assert "Cache hit. Cache age:" in second.stderr
    assert second.stdout == first.stdout
    assert len(parse_csv_rows(second.stdout)) == 1


def test_no_cache_bypasses_reading_but_refreshes_cache(fue: FueEnv) -> None:
    write_file(fue.root / "one.bin", 4096)
    assert fue.run(["--csv", str(fue.root)]).returncode == 0

    write_file(fue.root / "two.bin", 4096)
    fresh = fue.run(["--no-cache", "--csv", str(fue.root)])
    assert fresh.returncode == 0, fresh.stderr
    assert fresh.stderr == ""
    assert int(parse_csv_rows(fresh.stdout)[0]["reg_files"]) == 2

    # Subsequent cached run should now observe the refreshed count of 2.
    cached = fue.run(["--csv", str(fue.root)])
    assert cached.returncode == 0, cached.stderr
    assert "Cache hit." in cached.stderr
    assert int(parse_csv_rows(cached.stdout)[0]["reg_files"]) == 2


def test_depth_and_top_always_rescan_and_refresh_cache(fue: FueEnv) -> None:
    write_file(fue.root / "sub" / "one.bin", 4096)
    assert fue.run(["--csv", str(fue.root)]).returncode == 0

    # Add a file and run --depth 1: must rescan and update the cache to 2 files.
    write_file(fue.root / "sub" / "two.bin", 4096)
    res_depth = fue.run(["--depth", "1", "--csv", str(fue.root)])
    assert res_depth.returncode == 0, res_depth.stderr
    assert int(parse_csv_rows(res_depth.stdout)[0]["reg_files"]) == 2

    cached_after_depth = fue.run(["--csv", str(fue.root)])
    assert "Cache hit." in cached_after_depth.stderr
    assert int(parse_csv_rows(cached_after_depth.stdout)[0]["reg_files"]) == 2

    # Add another file and run --top 1: must rescan and update the cache to 3 files.
    write_file(fue.root / "sub" / "three.bin", 8192)
    res_top = fue.run(["--top", "1", "--csv", str(fue.root)])
    assert res_top.returncode == 0, res_top.stderr

    cached_after_top = fue.run(["--csv", str(fue.root)])
    assert "Cache hit." in cached_after_top.stderr
    assert int(parse_csv_rows(cached_after_top.stdout)[0]["reg_files"]) == 3


def test_corrupt_or_incompatible_cache_is_ignored_and_replaced(fue: FueEnv) -> None:
    write_file(fue.root / "item.bin", 4096)
    assert fue.run(["--csv", str(fue.root)]).returncode == 0

    cache_file = next(fue.cache_dir.glob("fue_cache_*.bin"))
    original = bytearray(cache_file.read_bytes())

    # Truncated cache file
    cache_file.write_bytes(b"short")
    res = fue.run(["--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    assert "Cache hit" not in res.stderr
    assert int(parse_csv_rows(res.stdout)[0]["reg_files"]) == 1

    # Wrong magic/version header
    bad_header = bytearray(original)
    bad_header[0:8] = b"\x00" * 8
    cache_file.write_bytes(bad_header)
    res = fue.run(["--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    assert "Cache hit" not in res.stderr

    # Cache should now be repaired and usable on the next run.
    repaired = fue.run(["--csv", str(fue.root)])
    assert "Cache hit." in repaired.stderr


def test_symlink_at_cache_path_is_not_followed(fue: FueEnv) -> None:
    write_file(fue.root / "item.bin", 4096)
    # Run once to discover the exact cache filename for this canonical path.
    assert fue.run(["--csv", str(fue.root)]).returncode == 0
    cache_file = next(fue.cache_dir.glob("fue_cache_*.bin"))
    cache_file.unlink()

    victim = fue.sandbox / "victim.txt"
    victim.write_text("do not overwrite")
    cache_file.symlink_to(victim)

    res = fue.run(["--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    assert "Cache hit" not in res.stderr
    assert victim.read_text() == "do not overwrite"
    assert cache_file.is_symlink()
