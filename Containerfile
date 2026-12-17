# Build vfs_davix against Fedora matching quay.io/samba.org/samba-server:latest
# (Fedora 45 / Samba 4.25.3 at pin time).
ARG FEDORA_VERSION=45
FROM fedora:${FEDORA_VERSION}

ARG SAMBA_VERSION=4.25.3
ARG DAVIXPLUS_TAG=v2026.12.17a
ARG DAVIXPLUS_SHA256
ARG TARGETARCH=amd64

ENV SAMBA_VERSION=${SAMBA_VERSION} \
    DAVIXPLUS_TAG=${DAVIXPLUS_TAG} \
    DAVIXPLUS_SHA256=${DAVIXPLUS_SHA256} \
    TARGETARCH=${TARGETARCH}

RUN dnf -y install \
        gcc gcc-c++ cmake ninja-build pkgconf-pkg-config \
        python3 perl tar gzip curl ca-certificates \
        gnutls-devel jansson-devel libacl-devel libattr-devel \
        libtasn1-devel libxcrypt-devel openldap-devel pam-devel \
        popt-devel readline-devel zlib-devel libuuid-devel \
        libarchive-devel dbus-devel cups-devel \
        libtalloc-devel libtevent-devel libtdb-devel libldb-devel \
        samba-devel \
    && dnf clean all

WORKDIR /src
COPY . /src

# Samba source: out-of-tree VFS needs configured includes.h / vfs.h.
RUN curl -fsSL -o /tmp/samba.tar.gz \
        "https://download.samba.org/pub/samba/stable/samba-${SAMBA_VERSION}.tar.gz" \
    && mkdir -p /opt/samba-src \
    && tar -C /opt/samba-src --strip-components=1 -xzf /tmp/samba.tar.gz \
    && rm /tmp/samba.tar.gz \
    && cd /opt/samba-src \
    && ./configure --without-ad-dc --disable-python --without-gpgme \
         --without-cluster-support --disable-cups --without-lmdb \
         --without-fam --without-dmapi --without-profiling-data

# davix+ release tarball. PAIR: amd64|arm64. Layout is usr/lib64.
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
    ldconfig; \
    PKG_CONFIG_PATH=/usr/lib64/pkgconfig pkg-config --exists davix+

ENV PKG_CONFIG_PATH=/usr/lib64/pkgconfig

RUN cmake -S /src -B /build -G Ninja \
        -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DSAMBA_SOURCE_DIR=/opt/samba-src \
        -DCMAKE_INSTALL_PREFIX=/usr \
        -DCMAKE_INSTALL_LIBDIR=lib64 \
    && cmake --build /build \
    && cmake --install /build --prefix /stage/usr \
    && mkdir -p /stage/usr/lib64 /stage/usr/lib64/pkgconfig \
                /stage/usr/share/doc/vfs-davix \
    && cp -a /usr/lib64/libdavix+* /stage/usr/lib64/ \
    && cp -a /usr/lib64/pkgconfig/davix+.pc /stage/usr/lib64/pkgconfig/ \
    && cp /src/README.md /src/LICENSE /stage/usr/share/doc/vfs-davix/ \
    && pair="${TARGETARCH}"; \
       if [ "$pair" = "arm64" ] || [ "$pair" = "aarch64" ]; then pair=arm64; else pair=amd64; fi; \
       mkdir -p /out; \
       tar -C /stage -czf "/out/vfs-davix-linux-${pair}.tar.gz" usr; \
       ls -l /out

CMD ["ls", "-l", "/out"]
