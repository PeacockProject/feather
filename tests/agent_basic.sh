#!/bin/sh
# agent_basic.sh — ftr-agent + peacock-install integration test.
#
# Uses a stub ftr so the broker can be exercised without touching the
# host's package database or root filesystem. Covers:
#   - list / sync / info / install / remove / upgrade dispatch
#   - argument validation (paths, option-looking names, arg counts)
#   - unknown verbs
#   - ftr failure propagation
#   - audit log
#   - socket mode
#   - denied non-admin peer (only when run as root, via setpriv)
#   - stale-socket restart
#   - concurrent clients
#   - malformed and oversized frames (when python3 is available)
#
# Run from the feather repo root: ./tests/agent_basic.sh

set -eu

AGENT="${FTR_AGENT:-./ftr-agent}"
CLIENT="${PEACOCK_INSTALL:-./peacock-install}"

if [ ! -x "$AGENT" ] || [ ! -x "$CLIENT" ]; then
	echo "agent_basic.sh: error: $AGENT or $CLIENT not built" >&2
	echo "(run 'make build' first)" >&2
	exit 2
fi

TMP=$(mktemp -d)
SOCK="$TMP/ftr.sock"
AUDIT="$TMP/audit.log"
AGENT_PID=""

cleanup() {
	if [ -n "$AGENT_PID" ]; then
		kill "$AGENT_PID" 2>/dev/null || true
		wait "$AGENT_PID" 2>/dev/null || true
	fi
	rm -rf "$TMP"
}
trap cleanup EXIT INT TERM

fail() {
	echo "agent_basic.sh: FAIL: $*" >&2
	exit 1
}

wait_for_socket() {
	i=0
	while [ "$i" -lt 100 ]; do
		[ -S "$SOCK" ] && return 0
		sleep 0.05
		i=$((i + 1))
	done
	return 1
}

start_agent() {
	FTR_AGENT_SOCKET="$SOCK" \
	FTR_AGENT_AUDIT_LOG="$AUDIT" \
	FTR_AGENT_FTR="$TMP/stub-ftr" \
	"$AGENT" >>"$TMP/agent.log" 2>&1 &
	AGENT_PID=$!
	wait_for_socket || fail "agent did not create $SOCK"
}

client() {
	FTR_AGENT_SOCKET="$SOCK" "$CLIENT" "$@"
}

cat >"$TMP/stub-ftr" <<'EOF'
#!/bin/sh
if [ "$1" = "install" ] && [ "$2" = "failme" ]; then
	echo "stub: deliberate failure" >&2
	exit 1
fi
if [ "$1" = "info" ] && [ "$2" = "big" ]; then
	# 400 KiB, larger than the request-message cap: the response path must
	# have its own, larger limit.
	dd if=/dev/zero bs=1024 count=400 2>/dev/null | tr '\0' 'x'
	exit 0
fi
if [ "$1" = "info" ] && [ "$2" = "umask" ]; then
	echo "umask=$(umask)"
	exit 0
fi
if [ "$1" = "info" ] && [ "$2" = "fds" ]; then
	# The agent's listening/client sockets must not leak into ftr.
	for fd in /proc/self/fd/*; do
		target=$(readlink "$fd" 2>/dev/null) || continue
		case "$target" in
		socket:*) echo "inherited $target" ;;
		esac
	done
	exit 0
fi
echo "stub $*"
echo "db=$FTR_DB_ROOT"
EOF
chmod +x "$TMP/stub-ftr"

start_agent

# ----------------------------------------------------------------
# Dispatch
# ----------------------------------------------------------------
out=$(client list) || fail "list failed"
printf '%s\n' "$out" | grep -q '^stub list$' || fail "list output: $out"
printf '%s\n' "$out" | grep -q '^db=/var/lib/feather$' || fail "list env: $out"

out=$(client sync) || fail "sync failed"
printf '%s\n' "$out" | grep -q '^stub sync$' || fail "sync output: $out"

out=$(client info foo) || fail "info failed"
printf '%s\n' "$out" | grep -q '^stub info foo$' || fail "info output: $out"

out=$(client install foo bar) || fail "install failed"
printf '%s\n' "$out" | grep -q '^stub install foo bar$' || fail "install output: $out"

out=$(client remove foo) || fail "remove failed"
printf '%s\n' "$out" | grep -q '^stub remove foo$' || fail "remove output: $out"

out=$(client upgrade) || fail "upgrade failed"
printf '%s\n' "$out" | grep -q '^stub upgrade$' || fail "upgrade output: $out"

out=$(client upgrade foo) || fail "upgrade foo failed"
printf '%s\n' "$out" | grep -q '^stub upgrade foo$' || fail "upgrade foo output: $out"

# A response larger than the 256 KiB request cap must still round-trip.
client info big >"$TMP/big" || fail "large response failed"
big_size=$(wc -c <"$TMP/big")
[ "$big_size" -ge 400000 ] || fail "large response truncated ($big_size bytes)"

# ftr must not inherit the agent's private socket-creation umask.
want_umask=$(umask)
out=$(client info umask) || fail "umask probe failed"
printf '%s\n' "$out" | grep -q "^umask=$want_umask$" \
	|| fail "ftr umask: got '$out', want umask=$want_umask"

# ftr must not inherit the agent's listening/client sockets.
out=$(client info fds) || fail "fd probe failed"
if printf '%s\n' "$out" | grep -q '^inherited socket:'; then
	fail "ftr inherited an agent socket: $out"
fi

# ----------------------------------------------------------------
# Validation
# ----------------------------------------------------------------
expect_fail() {
	if "$@" >"$TMP/out" 2>"$TMP/err"; then
		fail "expected failure: $*"
	fi
}

expect_fail client install ../etc
grep -q 'invalid package name' "$TMP/err" || fail "path name not rejected"
expect_fail client install --allow-unsigned
grep -q 'invalid package name' "$TMP/err" || fail "option-looking name not rejected"
expect_fail client install foo.feather
grep -q 'invalid package name' "$TMP/err" || fail ".feather name not rejected"
expect_fail client list extra
grep -q 'list takes no arguments' "$TMP/err" || fail "list arg check"
expect_fail client sync extra
grep -q 'sync takes no arguments' "$TMP/err" || fail "sync arg check"
expect_fail client info
grep -q 'exactly one package name' "$TMP/err" || fail "info arg check"
expect_fail client info a b
grep -q 'exactly one package name' "$TMP/err" || fail "info extra args"
expect_fail client install
grep -q 'at least one package name' "$TMP/err" || fail "install arg check"
expect_fail client upgrade a b
grep -q 'zero or one package name' "$TMP/err" || fail "upgrade arg check"
expect_fail client frobnicate
grep -q "unknown verb 'frobnicate'" "$TMP/err" || fail "unknown verb"

# ----------------------------------------------------------------
# ftr failure propagation
# ----------------------------------------------------------------
expect_fail client install failme
grep -q 'ftr install exited with status 1' "$TMP/err" || fail "ftr failure not reported"
grep -q 'stub: deliberate failure' "$TMP/err" \
	|| fail "ftr stderr not forwarded to the client"

# ----------------------------------------------------------------
# Audit log
# ----------------------------------------------------------------
[ -f "$AUDIT" ] || fail "audit log missing"
grep -q 'verb=list .*ok=1' "$AUDIT" || fail "audit missing list"
grep -q 'verb=sync .*ok=1' "$AUDIT" || fail "audit missing sync"
grep -q 'verb=install arg0=../etc ok=0' "$AUDIT" || fail "audit missing rejection"

# ----------------------------------------------------------------
# Socket mode
# ----------------------------------------------------------------
mode=$(stat -c '%a' "$SOCK")
[ "$mode" = "660" ] || fail "socket mode is $mode, expected 660"

# ----------------------------------------------------------------
# Group auth (needs root so we can drop to a different uid)
# ----------------------------------------------------------------
if [ "$(id -u)" = "0" ] && command -v setpriv >/dev/null 2>&1; then
	chmod 755 "$TMP"

	# A peer outside peacock-admin is denied.
	if setpriv --reuid=65534 --regid=65534 --clear-groups \
		env FTR_AGENT_SOCKET="$SOCK" "$CLIENT" list \
		>"$TMP/denied.out" 2>"$TMP/denied.err"; then
		fail "non-admin peer was allowed"
	fi
	grep -q 'permission denied' "$TMP/denied.err" \
		|| fail "denial message missing: $(cat "$TMP/denied.err")"
	grep -q 'verb=auth .*ok=0' "$AUDIT" || fail "denial not audited"

	# A peer whose supplementary group is peacock-admin (5000) is allowed
	# via the /proc/<pid>/status group lookup.
	if ! setpriv --reuid=65534 --regid=65534 --groups=5000 \
		env FTR_AGENT_SOCKET="$SOCK" "$CLIENT" list \
		>"$TMP/allowed.out" 2>"$TMP/allowed.err"; then
		fail "peacock-admin peer was denied: $(cat "$TMP/allowed.err")"
	fi
	grep -q '^stub list$' "$TMP/allowed.out" \
		|| fail "peacock-admin peer output: $(cat "$TMP/allowed.out")"
fi

# ----------------------------------------------------------------
# Concurrent clients
# ----------------------------------------------------------------
client list >"$TMP/c1" &
p1=$!
client list >"$TMP/c2" &
p2=$!
wait "$p1" || fail "concurrent client 1 failed"
wait "$p2" || fail "concurrent client 2 failed"
grep -q '^stub list$' "$TMP/c1" || fail "concurrent client 1 output"
grep -q '^stub list$' "$TMP/c2" || fail "concurrent client 2 output"

# ----------------------------------------------------------------
# Stale socket restart
# ----------------------------------------------------------------
kill "$AGENT_PID"
wait "$AGENT_PID" 2>/dev/null || true
AGENT_PID=""
[ -S "$SOCK" ] && fail "agent left a socket behind"
start_agent
client list >/dev/null || fail "client after stale-socket restart"

# ----------------------------------------------------------------
# Malformed / oversized frames
# ----------------------------------------------------------------
if command -v python3 >/dev/null 2>&1; then
	python3 - "$SOCK" <<'PY' >"$TMP/malformed" || fail "malformed frame helper failed"
import socket, struct, sys

def recv_exact(s, n):
    buf = b""
    while len(buf) < n:
        chunk = s.recv(n - len(buf))
        if not chunk:
            break
        buf += chunk
    return buf

s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sys.argv[1])
s.sendall(struct.pack(">I", 4) + b"bad!")
hdr = recv_exact(s, 4)
if len(hdr) == 4:
    body = recv_exact(s, struct.unpack(">I", hdr)[0])
    print(body.decode("utf-8", "replace"))
s.close()
PY
	grep -q 'ok = false' "$TMP/malformed" || fail "malformed frame was accepted"

	python3 - "$SOCK" <<'PY' || fail "oversized frame helper failed"
import socket, struct, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sys.argv[1])
s.sendall(struct.pack(">I", 300 * 1024))
s.close()
PY
	# The agent must still be alive and serving.
	client list >/dev/null || fail "agent died after oversized frame"
fi

echo "agent_basic.sh: PASS"
