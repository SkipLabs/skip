#!/usr/bin/env bash
# End-to-end standalone C DLL test for `[[bind]] lang = "c"` + `Cli.ReactiveGraphCli`:
#   1. Builds `libsvc_v1.so` + `bindings.generated.h` via `skc --emit=cdylib --module`.
#   2. Runs 4 concurrent OS processes (C99 client using `fork()`) writing to the
#      same persistent `state.db` through `ReactiveGraphCli` (default `runForked` + CAS).
#   3. Hot-reloads to `libsvc_v2.so` (changed reactive mapper formula) on the
#      EXACT same `state.db`, verifying zero data loss and live recomputation.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
COMPILER_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
REPO_ROOT="$(cd "$COMPILER_DIR/../.." && pwd)"
SKC="${SKC:-$COMPILER_DIR/stage1/bin/skc}"

if [ ! -x "$SKC" ]; then
  echo "error: skc not found at $SKC (run 'make STAGE=1' first)" >&2
  exit 1
fi

WORK=$(mktemp -d /tmp/sk-dll-conc-hotreload.XXXXXX)
trap 'rm -rf "$WORK"' EXIT

mkdir -p "$WORK/pic_rt" "$WORK/pic_sysroot"

# 1. Build PIC runtime archives + PIC libstd.sklib + PIC libcli.sklib.
BUILD_SCRIPT=$(find "$COMPILER_DIR/stage1/target" -name 'build-script-std' -type f | head -n 1)
if [ -z "$BUILD_SCRIPT" ]; then
  echo "error: build-script-std not found under $COMPILER_DIR/stage1/target" >&2
  exit 1
fi
(
  cd "$REPO_ROOT/skiplang/prelude"
  SKARGO_MANIFEST_DIR="$REPO_ROOT/skiplang/prelude" \
  OUT_DIR="$WORK/pic_rt" \
  NAME=std \
  PROFILE=release \
  OPT_LEVEL=2 \
  DEBUG=false \
  VERBOSE=false \
  HOST=x86_64-pc-linux-gnu \
  TARGET=x86_64-pc-linux-gnu \
  RELOCATION_MODEL=pic \
  CC_JOBS=1 \
  "$BUILD_SCRIPT" >/dev/null
)

mapfile -t STD_SRCS < <(find "$REPO_ROOT/skiplang/prelude/src" -name '*.sk' | sort)
SKC_PREAMBLE="$REPO_ROOT/skiplang/prelude/preamble/preamble64.ll" \
  "$SKC" --one-shot --emit=sklib --sklib-name std --no-std \
  "${STD_SRCS[@]}" \
  "$WORK/pic_rt/libskip_runtime.a" \
  "$WORK/pic_rt/libskip_runtime64.a" \
  "$WORK/pic_rt/libbacktrace.a" \
  -o "$WORK/pic_sysroot/libstd.sklib"

mapfile -t CLI_SRCS < <(find "$REPO_ROOT/skiplang/cli/src" -name '*.sk' | sort)
"$SKC" --one-shot --emit=sklib --sklib-name cli --sysroot "$WORK/pic_sysroot" \
  "${CLI_SRCS[@]}" \
  -o "$WORK/pic_sysroot/libcli.sklib"

# Helper to emit a Skip DLL source with a configurable mapper formula.
write_svc_sk() {
  local out_file="$1"
  local formula="$2"
  cat > "$out_file" <<EOF
module Svc;

private const kInDir: SKStore.DirName = SKStore.DirName::create("/svc/in/");
private const kOutDir: SKStore.DirName = SKStore.DirName::create("/svc/out/");

private fun openSession(dbPath: String): mutable Cli.ReactiveGraphCliSession {
  cmd = Cli.Command("svc").reactiveArgs();
  args = Cli.parseArgsFrom(
    cmd,
    Array["--state-db", dbPath, "--slot", "dllsvc", "--capacity", "64M"],
  );
  session = Cli.ReactiveGraphCli::open(args);
  session.addStage{
    id => "compute",
    build => (g, _) ~> {
      inp = g.input(SKStore.SID::keyType, SKStore.IntFile::type, kInDir);
      _ = g.map(
        inp,
        SKStore.SID::keyType,
        SKStore.IntFile::type,
        kOutDir,
        (_, w, k, vs) ~> {
          v = vs.first.value;
          w.set(k, SKStore.IntFile(${formula}))
        },
      )
    },
  };
  session
}

@export("svc_put_worker_batch")
fun svcPutWorkerBatch(dbPath: String, workerId: Int, count: Int): Int {
  inH = SKStore.EHandle(SKStore.SID::keyType, SKStore.IntFile::type, kInDir);
  outH = SKStore.EHandle(SKStore.SID::keyType, SKStore.IntFile::type, kOutDir);
  // Reuse ONE ReactiveGraphCli session across all writes in this worker so
  // call #1 reconciles via graph.run and calls #2..count exercise
  // ContextGraph.runForked concurrently on the shared state.db.
  // Do NOT call session.close(): in Persistent mode, ReactiveGraphCliSession.close()
  // deletes the named slots and System Context from state.db (ReactiveGraphCli.sk).
  session = openSession(dbPath);
  cmd = Cli.Command("svc").reactiveArgs();
  args = Cli.parseArgsFrom(
    cmd,
    Array["--state-db", dbPath, "--slot", "dllsvc", "--capacity", "64M"],
  );
  lastVal = 0;
  for (j in Range(1, count + 1)) {
    key = "w" + workerId.toString() + "_" + j.toString();
    val = workerId * 10 + j;
    _ = session.run{
      args,
      extraInputs => Map[
        "compute" => tx ~> tx.set(inH, SKStore.SID(key), SKStore.IntFile(val)),
      ],
    };
    !lastVal = session.read("compute", ctx ->
      outH.unsafeGet(ctx, SKStore.SID(key)).value
    )
  };
  lastVal
}

@export("svc_put")
fun svcPut(dbPath: String, key: String, val: Int): Int {
  inH = SKStore.EHandle(SKStore.SID::keyType, SKStore.IntFile::type, kInDir);
  outH = SKStore.EHandle(SKStore.SID::keyType, SKStore.IntFile::type, kOutDir);
  session = openSession(dbPath);
  cmd = Cli.Command("svc").reactiveArgs();
  args = Cli.parseArgsFrom(
    cmd,
    Array["--state-db", dbPath, "--slot", "dllsvc", "--capacity", "64M"],
  );
  _ = session.run{
    args,
    extraInputs => Map[
      "compute" => tx ~> tx.set(inH, SKStore.SID(key), SKStore.IntFile(val)),
    ],
  };
  session.read("compute", ctx -> outH.unsafeGet(ctx, SKStore.SID(key)).value)
}

@export("svc_get")
fun svcGet(dbPath: String, key: String): Int {
  outH = SKStore.EHandle(SKStore.SID::keyType, SKStore.IntFile::type, kOutDir);
  session = openSession(dbPath);
  cmd = Cli.Command("svc").reactiveArgs();
  args = Cli.parseArgsFrom(
    cmd,
    Array["--state-db", dbPath, "--slot", "dllsvc", "--capacity", "64M"],
  );
  _ = session.run{args};
  session.read("compute", ctx ->
    outH.unsafeMaybeGet(ctx, SKStore.SID(key)).map(f -> f.value).default(-1)
  )
}

@export("svc_count")
fun svcCount(dbPath: String): Int {
  outH = SKStore.EHandle(SKStore.SID::keyType, SKStore.IntFile::type, kOutDir);
  session = openSession(dbPath);
  cmd = Cli.Command("svc").reactiveArgs();
  args = Cli.parseArgsFrom(
    cmd,
    Array["--state-db", dbPath, "--slot", "dllsvc", "--capacity", "64M"],
  );
  _ = session.run{args};
  session.read("compute", ctx ->
    ctx.unsafeGetEagerDir(outH.dirName).keys().size()
  )
}

module end;
EOF
}

# 2. Build DLL v1 (`val * 10`) + bindings.generated.h.
mkdir -p "$WORK/v1" "$WORK/v2"
write_svc_sk "$WORK/v1/svc.sk" "v * 10"
cat > "$WORK/v1/build.toml" <<'EOF'
[module]
name = "svc_v1"
sources = ["svc.sk"]

[[bind]]
name = "c"
lang = "c"
out = "include"
EOF
"$SKC" --one-shot --emit=cdylib --sysroot "$WORK/pic_sysroot" -L "$WORK/pic_sysroot" -l cli \
  --module "$WORK/v1/build.toml" -o "$WORK/v1/libsvc_v1.so"
test -f "$WORK/v1/include/bindings.generated.h"
test -z "$(find "$WORK/v1" -name '*abi*.json')"

# 3. Build DLL v2 (`val * 100 + 7`) + bindings.generated.h.
write_svc_sk "$WORK/v2/svc.sk" "v * 100 + 7"
cat > "$WORK/v2/build.toml" <<'EOF'
[module]
name = "svc_v2"
sources = ["svc.sk"]

[[bind]]
name = "c"
lang = "c"
out = "include"
EOF
"$SKC" --one-shot --emit=cdylib --sysroot "$WORK/pic_sysroot" -L "$WORK/pic_sysroot" -l cli \
  --module "$WORK/v2/build.toml" -o "$WORK/v2/libsvc_v2.so"
test -f "$WORK/v2/include/bindings.generated.h"

# 4. C99 concurrency driver against libsvc_v1.so:
#    - seeds state.db
#    - forks 4 concurrent OS processes, each writing 5 keys (20 writes total)
#    - verifies all 20 keys + v1 computed values exist with zero lost writes.
cat > "$WORK/client_v1.c" <<'EOF'
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
#include "bindings.generated.h"

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__,     \
              #cond);                                                        \
      return 1;                                                              \
    }                                                                        \
  } while (0)

int main(int argc, char** argv) {
  CHECK(argc == 2);
  const char* db = argv[1];

  /* Seed state.db in parent so all children hit concurrent fork+merge on shared state.db. */
  pid_t seed = fork();
  CHECK(seed >= 0);
  if (seed == 0) {
    SKIP_initializeSkip();
    void* obs = SKIP_new_Obstack();
    int64_t r = svc_put(sk_str_from_cstr(db), sk_str_from_cstr("seed"), 1);
    SKIP_destroy_Obstack(obs);
    _exit(r == 10 ? 0 : 2);
  }
  int st = 0;
  pid_t sw = waitpid(seed, &st, 0);
  CHECK(sw == seed && WIFEXITED(st) && WEXITSTATUS(st) == 0);

  const int kWorkers = 4;
  const int kPerWorker = 5;
  pid_t pids[4];
  for (int w = 0; w < kWorkers; w++) {
    pid_t p = fork();
    CHECK(p >= 0);
    if (p == 0) {
      SKIP_initializeSkip();
      void* obs = SKIP_new_Obstack();
      int64_t expected_last = (int64_t)(w * 10 + kPerWorker) * 10;
      int64_t got = svc_put_worker_batch(sk_str_from_cstr(db), w, kPerWorker);
      SKIP_destroy_Obstack(obs);
      if (got != expected_last) {
        fprintf(stderr, "worker %d: expected last %lld got %lld\n",
                w, (long long)expected_last, (long long)got);
        _exit(2);
      }
      _exit(0);
    }
    pids[w] = p;
  }

  for (int w = 0; w < kWorkers; w++) {
    int wst = 0;
    pid_t wp = waitpid(pids[w], &wst, 0);
    CHECK(wp == pids[w]);
    if (!WIFEXITED(wst) || WEXITSTATUS(wst) != 0) {
      fprintf(stderr, "worker %d failed with status %d\n", w, wst);
      return 1;
    }
  }

  /* Verify all 21 keys (seed + 4*5) are present with exact v1 values. */
  SKIP_initializeSkip();
  void* obs = SKIP_new_Obstack();
  int64_t total = svc_count(sk_str_from_cstr(db));
  CHECK(total == 1 + kWorkers * kPerWorker);
  for (int w = 0; w < kWorkers; w++) {
    for (int j = 1; j <= kPerWorker; j++) {
      char key[32];
      snprintf(key, sizeof(key), "w%d_%d", w, j);
      int64_t got = svc_get(sk_str_from_cstr(db), sk_str_from_cstr(key));
      CHECK(got == (int64_t)(w * 10 + j) * 10);
    }
  }
  SKIP_destroy_Obstack(obs);
  printf("V1_CONCURRENCY_OK:count=%lld\n", (long long)total);
  return 0;
}
EOF

clang -std=c99 -Wall -Wextra -Werror "$WORK/client_v1.c" \
  -I"$WORK/v1/include" -L"$WORK/v1" -lsvc_v1 -Wl,-rpath,"$WORK/v1" \
  -o "$WORK/client_v1"

# 5. C99 hot-reload client against libsvc_v2.so opening the EXACT same state.db:
#    - verifies all 21 v1 keys survived and were recomputed to `val * 100 + 7`
#    - writes a new v2 key and verifies count == 22.
cat > "$WORK/client_v2.c" <<'EOF'
#include <stdio.h>
#include "bindings.generated.h"

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__,     \
              #cond);                                                        \
      return 1;                                                              \
    }                                                                        \
  } while (0)

int main(int argc, char** argv) {
  CHECK(argc == 2);
  const char* db = argv[1];

  SKIP_initializeSkip();
  void* obs = SKIP_new_Obstack();

  int64_t seed_v2 = svc_get(sk_str_from_cstr(db), sk_str_from_cstr("seed"));
  CHECK(seed_v2 == 107);
  for (int w = 0; w < 4; w++) {
    for (int j = 1; j <= 5; j++) {
      char key[32];
      snprintf(key, sizeof(key), "w%d_%d", w, j);
      int64_t expected = (int64_t)(w * 10 + j) * 100 + 7;
      int64_t got = svc_get(sk_str_from_cstr(db), sk_str_from_cstr(key));
      if (got != expected) {
        fprintf(stderr, "hot-reload key %s: expected %lld got %lld\n",
                key, (long long)expected, (long long)got);
        return 1;
      }
    }
  }

  int64_t v2r = svc_put(sk_str_from_cstr(db), sk_str_from_cstr("v2_new"), 3);
  CHECK(v2r == 307);
  int64_t total = svc_count(sk_str_from_cstr(db));
  CHECK(total == 22);

  SKIP_destroy_Obstack(obs);
  printf("V2_HOTRELOAD_OK:count=%lld:v2_new=%lld\n", (long long)total, (long long)v2r);
  return 0;
}
EOF

clang -std=c99 -Wall -Wextra -Werror "$WORK/client_v2.c" \
  -I"$WORK/v2/include" -L"$WORK/v2" -lsvc_v2 -Wl,-rpath,"$WORK/v2" \
  -o "$WORK/client_v2"

STATE_DB="$WORK/shared_state.db"
"$WORK/client_v1" "$STATE_DB"
"$WORK/client_v2" "$STATE_DB"
echo "ALL DLL CONCURRENCY + HOT-RELOAD CHECKS PASSED!"
