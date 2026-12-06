FROM ubuntu:26.10 AS build

RUN apt-get update \
    && apt-get install -y --no-install-recommends build-essential ca-certificates cmake libssl-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . .

ARG MONOBLOK_VERSION
ARG MONOBLOK_GIT_COMMIT
RUN cmake -S . -B /build -DCMAKE_BUILD_TYPE=Release \
        -DMONOBLOK_VERSION="${MONOBLOK_VERSION#v}" -DMONOBLOK_GIT_COMMIT="${MONOBLOK_GIT_COMMIT}" \
    && cmake --build /build --target monoblok --parallel 4

# Preserve the Ubuntu loader paths, OpenSSL providers and trust store in scratch.
RUN set -eu; \
    install -d -m 1777 /rootfs/tmp; \
    install -d -o 65532 -g 65532 /rootfs/home/nonroot; \
    cd /; \
    tar -cf /tmp/runtime.tar lib usr/lib*/ld-linux* usr/lib/*-linux-gnu/ld-linux* \
        usr/lib/*-linux-gnu/libc.so.6 usr/lib/*-linux-gnu/libm.so.6 \
        usr/lib/*-linux-gnu/libssl.so.4 usr/lib/*-linux-gnu/libcrypto.so.4 \
        usr/lib/*-linux-gnu/libz.so.1* usr/lib/*-linux-gnu/libzstd.so.1* \
        usr/lib/*-linux-gnu/ossl-modules \
        usr/lib/ssl/openssl.cnf usr/lib/ssl/cert.pem usr/lib/ssl/certs usr/lib/ssl/private \
        etc/ssl etc/nsswitch.conf usr/share/ca-certificates \
        usr/share/doc/libc6/copyright usr/share/doc/libssl4/copyright \
        usr/share/doc/openssl/copyright usr/share/doc/openssl-provider-legacy/copyright \
        usr/share/doc/libzstd1/copyright usr/share/doc/zlib1g/copyright \
        usr/share/doc/ca-certificates/copyright; \
    tar -xf /tmp/runtime.tar -C /rootfs; \
    rm /tmp/runtime.tar; \
    if [ -L /lib64 ]; then cp -a /lib64 /rootfs/; fi; \
    printf 'root:x:0:0:root:/root:/sbin/nologin\nnonroot:x:65532:65532:nonroot:/home/nonroot:/sbin/nologin\n' > /rootfs/etc/passwd; \
    printf 'root:x:0:\nnonroot:x:65532:\n' > /rootfs/etc/group

FROM scratch
COPY --from=build /rootfs /
COPY --from=build /build/monoblok /usr/local/bin/monoblok
COPY patchbay.edn /etc/monoblok/patchbay.edn

ENV SSL_CERT_FILE=/etc/ssl/certs/ca-certificates.crt
EXPOSE 4222

USER 65532:65532
ENTRYPOINT ["/usr/local/bin/monoblok"]
CMD ["--port", "4222", "--patchbay", "/etc/monoblok/patchbay.edn"]
