#!/bin/sh
# phase13_flavor.sh — `ftr flavor` reports the active Peacock base flavor.
#
# Covers the installer pointer, the runtime pointer peacock-init publishes
# into the flavor, pivot-root mountinfo inference, peacock-init's
# single-flavor fallback, and the failure cases (ambiguous/missing
# configuration, invalid names, bad options).
#
# Run from the repo root: ./tests/phase13_flavor.sh

set -eu

FTR="${FTR:-./ftr}"

if [ ! -x "$FTR" ]; then
	echo "phase13: error: $FTR not found (run 'make build' first)" >&2
	exit 2
fi

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

fail() {
	echo "phase13: FAIL: $*" >&2
	exit 1
}

out="$WORK/out"
err="$WORK/err"
mkdir -p "$WORK/etc/peacock" "$WORK/run/peacock" "$WORK/flavors"

# ----------------------------------------------------------------
# 1. active-flavor pointer, including whitespace trimming
# ----------------------------------------------------------------
printf 'arch\n' >"$WORK/etc/peacock/active-flavor"
got=$("$FTR" flavor --root "$WORK" 2>"$err") || fail "pointer read failed"
[ "$got" = "arch" ] || fail "got '$got', expected 'arch'"
[ ! -s "$err" ] || fail "success wrote to stderr: $(cat "$err")"

printf '  debian \n' >"$WORK/etc/peacock/active-flavor"
got=$("$FTR" flavor --root "$WORK" 2>"$err") || fail "trimmed read failed"
[ "$got" = "debian" ] || fail "got '$got', expected 'debian'"
[ ! -s "$err" ] || fail "trimmed success wrote to stderr"

# ----------------------------------------------------------------
# 2. Source precedence: /etc, then /run, then mountinfo, then /flavors
# ----------------------------------------------------------------
mkdir -p "$WORK/flavors/void"
cat >"$WORK/mountinfo" <<'EOF'
36 25 259:2 / / rw,relatime - ext4 /dev/loop0p2 rw
37 36 259:2 /flavors/arch / rw,relatime shared:1 - ext4 /dev/loop0p2 rw
EOF
printf 'void\n' >"$WORK/run/peacock/active-flavor"

got=$("$FTR" flavor --root "$WORK" 2>"$err") || fail "precedence read failed"
[ "$got" = "debian" ] || fail "etc pointer did not win: got '$got'"

rm -f "$WORK/etc/peacock/active-flavor"
got=$(FTR_MOUNTINFO="$WORK/mountinfo" "$FTR" flavor --root "$WORK" 2>"$err") || \
	fail "runtime pointer read failed"
[ "$got" = "void" ] || fail "runtime pointer did not win: got '$got'"

rm -f "$WORK/run/peacock/active-flavor"
got=$(FTR_MOUNTINFO="$WORK/mountinfo" "$FTR" flavor --root "$WORK" 2>"$err") || \
	fail "mountinfo read failed"
[ "$got" = "arch" ] || fail "mountinfo did not win: got '$got'"

# A root mount with root "/" (the base) and an invalid flavor path must be
# ignored; the sole /flavors entry is the final fallback.
cat >"$WORK/mountinfo" <<'EOF'
36 25 259:2 / / rw,relatime - ext4 /dev/loop0p2 rw
38 36 259:2 /flavors/../evil / rw,relatime - ext4 /dev/loop0p2 rw
EOF
got=$(FTR_MOUNTINFO="$WORK/mountinfo" "$FTR" flavor --root "$WORK" 2>"$err") || \
	fail "single-flavor fallback after mountinfo failed"
[ "$got" = "void" ] || fail "got '$got', expected 'void' from fallback"

# ----------------------------------------------------------------
# 3. Missing/empty pointers + exactly one flavor directory
# ----------------------------------------------------------------
: >"$WORK/etc/peacock/active-flavor"
got=$(FTR_MOUNTINFO="$WORK/mountinfo" "$FTR" flavor --root "$WORK" 2>"$err") || \
	fail "empty-pointer fallback failed"
[ "$got" = "void" ] || fail "got '$got', expected 'void' from empty pointer"

# ----------------------------------------------------------------
# 4. Ambiguous configuration is an error, with nothing on stdout
# ----------------------------------------------------------------
rm -f "$WORK/etc/peacock/active-flavor"
mkdir -p "$WORK/flavors/arch"
set +e
FTR_MOUNTINFO="$WORK/mountinfo" "$FTR" flavor --root "$WORK" >"$out" 2>"$err"
rc=$?
set -e
[ "$rc" -eq 1 ] || fail "ambiguous config exited $rc, expected 1"
[ ! -s "$out" ] || fail "ambiguous config wrote to stdout"
grep -q 'no active flavor' "$err" || fail "ambiguous error missing detail: $(cat "$err")"
rmdir "$WORK/flavors/arch"

# ----------------------------------------------------------------
# 5. Invalid pointer value is rejected
# ----------------------------------------------------------------
printf '../evil\n' >"$WORK/etc/peacock/active-flavor"
set +e
"$FTR" flavor --root "$WORK" >"$out" 2>"$err"
rc=$?
set -e
[ "$rc" -eq 1 ] || fail "invalid name exited $rc, expected 1"
[ ! -s "$out" ] || fail "invalid name wrote to stdout"
grep -q 'invalid active flavor name' "$err" || \
	fail "invalid-name error missing detail: $(cat "$err")"

# ----------------------------------------------------------------
# 6. Help and option errors
# ----------------------------------------------------------------
"$FTR" flavor --help >"$out" 2>"$err" || fail "flavor --help failed"
grep -q 'Usage: ftr flavor' "$out" || fail "--help missing usage line"

set +e
"$FTR" flavor --bogus >"$out" 2>"$err"
rc=$?
set -e
[ "$rc" -eq 2 ] || fail "unknown option exited $rc, expected 2"
grep -q 'unexpected argument' "$err" || fail "unknown-option error missing detail"

set +e
"$FTR" flavor --root >"$out" 2>"$err"
rc=$?
set -e
[ "$rc" -eq 2 ] || fail "missing --root arg exited $rc, expected 2"
grep -q -- '--root needs an argument' "$err" || \
	fail "missing --root error missing detail"

echo "phase13: PASS"
