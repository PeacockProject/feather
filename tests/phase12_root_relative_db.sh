#!/bin/sh
# phase12_root_relative_db.sh — DB file lists must be relative to the root.
#
# `ftr install --root <dir>` stages a tree at <dir>, but the package DB is
# carried inside that tree and must stay portable: recording <dir>/usr/bin/x
# embeds the staging path and breaks `ftr files`/removal after relocation.
#
# Run from the repo root: ./tests/phase12_root_relative_db.sh

set -eu

FTR="${FTR:-./ftr}"

if [ ! -x "$FTR" ]; then
	echo "phase12: error: $FTR not found (run 'make build' first)" >&2
	exit 2
fi
if ! command -v tar >/dev/null 2>&1; then
	echo "phase12: error: tar(1) not in PATH" >&2
	exit 2
fi

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

DB_ROOT="$WORK/db"
PREFIX="$WORK/root"
mkdir -p "$DB_ROOT" "$PREFIX"
export FTR_DB_ROOT="$DB_ROOT"

fail() {
	echo "phase12: FAIL: $*" >&2
	exit 1
}

PKG="$WORK/pkg"
mkdir -p "$PKG/files/bin"
cat >"$PKG/manifest.toml" <<'EOF'
[package]
name = "peacock-rootpath"
version = "0.1.0"
description = "root-relative DB fixture"
[install]
layout = "system"
EOF
cat >"$PKG/files/bin/peacock-rootpath" <<'EOF'
#!/bin/sh
exit 0
EOF
chmod +x "$PKG/files/bin/peacock-rootpath"
( cd "$PKG" && tar -czf "$WORK/pkg.feather" manifest.toml files )

"$FTR" install --root "$PREFIX" "$WORK/pkg.feather" >/dev/null || \
	fail "install failed"

FILES="$DB_ROOT/local/peacock-rootpath-0.1.0/files"
[ -f "$FILES" ] || fail "DB files list missing"

if grep -F "$PREFIX" "$FILES" >/dev/null 2>&1; then
	fail "DB files list embeds the --root staging prefix"
fi
grep -qx 'bin' "$FILES" || fail "DB files list missing bin/"
grep -qx 'bin/peacock-rootpath' "$FILES" || \
	fail "DB files list is not root-relative"

"$FTR" files peacock-rootpath | grep -qx '/bin/peacock-rootpath' || \
	fail "ftr files did not print the relocated path"

# Removal must use the same root, never the host "/" implied by a
# root-relative DB path.
"$FTR" remove --root "$PREFIX" peacock-rootpath >/dev/null || \
	fail "ftr remove --root failed"
[ ! -e "$PREFIX/bin/peacock-rootpath" ] || \
	fail "ftr remove --root left the staged file behind"
if [ -d "$DB_ROOT/local/peacock-rootpath-0.1.0" ]; then
	fail "ftr remove --root left the DB entry behind"
fi
[ -e /bin/sh ] || fail "host /bin/sh disappeared"

echo "phase12: PASS"
