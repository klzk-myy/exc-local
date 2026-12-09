FROM golang:1.26.12-bookworm AS gosu-build
# Build the container-entrypoint privilege-drop helper with the patched Go
# toolchain instead of inheriting postgres's upstream gosu binary (compiled
# with an older stdlib). The upstream 1.20 source archive is pinned by digest.
ARG GOSU_SHA256=207a2045e890d3ca3326027c5f585733085960b401a49dbc00e3bb628c054cf8
RUN curl -fsSL -o /tmp/gosu.tar.gz https://github.com/tianon/gosu/archive/refs/tags/1.20.tar.gz \
    && echo "$GOSU_SHA256  /tmp/gosu.tar.gz" | sha256sum -c - \
    && tar -xzf /tmp/gosu.tar.gz -C /tmp \
    && cd /tmp/gosu-1.20 \
    && CGO_ENABLED=0 GOOS=linux GOARCH=amd64 go build -trimpath -ldflags='-s -w' -o /out/gosu .

FROM postgres:16.16-bookworm
COPY --from=gosu-build /out/gosu /usr/local/bin/gosu

# pg_partman for trades daily partitioning (spec §5, Phase-01 Task 1.3.3).
# --only-upgrade libexpat1: upstream postgres:16-bookworm still ships
# deb12u3 (6 HIGH/CRITICAL CVEs, fixed in deb12u4); upgrade in the layer so
# the gate passes regardless of base-tag republish lag. Same for
# libpcre2-8-0 (CVE-2026-103111, fixed 10.42-1+deb12u2) and the perl 5.36
# family (CVE-2026-13221, fixed 5.36.0-7+deb12u4) — --only-upgrade never
# installs new packages, so this stays a patch-level bump of what the base
# image already ships. The PAM/zstd/zlib families are included for the same
# reason as their Debian security updates publish.
RUN chmod 0755 /usr/local/bin/gosu \
    && apt-get update \
    && apt-get install -y --no-install-recommends postgresql-16-partman \
    && apt-get install -y --only-upgrade --no-install-recommends \
       libexpat1 libpcre2-8-0 perl perl-base perl-modules-5.36 libperl5.36 \
       libpam0g libpam-modules libpam-modules-bin libpam-runtime \
       libzstd1 zlib1g zstd \
    && rm -rf /var/lib/apt/lists/*

# Auto-enable extensions on first init
RUN printf '%s\n' \
    'CREATE EXTENSION IF NOT EXISTS pg_partman;' \
    'CREATE EXTENSION IF NOT EXISTS pgcrypto;' \
    > /docker-entrypoint-initdb.d/00-extensions.sql
