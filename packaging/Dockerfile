# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#
# Build environment for the release binary. AlmaLinux 8 has glibc 2.28, so the result runs on RHEL 8 and
# later and on Ubuntu 20.04 and later. Use packaging/build.sh.
FROM almalinux:8@sha256:768bedc30fe0a536adb0a65d2eddb7caad364e514fbddd0ae9e026975f590342
# Without this, dnf waits forever for a mirror that has stalled.
RUN printf 'minrate=200k\ntimeout=10\n' >> /etc/dnf/dnf.conf
RUN dnf install -y gcc-toolset-14-gcc-c++ gcc-toolset-14-libstdc++-devel cmake make perl xz rdma-core-devel \
    && dnf clean all
SHELL ["/bin/bash", "-c"]
COPY versions.env /
WORKDIR /deps
RUN source /versions.env && source /opt/rh/gcc-toolset-14/enable && set -e \
    && curl -fsSL -o openssl.tar.gz "$OPENSSL_URL" && echo "$OPENSSL_SHA256  openssl.tar.gz" | sha256sum -c \
    && mkdir openssl && tar -xf openssl.tar.gz -C openssl --strip-components=1 && cd openssl \
    && ./Configure linux-x86_64 --prefix=/opt/static --libdir=lib --openssldir=/etc/ssl \
        no-shared no-module no-legacy no-tests no-docs no-apps no-autoload-config \
    && make -j"$(nproc)" > /dev/null && make install_sw > /dev/null
RUN source /versions.env && source /opt/rh/gcc-toolset-14/enable && set -e \
    && curl -fsSL -o curl.tar.xz "$CURL_URL" && echo "$CURL_SHA256  curl.tar.xz" | sha256sum -c \
    && mkdir curl && tar -xf curl.tar.xz -C curl --strip-components=1 && cd curl \
    && ./configure --prefix=/opt/static --with-openssl=/opt/static --disable-shared --enable-static \
        --disable-ftp --disable-file --disable-ldap --disable-ldaps --disable-rtsp --disable-dict --disable-telnet \
        --disable-tftp --disable-pop3 --disable-imap --disable-smb --disable-smtp --disable-gopher --disable-mqtt \
        --disable-manual --disable-docs --disable-websockets --disable-unix-sockets --disable-alt-svc --disable-hsts \
        --without-zlib --without-brotli --without-zstd --without-nghttp2 --without-libpsl --without-libidn2 \
        --without-libssh2 --without-ca-bundle --without-ca-path > /dev/null \
    && make -j"$(nproc)" -C lib > /dev/null && make -C lib install > /dev/null && make -C include install > /dev/null \
    && install -D -m 644 libcurl.pc /opt/static/lib/pkgconfig/libcurl.pc
