FROM redis:7.4.12-alpine3.22
# Apply Alpine security updates in a repo-owned layer. Upstream image tags lag
# the apk security repository even after fixed busybox/openssl/zlib packages
# are published; this keeps the dev-only Redis topology scan-clean without
# weakening the Trivy gate.
RUN apk upgrade --update-cache --no-cache \
    busybox ssl_client libcrypto3 libssl3 zlib musl musl-utils
