# SPDX-License-Identifier: LGPL-2.1-or-later
FROM ubuntu:24.04

ARG DEBIAN_FRONTEND=noninteractive
ARG REVISION=""

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
       libblkid1 \
       libcap2 \
       libcurl4t64 \
       libexpat1 \
       libicu74 \
       libldap2 \
       liblmdb0 \
       liblua5.4-0 \
       liblz4-1 \
       libsnappy1v5 \
       libsqlite3-0 \
       libssl3t64 \
       libthrift-0.19.0t64 \
       libudev1 \
       libzstd1 \
    && rm -rf /var/lib/apt/lists/*

RUN groupadd -g 10001 tiering && useradd -u 10001 -g 10001 -M -s /usr/sbin/nologin tiering

COPY artifact/rgw-tier-transitiond /opt/rgw-tier-transitiond/bin/rgw-tier-transitiond
COPY artifact/librados.so.2 /opt/rgw-tier-transitiond/lib/librados.so.2
COPY artifact/libceph-common.so.2 /opt/rgw-tier-transitiond/lib/libceph-common.so.2

ENV PATH="/opt/rgw-tier-transitiond/bin:$PATH"
ENV LD_LIBRARY_PATH=/opt/rgw-tier-transitiond/lib

LABEL org.opencontainers.image.revision=$REVISION
LABEL org.opencontainers.image.source=https://github.com/strycks/rgw-intelligent-tiering
LABEL io.ceph.release=v21.2.2

USER 10001:10001

ENTRYPOINT ["/opt/rgw-tier-transitiond/bin/rgw-tier-transitiond"]
CMD ["--config", "/opt/rgw-tiering/transition/config.json"]
