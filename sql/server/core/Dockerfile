FROM skiplabs/skiplang:0.41.1

WORKDIR /work
COPY skiplang/prelude /work/skiplang/prelude
COPY skiplang/sknet /work/skiplang/sknet
COPY sql/server-sk /work/sql/server-sk

WORKDIR /work/sql/server-sk
RUN skargo build --release --bin skdb-server

USER ubuntu
