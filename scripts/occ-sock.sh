#!/bin/sh
# Restart loop around occ-sock.php. Drop to www-data when started as root.
# Copyright (C) Thorben Jändling 2026
#
# This library is free software; you can redistribute it and/or
# modify it under the terms of the GNU Lesser General Public
# License as published by the Free Software Foundation; either
# version 2.1 of the License, or (at your option) any later version.
#
# Background this from Nextcloud before-starting. A kubelet postStart
# that never exits keeps the pod unready.

set -eu

self=$0
case "$self" in
/*) ;;
*) self=$(pwd)/$self ;;
esac
basedir=$(dirname "$self")

PHP="${PHP:-/usr/local/bin/php}"
OCC_SOCK_PHP="${OCC_SOCK_PHP:-$basedir/occ-sock.php}"
OCC_SOCK="${OCC_SOCK:-/run/nc-neighbour/occ.sock}"
OCC="${OCC:-/var/www/html/occ}"
export PHP OCC_SOCK_PHP OCC_SOCK OCC

if [ "$(id -u)" -eq 0 ] && getent passwd www-data >/dev/null 2>&1; then
	exec su -s /bin/sh www-data -c 'exec "$1"' _ "$self"
fi

while true; do
	"$PHP" "$OCC_SOCK_PHP" || true
	sleep 1
done
