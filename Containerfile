# Build vfs_davix against Fedora matching
# quay.io/samba.org/samba-server:default-fedora-any (Fedora 45 / Samba 4.25.3).
ARG FEDORA_VERSION=45
FROM fedora:${FEDORA_VERSION}

ARG SAMBA_VERSION=4.25.3
ARG DAVIXPLUS_TAG=v2026.12.18b
ARG DAVIXPLUS_SHA256
ARG TARGETARCH=amd64

ENV SAMBA_VERSION=${SAMBA_VERSION} \
    DAVIXPLUS_TAG=${DAVIXPLUS_TAG} \
    DAVIXPLUS_SHA256=${DAVIXPLUS_SHA256} \
    TARGETARCH=${TARGETARCH}

RUN dnf -y install \
        gcc gcc-c++ cmake ninja-build pkgconf-pkg-config \
        python3 perl perl-Parse-Yapp tar gzip curl ca-certificates \
        flex bison \
        gnutls-devel jansson-devel libacl-devel libattr-devel \
        libtasn1-devel libxcrypt-devel openldap-devel pam-devel \
        popt-devel readline-devel zlib-devel libuuid-devel \
        libarchive-devel dbus-devel cups-devel lmdb-devel libicu-devel \
        libtalloc-devel libtevent-devel libtdb-devel libldb-devel \
        samba-devel \
    && dnf clean all

# Samba source: out-of-tree VFS needs configured includes.h / vfs.h.
# Keep this layer before COPY so source edits do not re-run waf.
RUN curl -fsSL -o /tmp/samba.tar.gz \
        "https://download.samba.org/pub/samba/stable/samba-${SAMBA_VERSION}.tar.gz" \
    && mkdir -p /opt/samba-src \
    && tar -C /opt/samba-src --strip-components=1 -xzf /tmp/samba.tar.gz \
    && rm /tmp/samba.tar.gz \
    && cd /opt/samba-src \
    && ./configure --without-ad-dc --disable-python --without-gpgme

# includes.h needs generated NDR / param headers (not produced by configure).
RUN cd /opt/samba-src && \
    PYTHONHASHSEED=1 WAF_MAKE=1 python3 ./buildtools/bin/waf build -j"$(nproc)"

# davix+ release tarball. PAIR: amd64|arm64.
# GHA ubuntu may ship usr/lib (arm64) or usr/lib64 (amd64); Fedora wants lib64.
RUN pair="${TARGETARCH}"; \
    if [ "$pair" = "arm64" ] || [ "$pair" = "aarch64" ]; then pair=arm64; \
    else pair=amd64; fi; \
    url="https://github.com/ThorbenJ/davix-plus/releases/download/${DAVIXPLUS_TAG}/libdavixplus-linux-${pair}.tar.gz"; \
    curl -fsSL -o /tmp/davixplus.tar.gz "$url"; \
    if [ -n "$DAVIXPLUS_SHA256" ]; then \
      echo "${DAVIXPLUS_SHA256}  /tmp/davixplus.tar.gz" | sha256sum -c -; \
    fi; \
    tar -C / -xzf /tmp/davixplus.tar.gz; \
    rm /tmp/davixplus.tar.gz; \
    if [ -e /usr/lib/libdavix+.so ] && [ ! -e /usr/lib64/libdavix+.so ]; then \
      mkdir -p /usr/lib64/pkgconfig; \
      cp -a /usr/lib/libdavix+* /usr/lib64/; \
      if [ -f /usr/lib/pkgconfig/davix+.pc ]; then \
        sed -e 's|\${prefix}/lib|\${prefix}/lib64|g' \
          /usr/lib/pkgconfig/davix+.pc > /usr/lib64/pkgconfig/davix+.pc; \
      fi; \
    fi; \
    ldconfig; \
    PKG_CONFIG_PATH=/usr/lib64/pkgconfig pkg-config --exists davix+

ENV PKG_CONFIG_PATH=/usr/lib64/pkgconfig

WORKDIR /src
COPY . /src

RUN set -eux; \
    cmake -S /src -B /build -G Ninja \
        -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DSAMBA_SOURCE_DIR=/opt/samba-src \
        -DCMAKE_INSTALL_PREFIX=/usr \
        -DCMAKE_INSTALL_LIBDIR=lib64; \
    cmake --build /build; \
    cmake --install /build --prefix /stage/usr; \
    mkdir -p /stage/usr/lib64 /stage/usr/lib64/pkgconfig; \
    cp -a /usr/lib64/libdavix+* /stage/usr/lib64/; \
    cp -a /usr/lib64/pkgconfig/davix+.pc /stage/usr/lib64/pkgconfig/; \
    pair="${TARGETARCH}"; \
    if [ "$pair" = "arm64" ] || [ "$pair" = "aarch64" ]; then pair=arm64; else pair=amd64; fi; \
    mkdir -p /out; \
    tar -C /stage -czf "/out/vfs-davix-linux-${pair}.tar.gz" usr; \
    tar -tzf "/out/vfs-davix-linux-${pair}.tar.gz" | grep -E 'samba/vfs/davix\.so|libdavix\+'; \
    if tar -tzf "/out/vfs-davix-linux-${pair}.tar.gz" | grep -E 'occ-sock'; then \
      echo "occ-sock must not ship in the tarball" >&2; exit 1; \
    fi; \
    ls -l /out

CMD ["ls", "-l", "/out"]
