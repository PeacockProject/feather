#!/bin/sh
# phase15_atomic_copy.sh — package installs must replace regular files
# atomically (write temp + rename), not truncate the destination inode.
#
# This is what lets `ftr install feather` replace a running ftr or
# ftr-agent: opening the busy executable with O_TRUNC returns ETXTBSY,
# while rename(2) swaps the directory entry and leaves the running
# process on its old inode.
#
# The test proves the rename semantics with a hardlink: if the
# destination were truncated in place, the alias (same inode) would see
# the new content. With an atomic replace, the alias keeps the old
# inode/content.
#
# Run from the repo root: ./tests/phase15_atomic_copy.sh

set -eu

FTR="${FTR:-./ftr}"

if [ ! -x "$FTR" ]; then
	echo "phase15: error: $FTR not found (run 'make build' first)" >&2
	exit 2
fi

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

DB_ROOT="$WORK/db"
PREFIX="$WORK/root"
mkdir -p "$DB_ROOT" "$PREFIX/share"
export FTR_DB_ROOT="$DB_ROOT"

fail() {
	echo "phase15: FAIL: $*" >&2
	exit 1
}

printf 'old\n' >"$PREFIX/share/atomic-test"
ln "$PREFIX/share/atomic-test" "$PREFIX/share/atomic-alias"

STAGE="$WORK/stage"
mkdir -p "$STAGE/files/share"
cat >"$STAGE/manifest.toml" <<'EOF'
[package]
name = "atomic-stub"
version = "0.1.0"

[install]
layout = "system"
EOF
printf 'new\n' >"$STAGE/files/share/atomic-test"
chmod 0755 "$STAGE/files/share/atomic-test"

ARCHIVE="$WORK/atomic-stub.feather"
( cd "$STAGE" && tar -czf "$ARCHIVE" manifest.toml files )

"$FTR" install --root "$PREFIX" "$ARCHIVE" >/dev/null || \
	fail "ftr install failed"

got=$(cat "$PREFIX/share/atomic-test")
[ "$got" = "new" ] || fail "installed content is '$got', expected 'new'"

alias_got=$(cat "$PREFIX/share/atomic-alias")
[ "$alias_got" = "old" ] || \
	fail "hardlink alias changed to '$alias_got' — destination was truncated, not atomically replaced"

mode=$(stat -c %a "$PREFIX/share/atomic-test")
[ "$mode" = "755" ] || fail "installed mode is $mode, expected 755"

echo "phase15: PASS"
