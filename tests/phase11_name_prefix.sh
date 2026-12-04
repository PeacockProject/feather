#!/bin/sh
# phase11_name_prefix.sh — DB lookup must match the exact package name.
#
# The DB directory is <name>-<version>, so a short name is a textual prefix
# of a longer name that starts with it (linux-headers vs.
# linux-headers-6.16.3). Resolving by prefix lets the short package's
# reinstall sweep away the longer package's DB entry. The manifest name is
# authoritative.
#
# Run from the repo root: ./tests/phase11_name_prefix.sh

set -eu

FTR="${FTR:-./ftr}"

if [ ! -x "$FTR" ]; then
	echo "phase11: error: $FTR not found (run 'make build' first)" >&2
	exit 2
fi
if ! command -v tar >/dev/null 2>&1; then
	echo "phase11: error: tar(1) not in PATH" >&2
	exit 2
fi

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

DB_ROOT="$WORK/db"
PREFIX="$WORK/root"
mkdir -p "$DB_ROOT" "$PREFIX"
export FTR_DB_ROOT="$DB_ROOT"

fail() {
	echo "phase11: FAIL: $*" >&2
	exit 1
}

# A longer name with a payload.
LONG="$WORK/long"
mkdir -p "$LONG/files/bin"
cat >"$LONG/manifest.toml" <<'EOF'
[package]
name = "peacock-prefix-1.0"
version = "0.1.0"
description = "longer name"
[install]
layout = "system"
EOF
cat >"$LONG/files/bin/peacock-prefix-long" <<'EOF'
#!/bin/sh
exit 0
EOF
chmod +x "$LONG/files/bin/peacock-prefix-long"
( cd "$LONG" && tar -czf "$WORK/long.feather" manifest.toml files )

# A shorter name whose directory prefix collides with the longer one.
SHORT="$WORK/short"
mkdir -p "$SHORT/files"
cat >"$SHORT/manifest.toml" <<'EOF'
[package]
name = "peacock-prefix"
version = "0.1.0"
description = "shorter name"
[install]
layout = "meta"
EOF
( cd "$SHORT" && tar -czf "$WORK/short.feather" manifest.toml files )

echo "phase11: --- install longer name, then shorter name ---"
"$FTR" install --root "$PREFIX" "$WORK/long.feather" >/dev/null || \
	fail "long install failed"
"$FTR" install --root "$PREFIX" "$WORK/short.feather" >/dev/null || \
	fail "short install failed"

[ -f "$DB_ROOT/local/peacock-prefix-1.0-0.1.0/manifest.toml" ] || \
	fail "shorter package removed the longer package's DB entry"
[ -f "$DB_ROOT/local/peacock-prefix-0.1.0/manifest.toml" ] || \
	fail "shorter package's DB entry missing"
[ -x "$PREFIX/bin/peacock-prefix-long" ] || \
	fail "longer package's payload missing"

echo "phase11: --- remove shorter name ---"
"$FTR" remove peacock-prefix >/dev/null || fail "short remove failed"

[ ! -e "$DB_ROOT/local/peacock-prefix-0.1.0" ] || \
	fail "shorter package's DB entry was not removed"
[ -f "$DB_ROOT/local/peacock-prefix-1.0-0.1.0/manifest.toml" ] || \
	fail "removing the shorter package removed the longer entry"
[ -x "$PREFIX/bin/peacock-prefix-long" ] || \
	fail "removing the shorter package removed the longer payload"
"$FTR" files peacock-prefix-1.0 >/dev/null 2>&1 || \
	fail "ftr files cannot resolve the longer package after short removal"

echo "phase11: PASS"
