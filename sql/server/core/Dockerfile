FROM skiplabs/skiplang:0.41.1

WORKDIR /work
COPY skiplang/prelude /work/skiplang/prelude
COPY skiplang/sknet /work/skiplang/sknet
COPY sql/server-sk /work/sql/server-sk

WORKDIR /work/sql/server-sk
RUN skargo build --release --bin skdb-server

USER ubuntu

HEALTHCHECK --interval=30s --timeout=5s --start-period=5s --retries=3 \
  CMD test -x /work/sql/server-sk/target/host/release/skdb-server || exit 1
