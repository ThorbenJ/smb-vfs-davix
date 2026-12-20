#!/bin/sh
# Sidecar occ-sock tests 1–3. Run on Linux (php-cli + gcc). No smbd.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
TMP=$(mktemp -d)
LISTENER_PID=""
trap 'rm -rf "$TMP"; if [ -n "$LISTENER_PID" ]; then kill "$LISTENER_PID" 2>/dev/null || true; fi' EXIT

SOCK="$TMP/nc-neighbour/occ.sock"
STATE="$TMP/occ-state"
CLIENT="$TMP/client.php"
export FAKE_OCC_STATE="$STATE"
mkdir -p "$STATE/users" "$STATE/tokens" "$STATE/secrets" "$(dirname "$SOCK")"
touch "$STATE/users/localadmin"
chmod 1777 "$TMP" "$(dirname "$SOCK")" "$STATE" "$STATE/users" "$STATE/tokens" "$STATE/secrets"
chmod +x "$ROOT/tests/fake-occ" "$ROOT/scripts/occ-sock.php" "$ROOT/scripts/occ-sock.sh"

cat >"$CLIENT" <<'PHP'
<?php
$path = $argv[1];
$payload = $argv[2];
$errno = 0;
$errstr = '';
$fp = @stream_socket_client('unix://' . $path, $errno, $errstr, 5);
if ($fp === false) {
	fwrite(STDERR, "connect: $errstr\n");
	exit(1);
}
stream_set_timeout($fp, 5);
fwrite($fp, $payload . "\n");
stream_socket_shutdown($fp, STREAM_SHUT_WR);
$line = fgets($fp);
fclose($fp);
if ($line === false) {
	fwrite(STDERR, "no reply\n");
	exit(1);
}
echo $line;
PHP

rpc() {
	php "$CLIENT" "$SOCK" "$1"
}

cc -std=c11 -D_GNU_SOURCE -o "$TMP/shm_unlink" -x c - <<'C'
#include <sys/mman.h>
int main(void) { shm_unlink("/vfs-davix-tokens"); return 0; }
C

start_listener() {
	OCC_SOCK="$SOCK" \
	OCC="$ROOT/tests/fake-occ.php" \
	PHP="$(command -v php)" \
	OCC_SOCK_PHP="$ROOT/scripts/occ-sock.php" \
		"$ROOT/scripts/occ-sock.sh" &
	LISTENER_PID=$!
	i=0
	while [ "$i" -lt 50 ]; do
		if [ -S "$SOCK" ]; then
			return 0
		fi
		i=$((i + 1))
		sleep 0.1
	done
	echo "listener did not bind $SOCK" >&2
	return 1
}

start_listener

echo "== json list/add/delete"
r=$(rpc '{"op":"token-list","user":"localadmin"}')
echo "$r" | grep -q '"exit":0' || { echo "list failed: $r" >&2; exit 1; }

r=$(rpc '{"op":"token-add","user":"localadmin","name":"samba@testdev"}')
echo "$r" | grep -q 'app password:' || { echo "add failed: $r" >&2; exit 1; }

r=$(rpc '{"op":"token-list","user":"localadmin"}')
echo "$r" | grep -q 'samba@testdev' || { echo "list after add: $r" >&2; exit 1; }

tid=$(printf '%s' "$r" | php -r '$j=json_decode(stream_get_contents(STDIN),true); $o=json_decode($j["out"],true); echo isset($o[0]["id"]) ? $o[0]["id"] : "";')
[ -n "$tid" ] || { echo "no token id in $r" >&2; exit 1; }
r=$(rpc "{\"op\":\"token-delete\",\"user\":\"localadmin\",\"id\":\"$tid\"}")
echo "$r" | grep -q '"exit":0' || { echo "delete failed: $r" >&2; exit 1; }

echo "== allowlist"
r=$(rpc '{"op":"user:list","user":"localadmin"}')
echo "$r" | grep -q 'op not allowed' || { echo "allowlist: $r" >&2; exit 1; }

r=$(rpc '{"op":"token-list","user":"../etc/passwd"}')
echo "$r" | grep -q 'invalid user' || { echo "userid: $r" >&2; exit 1; }

echo "== queued parallel connects"
php -r '
$path = $argv[1];
$n = 8;
$fps = array();
for ($i = 0; $i < $n; $i++) {
	$fp = stream_socket_client("unix://" . $path, $errno, $errstr, 5);
	if ($fp === false) { fwrite(STDERR, "pconnect $errstr\n"); exit(1); }
	$fps[] = $fp;
}
foreach ($fps as $fp) {
	fwrite($fp, "{\"op\":\"token-list\",\"user\":\"localadmin\"}\n");
	stream_socket_shutdown($fp, STREAM_SHUT_WR);
}
foreach ($fps as $fp) {
	$line = fgets($fp);
	if ($line === false || strpos($line, "\"exit\":") === false) {
		fwrite(STDERR, "parallel reply missing\n");
		exit(1);
	}
	fclose($fp);
}
' "$SOCK"

echo "== restart after kill"
php_pid=""
if command -v pgrep >/dev/null 2>&1; then
	php_pid=$(pgrep -P "$LISTENER_PID" -x php 2>/dev/null || true)
	if [ -z "$php_pid" ]; then
		php_pid=$(pgrep -f occ-sock.php 2>/dev/null | head -1 || true)
	fi
fi
if [ -n "$php_pid" ]; then
	kill "$php_pid"
	sleep 2
	r=$(rpc '{"op":"token-list","user":"localadmin"}')
	echo "$r" | grep -q '"exit":0' || { echo "after restart: $r" >&2; exit 1; }
else
	echo "skip restart (no php pid)" >&2
fi

echo "== compile C harness"
cc -std=c11 -D_GNU_SOURCE -Wall -Wextra -I"$ROOT/src" \
	-o "$TMP/test_occ_socket" \
	"$ROOT/tests/test_occ_socket.c" "$ROOT/src/vfs_davix_occ.c" \
	-pthread -lrt

echo "== vfs socket mint"
"$TMP/shm_unlink"
"$TMP/test_occ_socket" socket "$SOCK" localadmin samba@testdev

echo "== vfs missing user"
"$TMP/shm_unlink"
"$TMP/test_occ_socket" missing socket "$SOCK" nosuch samba@testdev

echo "== vfs exec mint"
"$TMP/shm_unlink"
"$TMP/test_occ_socket" exec "$ROOT/tests/fake-occ" occ localadmin samba@testdev

echo "ALL OK"
