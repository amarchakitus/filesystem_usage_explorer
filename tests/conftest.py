"""Shared pytest fixtures for behavioral tests of `fue`."""

from __future__ import annotations

import os
import subprocess
import tempfile
from collections.abc import Iterator
from pathlib import Path

import pytest

from tests.helpers import PtySession, fue_has_tui_support, run_fue


class FueEnv:
    """Isolated per-test fixture directory (`root`) and cache directory (`cache_dir`)."""

    def __init__(self, sandbox: Path) -> None:
        self.sandbox = sandbox
        self.root = sandbox / "tree"
        self.cache_dir = sandbox / "tmp"
        self.root.mkdir()
        self.cache_dir.mkdir()
        self._chmod_restore: list[tuple[Path, int]] = []

    def run(
        self,
        args: list[str],
        *,
        extra_env: dict[str, str] | None = None,
        timeout: float = 15.0,
    ) -> subprocess.CompletedProcess[str]:
        return run_fue(args, tmpdir=self.cache_dir, extra_env=extra_env, timeout=timeout)

    def chmod_temporarily(self, path: Path, mode: int, restore: int = 0o700) -> None:
        """Change permissions on `path` and restore them automatically during teardown."""
        self._chmod_restore.append((path, restore))
        os.chmod(path, mode)

    def pty(
        self,
        args: list[str],
        *,
        rows: int = 24,
        cols: int = 100,
        extra_env: dict[str, str] | None = None,
        cwd: str | Path | None = None,
    ) -> PtySession:
        return PtySession(
            args, tmpdir=self.cache_dir, rows=rows, cols=cols, extra_env=extra_env, cwd=cwd
        )

    def restore_permissions(self) -> None:
        for path, mode in reversed(self._chmod_restore):
            if path.exists():
                os.chmod(path, mode)


@pytest.fixture
def fue(tmp_path: Path) -> Iterator[FueEnv]:
    """Provide an isolated tree + TMPDIR cache environment for one test."""
    env = FueEnv(tmp_path)
    try:
        yield env
    finally:
        env.restore_permissions()


@pytest.fixture(scope="session")
def has_tui_support() -> bool:
    """Check once per session whether the tested `fue` binary includes `--tui`."""
    with tempfile.TemporaryDirectory(prefix="fue_tui_probe_") as tmp:
        return fue_has_tui_support(Path(tmp))


@pytest.fixture
def require_tui(has_tui_support: bool) -> None:
    if not has_tui_support:
        pytest.skip("Binary was built with WITH_TUI=no")


@pytest.fixture
def require_non_root() -> None:
    if os.geteuid() == 0:
        pytest.skip("Root bypasses chmod 000 permission checks")
