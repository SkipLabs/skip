FROM skiplabs/skdb:0.10.0 AS skdb
FROM skiplabs/skiplang:0.41.1 AS skgw

WORKDIR /work
COPY skiplang/prelude /work/skiplang/prelude
COPY skiplang/sknet /work/skiplang/sknet
COPY sql/server-sk /work/sql/server-sk

WORKDIR /work/sql/server-sk
RUN skargo build --release --bin skdb-server

################################################################################
# Build the development image by copying out artifacts
################################################################################

FROM ubuntu:24.04 AS dev

WORKDIR /skdb

COPY --link --from=skdb /skdb/build ./build
COPY --link --from=skgw /work/sql/server-sk/target/host/release/skdb-server /skdb/build/skdb-server
COPY --link sql/server/dev/start_dev.sh /skdb/build/start.sh

RUN mkdir -p /var/db && chown -R ubuntu:ubuntu /skdb /var/db

USER ubuntu

HEALTHCHECK --interval=30s --timeout=5s --start-period=10s --retries=3 \
  CMD bash -c '</dev/tcp/127.0.0.1/3586' || exit 1

ENTRYPOINT ["/skdb/build/start.sh"]
