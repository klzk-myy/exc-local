FROM golang:1.26.12-bookworm AS launcher-build
# Rebuild Trino's airlift launcher with the patched Go toolchain and x/text.
# The binary embedded in trinodb/trino:484 is built from this exact upstream
# commit but with older dependency/toolchain versions. The source archive is
# commit- and digest-pinned.
ARG LAUNCHER_SHA256=8115cdf8b64d600744d2394abf58774b38240785494766c2bf9a68392cd786ed
RUN curl -fsSL -o /tmp/launcher.tar.gz https://github.com/airlift/launcher/archive/55cda05870182df2be6b7bb081989bbb4253611a.tar.gz \
    && echo "$LAUNCHER_SHA256  /tmp/launcher.tar.gz" | sha256sum -c - \
    && tar -xzf /tmp/launcher.tar.gz -C /tmp \
    && cd /tmp/launcher-55cda05870182df2be6b7bb081989bbb4253611a/src/main/go \
    && go mod edit -require=golang.org/x/text@v0.41.0 \
    && go mod tidy \
    && CGO_ENABLED=0 GOOS=linux GOARCH=amd64 go build -trimpath \
       -ldflags='-s -w -extldflags=-static -X launcher/args.Version=321' \
       -o /out/launcher .

FROM trinodb/trino:484
USER root
COPY --from=launcher-build --chown=trino:trino /out/launcher /usr/lib/trino/bin/linux-amd64/launcher
# This deployment configures only hive, clickhouse, and postgresql catalogs.
# Drop unused high-attack-surface plugin trees whose bundled dependencies are
# flagged by the image gate (iceberg/ranger/secrets); do not suppress them.
RUN chmod 0755 /usr/lib/trino/bin/linux-amd64/launcher \
    && rm -rf /usr/lib/trino/plugin/iceberg /usr/lib/trino/plugin/ranger /usr/lib/trino/secrets-plugin
USER trino
