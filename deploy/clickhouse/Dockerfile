FROM clickhouse/clickhouse-server:25.8.33.6-alpine
# Apply Alpine security updates in a repo-owned layer. The exact 25.8 patch
# pin preserves the schema/dev topology while remediating upstream OS-package
# lag (busybox/openssl/musl/zlib) instead of suppressing those findings.
RUN apk upgrade --update-cache --no-cache \
    busybox ssl_client libcrypto3 libssl3 zlib musl musl-utils
