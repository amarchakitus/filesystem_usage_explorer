"""Offline behavioral and security tests for `fue update`.

All tests run against a temporary copy of the `fue` binary inside pytest's
`tmp_path` and an ephemeral localhost HTTP server, so the repository binary
and the network are never touched.
"""

from __future__ import annotations

import hashlib
import http.server
import os
import platform
import shutil
import subprocess
import threading
from collections.abc import Iterator
from contextlib import contextmanager
from dataclasses import dataclass, field
from pathlib import Path

import pytest

from tests.conftest import FueEnv
from tests.helpers import fue_binary, parse_csv_rows, write_file


def _expected_asset() -> str:
    machine = platform.machine()
    arch = "x86_64" if machine in ("x86_64", "amd64") else "aarch64"
    return f"fue-linux-{arch}"


def _make_fake_binary(version_output: str, exit_code: int = 0) -> bytes:
    script = f"#!/bin/sh\nprintf '%s\\n' '{version_output}'\nexit {exit_code}\n"
    return script.encode("utf-8")


@dataclass
class FakeReleaseServer:
    latest_tag: str = "v99.0.0"
    releases: dict[str, dict[str, bytes]] = field(default_factory=dict)
    requested_paths: list[str] = field(default_factory=list)
    url: str = ""

    def add_release(
        self,
        tag: str,
        payload: bytes,
        *,
        asset: str | None = None,
        override_sums: bytes | None = None,
    ) -> None:
        asset_name = asset or _expected_asset()
        digest = hashlib.sha256(payload).hexdigest()
        sums = override_sums if override_sums is not None else f"{digest}  {asset_name}\n".encode()
        self.releases[tag] = {
            asset_name: payload,
            "SHA256SUMS": sums,
        }


@contextmanager
def serve_releases(server_state: FakeReleaseServer) -> Iterator[FakeReleaseServer]:
    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, format: str, *args) -> None:  # noqa: A002
            pass

        def _handle(self, send_body: bool) -> None:
            server_state.requested_paths.append(self.path)
            if self.path == "/releases/latest":
                self.send_response(302)
                self.send_header("Location", f"{server_state.url}/releases/tag/{server_state.latest_tag}")
                self.end_headers()
                return
            if self.path.startswith("/releases/tag/"):
                self.send_response(200)
                self.end_headers()
                return
            prefix = "/releases/download/"
            if self.path.startswith(prefix):
                rest = self.path[len(prefix) :]
                parts = rest.split("/", 1)
                if len(parts) == 2:
                    tag, filename = parts
                    files = server_state.releases.get(tag, {})
                    if filename in files:
                        data = files[filename]
                        self.send_response(200)
                        self.send_header("Content-Length", str(len(data)))
                        self.end_headers()
                        if send_body:
                            self.wfile.write(data)
                        return
            self.send_response(404)
            self.end_headers()

        def do_HEAD(self) -> None:  # noqa: N802
            self._handle(send_body=False)

        def do_GET(self) -> None:  # noqa: N802
            self._handle(send_body=True)

    httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    port = httpd.server_address[1]
    server_state.url = f"http://127.0.0.1:{port}"
    thread = threading.Thread(target=httpd.serve_forever, daemon=True)
    thread.start()
    try:
        yield server_state
    finally:
        httpd.shutdown()
        httpd.server_close()
        thread.join(timeout=2.0)


def _copy_fue(dest_dir: Path) -> Path:
    dest_dir.mkdir(parents=True, exist_ok=True)
    target = dest_dir / "fue"
    shutil.copy2(fue_binary(), target)
    return target


def _run_bin(
    binary: Path, args: list[str], *, tmpdir: Path, base_url: str | None = None
) -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    env["TMPDIR"] = str(tmpdir)
    if base_url is not None:
        env["FUE_UPDATE_BASE_URL"] = base_url
    return subprocess.run(
        [str(binary), *args],
        capture_output=True,
        text=True,
        env=env,
        timeout=15.0,
    )


def _current_version_tag(binary: Path, tmpdir: Path) -> str:
    res = _run_bin(binary, ["--version"], tmpdir=tmpdir)
    assert res.returncode == 0
    return res.stdout.strip().removeprefix("fue ")


@pytest.mark.parametrize("flag", ["-h", "--help"])
def test_update_help_prints_usage_and_exits_zero(fue: FueEnv, flag: str) -> None:
    res = fue.run(["update", flag])
    assert res.returncode == 0
    assert "Usage:" in res.stdout
    assert "--check" in res.stdout
    assert "--version" in res.stdout
    assert "--force" in res.stdout


@pytest.mark.parametrize(
    "args",
    [
        ["update", "--not-a-flag"],
        ["update", "--version"],
        ["update", "--version", "../evil"],
        ["update", "--version", "v1/2"],
    ],
)
def test_update_rejects_invalid_arguments(fue: FueEnv, args: list[str]) -> None:
    res = fue.run(args)
    assert res.returncode != 0
    assert res.stderr != ""


def test_update_check_reports_available_update_without_modifying_binary(fue: FueEnv) -> None:
    exe = _copy_fue(fue.sandbox / "bin")
    before = exe.read_bytes()

    state = FakeReleaseServer(latest_tag="v99.0.0")
    with serve_releases(state) as srv:
        res = _run_bin(exe, ["update", "--check"], tmpdir=fue.cache_dir, base_url=srv.url)

    assert res.returncode == 0, res.stderr
    assert "Update available:" in res.stdout
    assert "v99.0.0" in res.stdout
    assert exe.read_bytes() == before
    assert not any("/releases/download/" in p for p in state.requested_paths)


def test_update_skips_download_when_already_up_to_date(fue: FueEnv) -> None:
    exe = _copy_fue(fue.sandbox / "bin")
    cur_ver = _current_version_tag(exe, fue.cache_dir)
    if not cur_ver.startswith("v"):
        pytest.skip(f"Local build version {cur_ver!r} is not a v-prefixed tag")

    state = FakeReleaseServer(latest_tag=cur_ver)
    with serve_releases(state) as srv:
        check_res = _run_bin(exe, ["update", "--check"], tmpdir=fue.cache_dir, base_url=srv.url)
        upd_res = _run_bin(exe, ["update"], tmpdir=fue.cache_dir, base_url=srv.url)

    assert check_res.returncode == 0, check_res.stderr
    assert "already up to date" in check_res.stdout
    assert upd_res.returncode == 0, upd_res.stderr
    assert "already up to date" in upd_res.stdout
    assert not any("/releases/download/" in p for p in state.requested_paths)


def test_update_downloads_verifies_sha256_and_replaces_binary_atomically(fue: FueEnv) -> None:
    bin_dir = fue.sandbox / "bin"
    exe = _copy_fue(bin_dir)
    new_payload = _make_fake_binary("fue v99.0.0")

    state = FakeReleaseServer(latest_tag="v99.0.0")
    state.add_release("v99.0.0", new_payload)

    with serve_releases(state) as srv:
        res = _run_bin(exe, ["update"], tmpdir=fue.cache_dir, base_url=srv.url)

    assert res.returncode == 0, res.stderr
    assert "Updated " in res.stdout
    assert "fue v99.0.0" in res.stdout
    assert exe.read_bytes() == new_payload

    # Replaced binary runs and reports the new version; no staging files left behind.
    ver = _run_bin(exe, ["--version"], tmpdir=fue.cache_dir)
    assert ver.returncode == 0
    assert ver.stdout.strip() == "fue v99.0.0"
    assert list(bin_dir.glob(".fue.update.*")) == []


def test_update_specific_version_accepts_without_v_prefix(fue: FueEnv) -> None:
    exe = _copy_fue(fue.sandbox / "bin")
    payload = _make_fake_binary("fue v99.2.0")

    state = FakeReleaseServer(latest_tag="v99.0.0")
    state.add_release("v99.2.0", payload)

    with serve_releases(state) as srv:
        res = _run_bin(
            exe, ["update", "--version", "99.2.0"], tmpdir=fue.cache_dir, base_url=srv.url
        )

    assert res.returncode == 0, res.stderr
    assert exe.read_bytes() == payload
    assert "/releases/latest" not in state.requested_paths


def test_update_force_reinstalls_same_version(fue: FueEnv) -> None:
    exe = _copy_fue(fue.sandbox / "bin")
    cur_ver = _current_version_tag(exe, fue.cache_dir)
    if not cur_ver.startswith("v"):
        pytest.skip(f"Local build version {cur_ver!r} is not a v-prefixed tag")

    payload = _make_fake_binary(f"fue {cur_ver}")
    state = FakeReleaseServer(latest_tag=cur_ver)
    state.add_release(cur_ver, payload)

    with serve_releases(state) as srv:
        res = _run_bin(exe, ["update", "--force"], tmpdir=fue.cache_dir, base_url=srv.url)

    assert res.returncode == 0, res.stderr
    assert exe.read_bytes() == payload


def test_update_refuses_checksum_mismatch_and_preserves_original_binary(fue: FueEnv) -> None:
    exe = _copy_fue(fue.sandbox / "bin")
    before = exe.read_bytes()

    state = FakeReleaseServer(latest_tag="v99.0.0")
    bad_sums = f"{'0' * 64}  {_expected_asset()}\n".encode()
    state.add_release("v99.0.0", _make_fake_binary("fue v99.0.0"), override_sums=bad_sums)

    with serve_releases(state) as srv:
        res = _run_bin(exe, ["update"], tmpdir=fue.cache_dir, base_url=srv.url)

    assert res.returncode != 0
    assert "checksum mismatch" in res.stderr
    assert exe.read_bytes() == before


def test_update_refuses_missing_asset_in_sha256sums(fue: FueEnv) -> None:
    exe = _copy_fue(fue.sandbox / "bin")
    before = exe.read_bytes()

    state = FakeReleaseServer(latest_tag="v99.0.0")
    other_sums = f"{'a' * 64}  fue-linux-otherarch\n".encode()
    state.add_release("v99.0.0", _make_fake_binary("fue v99.0.0"), override_sums=other_sums)

    with serve_releases(state) as srv:
        res = _run_bin(exe, ["update"], tmpdir=fue.cache_dir, base_url=srv.url)

    assert res.returncode != 0
    assert "SHA256SUMS has no valid entry" in res.stderr
    assert exe.read_bytes() == before


def test_update_refuses_broken_binary_that_fails_version_check(fue: FueEnv) -> None:
    exe = _copy_fue(fue.sandbox / "bin")
    before = exe.read_bytes()

    # Valid SHA-256, but exits 1 on `--version`.
    broken = _make_fake_binary("not fue", exit_code=1)
    state = FakeReleaseServer(latest_tag="v99.0.0")
    state.add_release("v99.0.0", broken)

    with serve_releases(state) as srv:
        res = _run_bin(exe, ["update"], tmpdir=fue.cache_dir, base_url=srv.url)

    assert res.returncode != 0
    assert "failed --version check" in res.stderr
    assert exe.read_bytes() == before


def test_update_handles_http_404_without_touching_binary(fue: FueEnv) -> None:
    exe = _copy_fue(fue.sandbox / "bin")
    before = exe.read_bytes()

    state = FakeReleaseServer(latest_tag="v99.9.9")
    with serve_releases(state) as srv:
        res = _run_bin(
            exe, ["update", "--version", "v99.9.9"], tmpdir=fue.cache_dir, base_url=srv.url
        )

    assert res.returncode != 0
    assert "could not download" in res.stderr
    assert exe.read_bytes() == before


def test_update_fails_early_when_install_dir_is_not_writable(
    fue: FueEnv, require_non_root: None
) -> None:
    bin_dir = fue.sandbox / "ro_bin"
    exe = _copy_fue(bin_dir)
    fue.chmod_temporarily(bin_dir, 0o500)

    state = FakeReleaseServer(latest_tag="v99.0.0")
    with serve_releases(state) as srv:
        res = _run_bin(exe, ["update"], tmpdir=fue.cache_dir, base_url=srv.url)

    assert res.returncode != 0
    assert "cannot write to" in res.stderr
    assert state.requested_paths == []


def test_scanning_directory_named_update_works_with_explicit_path(fue: FueEnv) -> None:
    subdir = fue.root / "update"
    write_file(subdir / "data.bin", 4096)

    res = fue.run(["--no-cache", "--csv", str(subdir)])
    assert res.returncode == 0, res.stderr
    assert int(parse_csv_rows(res.stdout)[0]["reg_files"]) == 1
