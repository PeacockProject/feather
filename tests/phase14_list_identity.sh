#!/bin/sh
# phase14_list_identity.sh — `ftr list` must report the manifest's
# name/version, not a last-dash split of the DB directory name.
#
# The DB stores entries as <name>-<version>. Versions routinely contain
# dashes (pkgrel), and package names can too, so the directory name is
# ambiguous. The manifest is the authority.
#
# Run from the repo root: ./tests/phase14_list_identity.sh

set -eu

FTR="${FTR:-./ftr}"

if [ ! -x "$FTR" ]; then
	echo "phase14: error: $FTR not found (run 'make build' first)" >&2
	exit 2
fi

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

DB_ROOT="$WORK/db"
export FTR_DB_ROOT="$DB_ROOT"

fail() {
	echo "phase14: FAIL: $*" >&2
	exit 1
}

make_entry() {
	entry="$1"
	name="$2"
	version="$3"
	mkdir -p "$DB_ROOT/local/$entry"
	cat >"$DB_ROOT/local/$entry/manifest.toml" <<EOF
[package]
name = "$name"
version = "$version"

[install]
layout = "system"
EOF
}

make_entry "demo-pkg-1.2.3-4" "demo-pkg" "1.2.3-4"
make_entry "linux-xiaomi-daisy-6.16.3.r1-1" \
           "linux-xiaomi-daisy" "6.16.3.r1-1"
make_entry "peacock-oobe-0.2.5-1" "peacock-oobe" "0.2.5-1"

# A corrupt entry (no manifest) must not hide the valid ones. Its
# fallback display is the old last-dash split; we only assert that the
# command still succeeds and lists the others.
mkdir -p "$DB_ROOT/local/corrupt-1.0-1"

list_out=$("$FTR" list) || fail "ftr list exited non-zero"
printf '%s\n' "$list_out"

for expected in \
	"demo-pkg 1.2.3-4" \
	"linux-xiaomi-daisy 6.16.3.r1-1" \
	"peacock-oobe 0.2.5-1"
do
	printf '%s\n' "$list_out" | grep -qx "$expected" || \
		fail "missing exact line '$expected' in: $list_out"
done

echo "phase14: PASS"
