#!/bin/sh
# Install fue (Filesystem Usage Explorer) from its GitHub releases.
#
#   curl -fsSL https://raw.githubusercontent.com/amarchakitus/filesystem_usage_explorer/main/install.sh | sh
#
# Options (pass them after "sh -s --" when piping, e.g. "| sh -s -- -d /opt/bin"):
#   -d DIR      install into DIR (default: $FUE_INSTALL_DIR or ~/.local/bin)
#   -v VERSION  install this release, e.g. v0.1.0 (default: $FUE_VERSION or latest)
#   -h          show this help
#
# The binaries are fully static (musl), so they need nothing from the host and
# run on any x86_64 or aarch64 Linux, old glibc or new -- including HPC systems
# where nothing can be installed system-wide. No root needed.
set -eu

REPO="amarchakitus/filesystem_usage_explorer"
INSTALL_DIR="${FUE_INSTALL_DIR:-$HOME/.local/bin}"
VERSION="${FUE_VERSION:-latest}"

say() { printf '%s\n' "$*"; }
die() { printf 'install.sh: error: %s\n' "$*" >&2; exit 1; }

usage() {
    say "Install fue from https://github.com/$REPO/releases"
    say ""
    say "Usage: install.sh [-d DIR] [-v VERSION]"
    say "       curl -fsSL https://raw.githubusercontent.com/$REPO/main/install.sh | sh -s -- [options]"
    say ""
    say "  -d DIR      install into DIR (default: \$FUE_INSTALL_DIR or ~/.local/bin)"
    say "  -v VERSION  install this release, e.g. v0.1.0 (default: \$FUE_VERSION or latest)"
    say "  -h          show this help"
}

while getopts "d:v:h" opt; do
    case "$opt" in
        d) INSTALL_DIR="$OPTARG" ;;
        v) VERSION="$OPTARG" ;;
        h) usage; exit 0 ;;
        *) die "unknown option (try -h)" ;;
    esac
done

# ---- platform -----------------------------------------------------------------
[ "$(uname -s)" = "Linux" ] || die "fue releases are built for Linux only (this is $(uname -s)); build from source instead."
case "$(uname -m)" in
    x86_64 | amd64) ARCH=x86_64 ;;
    aarch64 | arm64) ARCH=aarch64 ;;
    *) die "no prebuilt binary for $(uname -m); build from source: https://github.com/$REPO#building" ;;
esac
ASSET="fue-linux-$ARCH"

if [ "$VERSION" = "latest" ]; then
    BASE="https://github.com/$REPO/releases/latest/download"
else
    case "$VERSION" in v*) ;; *) VERSION="v$VERSION" ;; esac
    BASE="https://github.com/$REPO/releases/download/$VERSION"
fi

# ---- download -------------------------------------------------------------------
if command -v curl >/dev/null 2>&1; then
    fetch() { curl -fsSL --retry 3 -o "$2" "$1"; }
elif command -v wget >/dev/null 2>&1; then
    fetch() { wget -q --tries=3 -O "$2" "$1"; }
else
    die "need curl or wget to download fue."
fi

TMP="$(mktemp -d "${TMPDIR:-/tmp}/fue-install.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT INT TERM

say "Downloading $ASSET ($VERSION) ..."
fetch "$BASE/$ASSET" "$TMP/$ASSET" || die "could not download $BASE/$ASSET (does release $VERSION exist?)"
fetch "$BASE/SHA256SUMS" "$TMP/SHA256SUMS" || die "could not download $BASE/SHA256SUMS"

# ---- verify -----------------------------------------------------------------------
EXPECTED="$(awk -v f="$ASSET" '$2 == f || $2 == "*" f {print $1}' "$TMP/SHA256SUMS")"
[ -n "$EXPECTED" ] || die "SHA256SUMS has no entry for $ASSET"
if command -v sha256sum >/dev/null 2>&1; then
    ACTUAL="$(sha256sum "$TMP/$ASSET" | awk '{print $1}')"
elif command -v shasum >/dev/null 2>&1; then
    ACTUAL="$(shasum -a 256 "$TMP/$ASSET" | awk '{print $1}')"
else
    ACTUAL=""
    say "warning: no sha256sum or shasum found; skipping the checksum check." >&2
fi
if [ -n "$ACTUAL" ] && [ "$ACTUAL" != "$EXPECTED" ]; then
    die "checksum mismatch for $ASSET (expected $EXPECTED, got $ACTUAL); not installing."
fi
chmod 755 "$TMP/$ASSET"
"$TMP/$ASSET" --version >/dev/null 2>&1 || die "the downloaded binary does not run on this machine."

# ---- install (atomically: a failed install never leaves a broken fue) -------------
mkdir -p "$INSTALL_DIR" || die "cannot create $INSTALL_DIR"
[ -w "$INSTALL_DIR" ] || die "$INSTALL_DIR is not writable (choose another with -d DIR)"
cp "$TMP/$ASSET" "$INSTALL_DIR/.fue.new.$$"
mv -f "$INSTALL_DIR/.fue.new.$$" "$INSTALL_DIR/fue"

say "Installed $("$INSTALL_DIR/fue" --version) to $INSTALL_DIR/fue"
case ":$PATH:" in
    *":$INSTALL_DIR:"*) ;;
    *) say ""
       say "Note: $INSTALL_DIR is not on your PATH. Add it, e.g. in ~/.bashrc:"
       say "  export PATH=\"$INSTALL_DIR:\$PATH\"" ;;
esac
