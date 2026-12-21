# vfs_davix

Thin C Samba VFS module over [davix+](https://github.com/ThorbenJ/davix-plus)
POSIX. Last object in `vfs objects`, like `ceph`. File I/O only calls
`davix_params_set_*` and `davix_posix_*`. Nextcloud HTTP dialect (chunking)
stays in davix+.

| Role | Name |
|------|------|
| GitHub / folder | `ThorbenJ/smb-vfs-davix` |
| Source | `src/vfs_davix.c` |
| Installed module | `davix.so` |
| smb.conf | `vfs objects = catia fruit davix` |

Samba loads `${vfs_modules_dir}/${token}.so`. Config token is **`davix`**.

License: LGPL-2.1-or-later. Copyright Thorben Jändling 2026.

## Built against

- Samba **4.25.3** on Fedora 45 (`quay.io/samba.org/samba-server:default-fedora-any`
  `@sha256:130246d8aaa455c1267491fa7aa643cbc00dc2c6d0f84269cb15fee4e7305216`)
- davix+ **v2026.12.18b**
- Module dir on that image: `/usr/lib64/samba/vfs/`

A `.so` is not universal. Rebuild when the container Samba minor (VFS
interface) moves. Tarball overlays `/usr` on that image and **bundles
`libdavix+.so`**.

Out-of-tree compile needs a **configured and waf-built** Samba 4.25.3 source
tree (`includes.h` / generated NDR). Distro `samba-devel` is not enough.

davix+ **v2026.12.18b** is linked against `libssl.so.3` and `libxml2.so.2`.
Fedora 45 ships `libssl.so.4` and `libxml2.so.16`. Until davix+ is rebuilt
for this image, install `openssl3-libs` and `libxml2_2.13` on the runtime
container. smbd on this pin **loads** `davix.so` (VFS init succeeds).

## Stack

```
vfs objects = catia fruit davix
path = /
kernel share modes = no
```

davix last. Create Davix Context only in the smbd **child**, in `connect()`.
Per share-connect (per authenticated user), not one Context for the whole
child. Do not inherit Context across `fork()`. Do not `dlclose` the module.

Parametric strings (`%U`, `%h`, …) expand the Samba way.

## Modes

### Password file (tests / non-sidecar)

```
davix:protocol = nextcloud
davix:files root = http://127.0.0.1/remote.php/dav/files/%U/
davix:uploads root = http://127.0.0.1/remote.php/dav/uploads/%U/
davix:userid = %U
davix:username = %U
davix:password file = /var/lib/vfs-davix/tokens/%U
davix:staging directory = /var/cache/vfs-davix
```

User A’s SMB login maps to A’s Nextcloud home; user B to B’s. One token file
per user. This is the only path that stores a secret on disk.

### Nextcloud sidecar

After Samba has authenticated, `connect()` maps `%U` onto a Nextcloud device
token:

1. Look up `%U` in a **single POSIX shm** cache shared by all smbd children
   (`shm_open("/vfs-davix-tokens")`, mode 0600, tmpfs — not a disk file).
2. Miss: mint via `occ` (`user:auth-tokens:list|delete|add`). No matching NC
   user → fail this share connect.
3. Token **name** identifies **this** Samba, default `Samba@%h`. It does not
   include the NC userid. Only tokens with that exact name are
   deleted-and-recreated. A separate Samba pod must set the advertised FQDN
   (`Samba@nextcloud.testdev.lan`); `%h` in a pod is the pod hostname.
4. Store the secret in shm and pass it to `davix_params_set_login_password`.

Sidecar never writes token files. `davix:password file` on a sidecar share
fails the tcon. Password-file mode (`davix:sidecar = no`) stays for tests.

`davix:occ protocol` is **`local`** (default) or **`k8s`**. Anything else
fails the tcon. Sidecar requires `davix:occ`. Token add uses
`--no-interaction` (not `--password-from-env`; empty `NC_PASS` is an error).
The secret may sit on the next line after `app password:`.

**local** — Samba can see Nextcloud’s php/occ (same host, or html mounted
here). Optional `davix:occ user` setuid when euid is 0.

```
davix:sidecar = yes
davix:occ protocol = local
davix:occ = /var/www/html/occ
davix:php = php
davix:occ user = www-data
davix:token name = Samba@%h
```

**k8s** — Samba is a separate pod. vfs `execvp`s `davix:k8s kubectl`
(default `kubectl`) with the in-cluster ServiceAccount mount. `davix:occ user`
is ignored (setuid would drop the SA token). Overlay images do not ship
kubectl; the runtime image or PATH must provide it.

```
davix:sidecar = yes
davix:occ protocol = k8s
davix:occ = /var/www/html/occ
davix:php = php
davix:k8s namespace = nextcloud
davix:k8s container = nextcloud
davix:k8s deployment = nextcloud
davix:token name = Samba@nextcloud.testdev.lan
```

`davix:k8s pod` if set wins over deployment (`pod/NAME` vs `deploy/NAME`).
Empty namespace reads `/var/run/secrets/kubernetes.io/serviceaccount/namespace`.
Empty container defaults `nextcloud`. Empty kubectl defaults `kubectl`.
Requires `davix:occ` and **deployment or pod**.

```
kubectl exec -n NS -c CONTAINER TARGET -- php occ user:auth-tokens:…
```

`davix:occ timeout` still bounds the child (waitpid). Do not pass
`--request-timeout` to kubectl: kubectl 1.37 treats that flag as a URL
query and drops in-cluster config (`localhost:8080`). `deploy/NAME`
needs Role `get` on `deployments` in `apps` plus `get`/`list` pods and
`create` `pods/exec`.

WebDAV roots for a separate pod are the Nextcloud Service, not loopback. This
module only expands `davix:files root` / `uploads root`.

On davix authentication failure (`AuthenticationError` /
`LoginPasswordError`), remint once and retry. File `PermissionRefused` is not
a remint.

Named POSIX shm may outlive smbd until reboot or `shm_unlink`. Node reboot
drops keys.

Default sidecar is off.

See `conf/smb.conf.example`. Mint tests: `tests/run-occ-mint.sh` on Linux
(gcc; fake-occ / fake-kubectl).

## Build

Out-of-tree VFS needs **Samba source** of the same version as runtime smbd
(distro `samba-devel` does not ship `includes.h` / `vfs.h`).

```
podman build -t vfs-davix -f Containerfile .
```

Local smoke uses `/opt/podman/bin/podman` on the operator Mac. Overlay the
release tarball onto `samba-server:default-fedora-any`.

## Releases

GitHub Actions (when origin exists) builds `vfs-davix-linux-amd64.tar.gz` and
`vfs-davix-linux-arm64.tar.gz` on tags `v*.*.*`. First tag can be `v0.1.0`.
Independent of the davix+ library version.
