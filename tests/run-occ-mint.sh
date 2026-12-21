#!/bin/sh
# Sidecar occ mint tests: local exec and fake kubectl. Linux (gcc). No smbd.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

STATE="$TMP/occ-state"
export FAKE_OCC_STATE="$STATE"
mkdir -p "$STATE/users" "$STATE/tokens" "$STATE/secrets"
touch "$STATE/users/localadmin"
cp "$ROOT/tests/fake-occ" "$ROOT/tests/fake-kubectl" "$TMP/"
chmod +x "$TMP/fake-occ" "$TMP/fake-kubectl"
OCC="$TMP/fake-occ"
KUBECTL="$TMP/fake-kubectl"

cc -std=c11 -D_GNU_SOURCE -o "$TMP/shm_unlink" -x c - <<'C'
#include <sys/mman.h>
int main(void) { shm_unlink("/vfs-davix-tokens"); return 0; }
C

echo "== compile C harness"
cc -std=c11 -D_GNU_SOURCE -Wall -Wextra -I"$ROOT/src" \
	-o "$TMP/test_occ_mint" \
	"$ROOT/tests/test_occ_mint.c" "$ROOT/src/vfs_davix_occ.c" \
	-pthread -lrt

echo "== local mint"
"$TMP/shm_unlink"
"$TMP/test_occ_mint" local "$OCC" occ \
	localadmin 'Samba@testdev.lan'

echo "== local missing user"
"$TMP/shm_unlink"
"$TMP/test_occ_mint" missing local "$OCC" occ \
	nosuch 'Samba@testdev.lan'

echo "== k8s mint via fake-kubectl"
ARGV="$TMP/kubectl.argv"
export FAKE_OCC="$OCC"
export FAKE_KUBECTL_ARGV="$ARGV"
"$TMP/shm_unlink"
"$TMP/test_occ_mint" k8s "$KUBECTL" php occ \
	localadmin 'Samba@nextcloud.testdev.lan'

echo "== k8s argv shape"
if grep -q -- '--request-timeout' "$ARGV"; then
	echo "timeout must not be a kubectl flag: $(cat "$ARGV")" >&2
	exit 1
fi
grep -qx exec "$ARGV" || { echo "exec: $(cat "$ARGV")" >&2; exit 1; }
grep -qx -- -- "$ARGV" || { echo "--: $(cat "$ARGV")" >&2; exit 1; }
grep -qx nextcloud "$ARGV" || { echo "ns/container: $(cat "$ARGV")" >&2; exit 1; }
grep -qx 'deploy/nextcloud' "$ARGV" || { echo "target: $(cat "$ARGV")" >&2; exit 1; }
grep -qx php "$ARGV" || { echo "php: $(cat "$ARGV")" >&2; exit 1; }
grep -qx occ "$ARGV" || { echo "occ: $(cat "$ARGV")" >&2; exit 1; }
grep -q 'user:auth-tokens:add' "$ARGV" || { echo "add: $(cat "$ARGV")" >&2; exit 1; }
grep -q -- '--name=Samba@nextcloud.testdev.lan' "$ARGV" || { echo "name: $(cat "$ARGV")" >&2; exit 1; }

echo "== k8s missing user"
"$TMP/shm_unlink"
"$TMP/test_occ_mint" missing k8s "$KUBECTL" php occ \
	nosuch 'Samba@nextcloud.testdev.lan'

echo "ALL OK"
