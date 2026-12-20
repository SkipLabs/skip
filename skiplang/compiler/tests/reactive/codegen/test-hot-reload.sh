#!/usr/bin/env bash
# End-to-end regression test for cross-binary state.db hot reload:
# 1. B1 initializes a persistent state.db with an input dir, two derived
#    branches (branchA -> downA, branchB -> downB), a FeedDir on branchB,
#    and non-trivial named constants.
# 2. B3 changes the layout of live class `Item` -> rejected cleanly with
#    ERROR_MAPPING_SCHEMA_MISMATCH (46) without mutating state.db.
# 3. B2 shifts every `::ClosureN` index in buildGraph (by inserting an
#    unrelated lambda), changes only a transitive helper (`transformB`)
#    called by branchB's mapper (changing 1 of 50 keys), and updates/adds
#    named constants -> branchA & downA perform 0 recomputations, branchB
#    swaps its mapper in place with no FeedReset (FEED:DELTA:1), and downB
#    recomputes exactly 1 of 50 keys.
# 4. Re-running B2 on the updated state.db performs 0 recomputations across
#    all directories.
set -euo pipefail

SCENARIO="all"
VALID_SCENARIOS="all|core|adv-o0|adv-o0-chain|adv-o0-conc|adv-o0-scc|adv-o2"
while [ "$#" -gt 0 ]; do
  case "$1" in
    --scenario)
      if [ "$#" -lt 2 ]; then
        echo "error: --scenario requires a value ($VALID_SCENARIOS)" >&2
        exit 2
      fi
      SCENARIO="$2"
      shift 2
      ;;
    --scenario=*)
      SCENARIO="${1#*=}"
      shift
      ;;
    *)
      echo "error: unknown argument: $1" >&2
      exit 2
      ;;
  esac
done

case "$SCENARIO" in
  all|core|adv-o0|adv-o0-chain|adv-o0-conc|adv-o0-scc|adv-o2) ;;
  *)
    echo "error: invalid --scenario '$SCENARIO' (expected $VALID_SCENARIOS)" >&2
    exit 2
    ;;
esac

script_dir=$(cd "$(dirname "$0")" && pwd)
repo_root=$(cd "$script_dir/../../../../.." && pwd)
SKC=${SKC:-"$repo_root/skiplang/compiler/target/host/release/skc"}
STD_SKLIB=${STD_SKLIB:-"$repo_root/skiplang/prelude/target/host/release/libstd.sklib"}

if [ ! -x "$SKC" ]; then
  echo "error: SKC not found or not executable: $SKC" >&2
  exit 1
fi
if [ ! -f "$STD_SKLIB" ]; then
  echo "error: STD_SKLIB not found: $STD_SKLIB" >&2
  exit 1
fi

TMP=$(mktemp -d "${TMPDIR:-/tmp}/skip-hotreload-e2e.XXXXXXXX")
HOLDER_PID=""
CONC_PIDS=()
cleanup() {
  for p in ${CONC_PIDS[@]+"${CONC_PIDS[@]}"}; do
    kill "$p" 2>/dev/null || true
  done
  if [ -n "$HOLDER_PID" ]; then
    kill "$HOLDER_PID" 2>/dev/null || true
  fi
  wait 2>/dev/null || true
  rm -rf "$TMP"
}
trap cleanup EXIT
ln -s "$STD_SKLIB" "$TMP/libstd.sklib"

file_sha256() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$1" | awk '{print $1}'
  else
    shasum -a 256 "$1" | awk '{print $1}'
  fi
}

run_core() {
cat > "$TMP/b1.sk" <<'EOF'
const kTag: String = "v1";
const kNums: Array<Int> = Array[1, 2];

base class TagBase
class TagA(n: Int) extends TagBase
class TagB(n: Int) extends TagBase
class TaggedBox(x: TagA) extends SKStore.File
class Item(v: Int) extends SKStore.File

base class Shape {
  fun area(v: Int): Int;
}
class Circle() extends Shape {
  fun area(v: Int): Int {
    v * 3
  }
}
class Square() extends Shape {
  fun area(v: Int): Int {
    v * 4
  }
}

fun makeShape(k: String): Shape {
  if (k == "k7") Circle() else Square()
}

@pure
@no_alloc
@cpp_extern("SKIP_isEq")
native fun testNativeEq<T: frozen>(T, T): Int;

// Recursive SCC constructing two distinct zero-capture closures: native_eq
// must NOT treat them as equal within the same binary.
fun makeRecClosures(n: Int): (Int ~> Int, Int ~> Int) {
  if (n <= 0) {
    (x ~> x, x ~> x + 1)
  } else {
    (
      x ~> makeRecClosures(n - 1).i0(x),
      x ~> makeRecClosures(n - 1).i1(x + 1),
    )
  }
}

fun transformB(k: String, v: Int): Int {
  if (k == "k7") v + 1 else v
}

fun buildGraph(ctx: mutable SKStore.Context): (
  SKStore.EHandle<SKStore.SID, Item>,
  SKStore.EHandle<SKStore.SID, Item>,
  SKStore.EHandle<SKStore.SID, Item>,
  SKStore.EHandle<SKStore.SID, Item>,
  SKStore.EHandle<SKStore.SID, Item>,
) {
  ctx.!canReuse = SKStore.CRIfMatch();
  ctx.!newDirs = SortedSet[];
  (rc1, rc2) = makeRecClosures(1);
  if (testNativeEq(rc1, rc2) == 0) invariant_violation("distinct recursive SCC closures compared equal");

  boxName = SKStore.DirName::create("/box/");
  if (ctx.maybeGetDir(boxName).isNone()) {
    _ = ctx.mkdir(
      SKStore.SID::keyType,
      TaggedBox::type,
      boxName,
      Array[(SKStore.SID("b0"), TaggedBox(TagA(1)))],
    )
  };

  inName = SKStore.DirName::create("/input/");
  inDir = if (ctx.maybeGetDir(inName).isNone()) {
    rows = mutable Vector[];
    for (i in Range(0, 50)) {
      rows.push((SKStore.SID("k" + i.toString()), Item(i)))
    };
    ctx.mkdir(SKStore.SID::keyType, Item::type, inName, rows.toArray())
  } else {
    SKStore.EHandle(SKStore.SID::keyType, Item::type, inName)
  };

  branchA = inDir.map(
    SKStore.SID::keyType,
    Item::type,
    ctx,
    SKStore.DirName::create("/branchA/"),
    (_c, w, k, vs) ~> {
      print_string("RUN_A:" + k.value);
      w.set(k, Item(vs.first.v * 2))
    },
  );
  downA = branchA.map(
    SKStore.SID::keyType,
    Item::type,
    ctx,
    SKStore.DirName::create("/downA/"),
    (_c, w, k, vs) ~> {
      print_string("RUN_DOWNA:" + k.value);
      w.set(k, Item(vs.first.v + 1))
    },
  );

  branchB = inDir.map(
    SKStore.SID::keyType,
    Item::type,
    ctx,
    SKStore.DirName::create("/branchB/"),
    (_c, w, k, vs) ~> {
      print_string("RUN_B:" + k.value);
      w.set(k, Item(transformB(k.value, vs.first.v)))
    },
  );
  downB = branchB.map(
    SKStore.SID::keyType,
    Item::type,
    ctx,
    SKStore.DirName::create("/downB/"),
    (_c, w, k, vs) ~> {
      print_string("RUN_DOWNB:" + k.value);
      w.set(k, Item(vs.first.v * 10))
    },
  );
  branchV = inDir.map(
    SKStore.SID::keyType,
    Item::type,
    ctx,
    SKStore.DirName::create("/branchV/"),
    (_c, w, k, vs) ~> {
      print_string("RUN_V:" + k.value);
      w.set(k, Item(makeShape(k.value).area(vs.first.v)))
    },
  );
  (branchA, downA, branchB, downB, branchV)
}

fun main(): void {
  SKStore.runLocked(
    SKStore.Context::create{},
    ctx ~> {
      feedName = SKStore.FeedDir::feedNameForTarget(
        SKStore.DirName::create("/branchB/"),
      );
      sinceTick = ctx.getTick();
      (_, downA, branchB, downB, branchV) = buildGraph(ctx);
      if (ctx.maybeGetFeedDir(feedName).isNone()) {
        _ = SKStore.FeedDir::bindForTarget(ctx, branchB.dirName);
      };
      ctx.update();
      (isReset, keys) = ctx
        .getFeedDir(feedName)
        .changesAfterRaw(ctx.getTick(), sinceTick);
      feedStatus = if (isReset) "RESET" else "DELTA:" + keys.size().toString();
      print_string(
        "FEED:" +
          feedStatus +
          " CONST:" +
          kTag +
          ":" +
          kNums.size().toString() +
          " VAL:" +
          downA.get(ctx, SKStore.SID("k7")).v.toString() +
          ":" +
          downB.get(ctx, SKStore.SID("k7")).v.toString() +
          ":" +
          downB.get(ctx, SKStore.SID("k8")).v.toString() +
          ":" +
          branchV.get(ctx, SKStore.SID("k7")).v.toString(),
      );
    },
  );
}
EOF

cat > "$TMP/b2.sk" <<'EOF'
const kTag: String = "v2";
const kNums: Array<Int> = Array[1, 2, 3];
const kAdded: Array<String> = Array["x", "y"];

base class TagBase
class TagA(n: Int) extends TagBase
class TagB(n: Int) extends TagBase
class TaggedBox(x: TagA) extends SKStore.File
class Item(v: Int) extends SKStore.File

base class Shape {
  fun area(v: Int): Int;
}
class Circle() extends Shape {
  // Virtual override edited in B2: must invalidate branchV's mapper!
  fun area(v: Int): Int {
    v * 5
  }
}
class Square() extends Shape {
  fun area(v: Int): Int {
    v * 4
  }
}

fun makeShape(k: String): Shape {
  if (k == "k7") Circle() else Square()
}

fun transformB(k: String, v: Int): Int {
  if (k == "k7") v + 100 else v
}

fun buildGraph(ctx: mutable SKStore.Context): (
  SKStore.EHandle<SKStore.SID, Item>,
  SKStore.EHandle<SKStore.SID, Item>,
  SKStore.EHandle<SKStore.SID, Item>,
  SKStore.EHandle<SKStore.SID, Item>,
  SKStore.EHandle<SKStore.SID, Item>,
) {
  ctx.!canReuse = SKStore.CRIfMatch();
  ctx.!newDirs = SortedSet[];
  // Extra lambda shifts every subsequent ::ClosureN suffix in buildGraph.
  shifter = (x: Int) ~> x + 999;
  if (shifter(1) == 0) print_string("impossible");

  boxName = SKStore.DirName::create("/box/");
  if (ctx.maybeGetDir(boxName).isNone()) {
    _ = ctx.mkdir(
      SKStore.SID::keyType,
      TaggedBox::type,
      boxName,
      Array[(SKStore.SID("b0"), TaggedBox(TagA(1)))],
    )
  };

  inName = SKStore.DirName::create("/input/");
  inDir = if (ctx.maybeGetDir(inName).isNone()) {
    rows = mutable Vector[];
    for (i in Range(0, 50)) {
      rows.push((SKStore.SID("k" + i.toString()), Item(i)))
    };
    ctx.mkdir(SKStore.SID::keyType, Item::type, inName, rows.toArray())
  } else {
    SKStore.EHandle(SKStore.SID::keyType, Item::type, inName)
  };

  branchA = inDir.map(
    SKStore.SID::keyType,
    Item::type,
    ctx,
    SKStore.DirName::create("/branchA/"),
    (_c, w, k, vs) ~> {
      print_string("RUN_A:" + k.value);
      w.set(k, Item(vs.first.v * 2))
    },
  );
  downA = branchA.map(
    SKStore.SID::keyType,
    Item::type,
    ctx,
    SKStore.DirName::create("/downA/"),
    (_c, w, k, vs) ~> {
      print_string("RUN_DOWNA:" + k.value);
      w.set(k, Item(vs.first.v + 1))
    },
  );

  branchB = inDir.map(
    SKStore.SID::keyType,
    Item::type,
    ctx,
    SKStore.DirName::create("/branchB/"),
    (_c, w, k, vs) ~> {
      print_string("RUN_B:" + k.value);
      w.set(k, Item(transformB(k.value, vs.first.v)))
    },
  );
  downB = branchB.map(
    SKStore.SID::keyType,
    Item::type,
    ctx,
    SKStore.DirName::create("/downB/"),
    (_c, w, k, vs) ~> {
      print_string("RUN_DOWNB:" + k.value);
      w.set(k, Item(vs.first.v * 10))
    },
  );
  branchV = inDir.map(
    SKStore.SID::keyType,
    Item::type,
    ctx,
    SKStore.DirName::create("/branchV/"),
    (_c, w, k, vs) ~> {
      print_string("RUN_V:" + k.value);
      w.set(k, Item(makeShape(k.value).area(vs.first.v)))
    },
  );
  (branchA, downA, branchB, downB, branchV)
}

fun main(): void {
  SKStore.runLocked(
    SKStore.Context::create{},
    ctx ~> {
      feedName = SKStore.FeedDir::feedNameForTarget(
        SKStore.DirName::create("/branchB/"),
      );
      sinceTick = ctx.getTick();
      (_, downA, branchB, downB, branchV) = buildGraph(ctx);
      if (ctx.maybeGetFeedDir(feedName).isNone()) {
        _ = SKStore.FeedDir::bindForTarget(ctx, branchB.dirName);
      };
      ctx.update();
      (isReset, keys) = ctx
        .getFeedDir(feedName)
        .changesAfterRaw(ctx.getTick(), sinceTick);
      feedStatus = if (isReset) "RESET" else "DELTA:" + keys.size().toString();
      print_string(
        "FEED:" +
          feedStatus +
          " CONST:" +
          kTag +
          ":" +
          kNums.size().toString() +
          ":" +
          kAdded.size().toString() +
          " VAL:" +
          downA.get(ctx, SKStore.SID("k7")).v.toString() +
          ":" +
          downB.get(ctx, SKStore.SID("k7")).v.toString() +
          ":" +
          downB.get(ctx, SKStore.SID("k8")).v.toString() +
          ":" +
          branchV.get(ctx, SKStore.SID("k7")).v.toString(),
      );
    },
  );
}
EOF

# B3 changes only Item's field layout (adding a String field with default);
# every other class stays identical so rejection must report incompatible layout.
sed 's/class Item(v: Int)/class Item(v: Int, extra: String = "x")/' \
  "$TMP/b1.sk" > "$TMP/b3.sk"

# B4 changes only the nominal SGCPointer field type of TaggedBox (TagA -> TagB):
# byteSize and refMask are identical, so layoutHash must still reject with 46.
sed 's/class TaggedBox(x: TagA)/class TaggedBox(x: TagB)/; s/TaggedBox(TagA(1))/TaggedBox(TagB(1))/' \
  "$TMP/b1.sk" > "$TMP/b4.sk"

"$SKC" --no-std -L "$TMP" -l std -O0 -o "$TMP/b1" "$TMP/b1.sk" --init "$TMP/build.db"
"$SKC" --no-std -L "$TMP" -l std -O0 -o "$TMP/b2" "$TMP/b2.sk" --data "$TMP/build.db"
"$SKC" --no-std -L "$TMP" -l std -O0 -o "$TMP/b3" "$TMP/b3.sk" --data "$TMP/build.db"
"$SKC" --no-std -L "$TMP" -l std -O0 -o "$TMP/b4" "$TMP/b4.sk" --data "$TMP/build.db"

"$TMP/b1" --init "$TMP/state.db" > "$TMP/out_b1.txt"
grep -q "^FEED:RESET CONST:v1:2 VAL:15:80:80:21$" "$TMP/out_b1.txt"

DB_SHA_BEFORE=$(file_sha256 "$TMP/state.db")
BLOBS_SHA_BEFORE=$(file_sha256 "$TMP/state.db.blobs")

set +e
"$TMP/b3" --data "$TMP/state.db" 2> "$TMP/err_b3.txt"
B3_RC=$?
set -e
test "$B3_RC" -eq 46
grep -q "incompatible layout" "$TMP/err_b3.txt"
test "$(file_sha256 "$TMP/state.db")" = "$DB_SHA_BEFORE"
test "$(file_sha256 "$TMP/state.db.blobs")" = "$BLOBS_SHA_BEFORE"

set +e
"$TMP/b4" --data "$TMP/state.db" 2> "$TMP/err_b4.txt"
B4_RC=$?
set -e
test "$B4_RC" -eq 46
grep -q "incompatible layout" "$TMP/err_b4.txt"
test "$(file_sha256 "$TMP/state.db")" = "$DB_SHA_BEFORE"
test "$(file_sha256 "$TMP/state.db.blobs")" = "$BLOBS_SHA_BEFORE"

"$TMP/b2" --data "$TMP/state.db" > "$TMP/out_b2.txt"
grep -q "^FEED:DELTA:1 CONST:v2:3:2 VAL:15:1070:80:35$" "$TMP/out_b2.txt"
test "$(grep -c '^RUN_A:' "$TMP/out_b2.txt" || true)" -eq 0
test "$(grep -c '^RUN_DOWNA:' "$TMP/out_b2.txt" || true)" -eq 0
test "$(grep -c '^RUN_B:' "$TMP/out_b2.txt" || true)" -eq 50
test "$(grep -c '^RUN_DOWNB:' "$TMP/out_b2.txt" || true)" -eq 1
test "$(grep -c '^RUN_V:' "$TMP/out_b2.txt" || true)" -eq 50

"$TMP/b2" --data "$TMP/state.db" > "$TMP/out_b2_2.txt"
grep -q "^FEED:DELTA:0 CONST:v2:3:2 VAL:15:1070:80:35$" "$TMP/out_b2_2.txt"
test "$(grep -c '^RUN_A:' "$TMP/out_b2_2.txt" || true)" -eq 0
test "$(grep -c '^RUN_DOWNA:' "$TMP/out_b2_2.txt" || true)" -eq 0
test "$(grep -c '^RUN_B:' "$TMP/out_b2_2.txt" || true)" -eq 0
test "$(grep -c '^RUN_DOWNB:' "$TMP/out_b2_2.txt" || true)" -eq 0
test "$(grep -c '^RUN_V:' "$TMP/out_b2_2.txt" || true)" -eq 0

# Rollback B2 -> B1 must succeed cleanly (header.build_id was updated to B2).
"$TMP/b1" --data "$TMP/state.db" > "$TMP/out_b1_rollback.txt"
grep -q "^FEED:DELTA:1 CONST:v1:2 VAL:15:80:80:21$" "$TMP/out_b1_rollback.txt"
test "$(grep -c '^RUN_A:' "$TMP/out_b1_rollback.txt" || true)" -eq 0
test "$(grep -c '^RUN_DOWNA:' "$TMP/out_b1_rollback.txt" || true)" -eq 0
test "$(grep -c '^RUN_B:' "$TMP/out_b1_rollback.txt" || true)" -eq 50
test "$(grep -c '^RUN_DOWNB:' "$TMP/out_b1_rollback.txt" || true)" -eq 1
test "$(grep -c '^RUN_V:' "$TMP/out_b1_rollback.txt" || true)" -eq 50
}

# ---------------------------------------------------------------------------
# Advanced E2E scenarios:
# 5. Multi-generation upgrade chain (G1 -> G2 -> G3 -> G4 -> rollback G1)
#    verifying O(|delta|) propagation and bounded state.db / .blobs size.
# 6. Concurrent multi-process storm (1 holder G1 holding LOCK_SH + 4 parallel
#    G2 processes with divergent named constants + exclusive G2 afterwards).
# 7. Mutually recursive SCC (`ping <-> pong`) transitive invalidation and
#    STORAGE_INVARIANT rejection (exit 46, unmutated state.db) on
#    `CustomKey.compare` code change.
# 8. Hot-reload immediately after `compactPersistentHeap()` (at -O2 ThinLTO).
# ---------------------------------------------------------------------------
gen_adv_app() {
  local dst="$1"
  local gen="$2"
  local shift_closures="$3"
  local pong_add="$4"
  local invert_key_cmp="$5"

  local dummy_lambda=""
  if [ "$shift_closures" = "1" ]; then
    dummy_lambda="  _shift_${gen} = (x: Int) ~> x + ${gen}; _ = _shift_${gen}(0);"
  fi

  local cmp_body="this.id.compare(oid)"
  if [ "$invert_key_cmp" = "1" ]; then
    cmp_body="oid.compare(this.id)"
  fi

  cat > "$dst" <<EOF
const kGenTag: String = "gen_${gen}";
const kGenArr: Array<Int> = Array[${gen}, $((gen + 1)), $((gen + 2))];
const kGenExtra_${gen}: String = "extra_${gen}";

class CustomKey(id: Int) extends SKStore.Key {
  fun compare(other: SKStore.Key): Order {
    other match {
    | CustomKey(oid) -> ${cmp_body}
    | _ -> this.toString().compare(other.toString())
    }
  }
  fun toString(): String {
    \`ck_\${this.id}\`
  }
}

class ValItem(v: Int, tag: String) extends SKStore.File

// Mutually recursive SCC: ping <-> pong
fun ping(n: Int): Int {
  if (n <= 0) 0 else pong(n - 1) + 1
}
fun pong(n: Int): Int {
  if (n <= 0) ${pong_add} else ping(n - 1) + 2
}

fun transformA(v: Int): Int {
  v * 2 + 1
}

fun transformB(id: Int, v: Int): Int {
  base = v + ping(5);
  if (id == 7) base + ${gen} * 100 else base
}

class AdvHandles(
  inp: SKStore.EHandle<CustomKey, ValItem>,
  branchA: SKStore.EHandle<CustomKey, ValItem>,
  downA: SKStore.EHandle<CustomKey, ValItem>,
  branchB: SKStore.EHandle<CustomKey, ValItem>,
  downB: SKStore.EHandle<CustomKey, ValItem>,
)

fun buildAdvGraph(ctx: mutable SKStore.Context): AdvHandles {
  ctx.!canReuse = SKStore.CRIfMatch();
  ctx.!newDirs = SortedSet[];
${dummy_lambda}
  inName = SKStore.DirName::create("/adv/in/");
  inp = if (ctx.maybeGetDir(inName).isNone()) {
    initRows = Array::fillBy(50, i -> (CustomKey(i), ValItem(i, "init")));
    ctx.mkdir(CustomKey::keyType, ValItem::type, inName, initRows)
  } else {
    SKStore.EHandle(CustomKey::keyType, ValItem::type, inName)
  };
  branchA = inp.map(
    CustomKey::keyType,
    ValItem::type,
    ctx,
    SKStore.DirName::create("/adv/branchA/"),
    (_c, w, k, vs) ~> {
      print_string("RUN_A");
      w.set(k, ValItem(transformA(vs.first.v), "A"))
    },
  );
  downA = branchA.map(
    CustomKey::keyType,
    ValItem::type,
    ctx,
    SKStore.DirName::create("/adv/downA/"),
    (_c, w, k, vs) ~> {
      print_string("RUN_DA");
      w.set(k, ValItem(vs.first.v + 10, "DA"))
    },
  );
  branchB = inp.map(
    CustomKey::keyType,
    ValItem::type,
    ctx,
    SKStore.DirName::create("/adv/branchB/"),
    (_c, w, k, vs) ~> {
      print_string("RUN_B");
      w.set(k, ValItem(transformB(k.id, vs.first.v), "B"))
    },
  );
  downB = branchB.map(
    CustomKey::keyType,
    ValItem::type,
    ctx,
    SKStore.DirName::create("/adv/downB/"),
    (_c, w, k, vs) ~> {
      print_string("RUN_DB");
      w.set(k, ValItem(vs.first.v * 10, "DB"))
    },
  );
  AdvHandles(inp, branchA, downA, branchB, downB)
}

fun ensureFeed(ctx: mutable SKStore.Context, target: SKStore.DirName): void {
  fName = SKStore.FeedDir::feedNameForTarget(target);
  if (ctx.maybeGetFeedDir(fName).isNone()) {
    _ = SKStore.FeedDir::bindForTarget(ctx, target)
  }
}

fun feedDeltaStr(
  ctx: readonly SKStore.Context,
  target: SKStore.DirName,
  sinceTick: SKStore.Tick,
): String {
  fName = SKStore.FeedDir::feedNameForTarget(target);
  (isReset, keys) = ctx.getFeedDir(fName).changesAfterRaw(ctx.getTick(), sinceTick);
  if (isReset) "RESET" else \`DELTA:\${keys.size()}\`
}

// Issue #242 Track 2: named tracked helper for the untracked sleep —
// Time.sleep_ms no longer carries @allow_tracked_call, and a direct call or
// inline wrap inside the pure `ctx ~>` lambda in main below would trip
// frozen_lambda_captures_untracked.
fun sleepMsHold(ms: Int): void {
  _ = Unsafe.unsafe_untracked_call(untracked () -> Time.sleep_ms(ms))
}

fun main(): void {
  args = Environ.args().collect(Array);
  doCompact = args.contains("--compact");
  holdMs = if (args.contains("--hold")) 3000 else 0;
  readyFile = Environ.varOpt("READY_FILE");
  tag = kGenTag;
  extra = kGenExtra_${gen};
  arr0 = kGenArr[0];

  SKStore.runLocked(
    SKStore.Context::create{},
    ctx ~> {
      sinceTick = ctx.getTick();
      g = buildAdvGraph(ctx);
      ensureFeed(ctx, g.branchA.dirName);
      ensureFeed(ctx, g.downA.dirName);
      ensureFeed(ctx, g.branchB.dirName);
      ensureFeed(ctx, g.downB.dirName);
      ctx.update();

      if (doCompact) {
        for (step in Range(0, 20)) {
          k = CustomKey(step % 50);
          g.inp.writeArray(ctx, k, Array[ValItem(step + 1000, \`c_\${step}\`)]);
          ctx.update();
        };
        _ = SKStore.Context::compactPersistentHeap();
      };

      fa = feedDeltaStr(ctx, g.branchA.dirName, sinceTick);
      fda = feedDeltaStr(ctx, g.downA.dirName, sinceTick);
      fb = feedDeltaStr(ctx, g.branchB.dirName, sinceTick);
      fdb = feedDeltaStr(ctx, g.downB.dirName, sinceTick);
      vA0 = g.downA.get(ctx, CustomKey(0)).v;
      vB7 = g.downB.get(ctx, CustomKey(7)).v;

      if (holdMs > 0) {
        readyFile.each(p -> FileSystem.writeTextFile(p, "ready"));
        sleepMsHold(holdMs)
      };

      print_string(
        \`ADV GEN=${gen} TAG=\${tag} EXTRA=\${extra} ARR0=\${arr0} FA=\${fa} FDA=\${fda} FB=\${fb} FDB=\${fdb} VA0=\${vA0} VB7=\${vB7}\`,
      );
    },
  )
}
EOF
}

ADV_O0_BUILD_DB=""

ensure_adv_o0_build_db() {
  if [ -n "$ADV_O0_BUILD_DB" ]; then
    return
  fi
  # Reuse core's incremental build.db when running `all`; otherwise initialize
  # a fresh build DB for standalone adv-o0 scenarios.
  if [ -f "$TMP/build.db" ]; then
    ADV_O0_BUILD_DB="$TMP/build.db"
  else
    ADV_O0_BUILD_DB="$TMP/build_adv_o0.db"
  fi
}

ensure_adv_o0_bin() {
  local name="$1"
  if [ -x "$TMP/${name}" ]; then
    return
  fi
  ensure_adv_o0_build_db
  local flag="--data"
  if [ ! -f "$ADV_O0_BUILD_DB" ]; then
    flag="--init"
  fi
  "$SKC" --no-std -L "$TMP" -l std -O0 -o "$TMP/${name}" "$TMP/${name}.sk" "$flag" "$ADV_O0_BUILD_DB"
}

ensure_adv_gen_src() {
  local g="$1"
  if [ ! -f "$TMP/adv_g${g}.sk" ]; then
    gen_adv_app "$TMP/adv_g${g}.sk" "$g" $((g % 2)) 0 0
  fi
}

run_adv_o0_chain() {
  for g in 1 2 3 4; do
    ensure_adv_gen_src "$g"
    ensure_adv_o0_bin "adv_g${g}"
  done

  # Scenario 5: Multi-generation chain G1 -> G2 -> G3 -> G4 -> rollback G1
  "$TMP/adv_g1" --init "$TMP/adv_chain.db" > "$TMP/adv_out1.txt"
  grep -q "^ADV GEN=1 TAG=gen_1 EXTRA=extra_1 ARR0=1 FA=RESET FDA=RESET FB=RESET FDB=RESET VA0=11 VB7=1140$" "$TMP/adv_out1.txt"
  CHAIN_BLOBS_INIT=$(wc -c < "$TMP/adv_chain.db.blobs")

  for g in 2 3 4; do
    "$TMP/adv_g${g}" --data "$TMP/adv_chain.db" > "$TMP/adv_out${g}.txt"
    expected_vb7=$(( (7 + 7 + g * 100) * 10 ))
    grep -q "^ADV GEN=${g} TAG=gen_${g} EXTRA=extra_${g} ARR0=${g} FA=DELTA:0 FDA=DELTA:0 FB=DELTA:1 FDB=DELTA:1 VA0=11 VB7=${expected_vb7}$" "$TMP/adv_out${g}.txt"
    test "$(grep -c '^RUN_A$' "$TMP/adv_out${g}.txt" || true)" -eq 0
    test "$(grep -c '^RUN_DA$' "$TMP/adv_out${g}.txt" || true)" -eq 0
    test "$(grep -c '^RUN_B$' "$TMP/adv_out${g}.txt" || true)" -eq 50
    test "$(grep -c '^RUN_DB$' "$TMP/adv_out${g}.txt" || true)" -eq 1
  done

  "$TMP/adv_g1" --data "$TMP/adv_chain.db" > "$TMP/adv_out_rb.txt"
  grep -q "^ADV GEN=1 TAG=gen_1 EXTRA=extra_1 ARR0=1 FA=DELTA:0 FDA=DELTA:0 FB=DELTA:1 FDB=DELTA:1 VA0=11 VB7=1140$" "$TMP/adv_out_rb.txt"
  test "$(grep -c '^RUN_A$' "$TMP/adv_out_rb.txt" || true)" -eq 0
  test "$(grep -c '^RUN_DA$' "$TMP/adv_out_rb.txt" || true)" -eq 0
  test "$(grep -c '^RUN_B$' "$TMP/adv_out_rb.txt" || true)" -eq 50
  test "$(grep -c '^RUN_DB$' "$TMP/adv_out_rb.txt" || true)" -eq 1
  CHAIN_BLOBS_AFTER=$(wc -c < "$TMP/adv_chain.db.blobs")
  test "$CHAIN_BLOBS_AFTER" -le $((CHAIN_BLOBS_INIT + 65536))
}

run_adv_o0_conc() {
  ensure_adv_gen_src 1
  ensure_adv_gen_src 2
  ensure_adv_o0_bin adv_g1
  ensure_adv_o0_bin adv_g2

  # Scenario 6 (-O0): Concurrent multi-process storm:
  # - While holder G1 holds LOCK_SH, G2 (which introduces a modified closure
  #   requiring a type-registry append) must be rejected cleanly with exit 46 so
  #   G1 is never exposed to sentinel traps (P5.1).
  # - Four parallel cross-binary variants with identical type/closure catalogs
  #   but genuinely divergent named constants (`kGenTag`, `kGenArr`) run
  #   concurrently with holder G1, followed by an exclusive G2 reload after G1
  #   exits.
  sed 's/"gen_1"/"div_A"/; s/Array\[1, 2, 3\]/Array[11, 2, 3]/' \
    "$TMP/adv_g1.sk" > "$TMP/adv_divA.sk"
  sed 's/"gen_1"/"div_B"/; s/Array\[1, 2, 3\]/Array[22, 2, 3]/' \
    "$TMP/adv_g1.sk" > "$TMP/adv_divB.sk"
  ensure_adv_o0_bin adv_divA
  ensure_adv_o0_bin adv_divB

  "$TMP/adv_g1" --init "$TMP/adv_conc.db" > /dev/null
  READY="$TMP/adv_holder.ready"
  READY_FILE="$READY" "$TMP/adv_g1" --data "$TMP/adv_conc.db" --hold > "$TMP/adv_holder.out" &
  HOLDER_PID=$!
  for _ in $(seq 1 100); do
    [ -f "$READY" ] && break
    sleep 0.05
  done
  test -f "$READY"

  set +e
  "$TMP/adv_g2" --data "$TMP/adv_conc.db" 2> "$TMP/adv_conc_reject.err"
  CONC_G2_RC=$?
  set -e
  test "$CONC_G2_RC" -eq 46
  grep -q "LOCK_SH" "$TMP/adv_conc_reject.err"

  CONC_PIDS=()
  "$TMP/adv_divA" --data "$TMP/adv_conc.db" > "$TMP/adv_conc_1.out" &
  CONC_PIDS+=($!)
  "$TMP/adv_divB" --data "$TMP/adv_conc.db" > "$TMP/adv_conc_2.out" &
  CONC_PIDS+=($!)
  "$TMP/adv_divA" --data "$TMP/adv_conc.db" > "$TMP/adv_conc_3.out" &
  CONC_PIDS+=($!)
  "$TMP/adv_divB" --data "$TMP/adv_conc.db" > "$TMP/adv_conc_4.out" &
  CONC_PIDS+=($!)
  for idx in 1 2 3 4; do
    wait "${CONC_PIDS[$((idx - 1))]}"
    test "$(grep -c '^RUN_A$' "$TMP/adv_conc_${idx}.out" || true)" -eq 0
    test "$(grep -c '^RUN_DB$' "$TMP/adv_conc_${idx}.out" || true)" -eq 0
  done
  CONC_PIDS=()
  grep -q "^ADV GEN=1 TAG=div_A EXTRA=extra_1 ARR0=11 FA=DELTA:0 FDA=DELTA:0 FB=DELTA:0 FDB=DELTA:0 VA0=11 VB7=1140$" "$TMP/adv_conc_1.out"
  grep -q "^ADV GEN=1 TAG=div_B EXTRA=extra_1 ARR0=22 FA=DELTA:0 FDA=DELTA:0 FB=DELTA:0 FDB=DELTA:0 VA0=11 VB7=1140$" "$TMP/adv_conc_2.out"
  grep -q "^ADV GEN=1 TAG=div_A EXTRA=extra_1 ARR0=11 FA=DELTA:0 FDA=DELTA:0 FB=DELTA:0 FDB=DELTA:0 VA0=11 VB7=1140$" "$TMP/adv_conc_3.out"
  grep -q "^ADV GEN=1 TAG=div_B EXTRA=extra_1 ARR0=22 FA=DELTA:0 FDA=DELTA:0 FB=DELTA:0 FDB=DELTA:0 VA0=11 VB7=1140$" "$TMP/adv_conc_4.out"

  wait "$HOLDER_PID"
  HOLDER_PID=""
  grep -q "^ADV GEN=1 TAG=gen_1 EXTRA=extra_1 ARR0=1 FA=DELTA:0 FDA=DELTA:0 FB=DELTA:0 FDB=DELTA:0 VA0=11 VB7=1140$" "$TMP/adv_holder.out"

  "$TMP/adv_g2" --data "$TMP/adv_conc.db" > "$TMP/adv_conc_ex.out"
  grep -q "^ADV GEN=2 TAG=gen_2 EXTRA=extra_2 ARR0=2 FA=DELTA:0 FDA=DELTA:0 FB=DELTA:1 FDB=DELTA:1 VA0=11 VB7=2140$" "$TMP/adv_conc_ex.out"
}

run_adv_o0_scc() {
  ensure_adv_gen_src 1
  gen_adv_app "$TMP/adv_scc.sk" 1 0 7 0
  gen_adv_app "$TMP/adv_badkey.sk" 1 0 7 1
  ensure_adv_o0_bin adv_g1
  ensure_adv_o0_bin adv_scc
  ensure_adv_o0_bin adv_badkey

  # Scenario 7: Mutual SCC (`pong`) invalidation + Key.compare STORAGE_INVARIANT rejection
  "$TMP/adv_g1" --init "$TMP/adv_scc.db" > /dev/null
  "$TMP/adv_scc" --data "$TMP/adv_scc.db" > "$TMP/adv_scc.out"
  grep -q "^ADV GEN=1 TAG=gen_1 EXTRA=extra_1 ARR0=1 FA=DELTA:0 FDA=DELTA:0 FB=DELTA:50 FDB=DELTA:50 VA0=11 VB7=1210$" "$TMP/adv_scc.out"
  test "$(grep -c '^RUN_A$' "$TMP/adv_scc.out" || true)" -eq 0
  test "$(grep -c '^RUN_DB$' "$TMP/adv_scc.out" || true)" -eq 50

  SCC_DB_SHA=$(file_sha256 "$TMP/adv_scc.db")
  SCC_BLOBS_SHA=$(file_sha256 "$TMP/adv_scc.db.blobs")
  set +e
  "$TMP/adv_badkey" --data "$TMP/adv_scc.db" 2> "$TMP/adv_badkey.err"
  BADKEY_RC=$?
  set -e
  test "$BADKEY_RC" -eq 46
  grep -q "storage-invariant" "$TMP/adv_badkey.err"
  test "$(file_sha256 "$TMP/adv_scc.db")" = "$SCC_DB_SHA"
  test "$(file_sha256 "$TMP/adv_scc.db.blobs")" = "$SCC_BLOBS_SHA"
}

run_adv_o0() {
  run_adv_o0_chain
  run_adv_o0_conc
  run_adv_o0_scc
}

run_adv_o2() {
  gen_adv_app "$TMP/adv_g1.sk" 1 1 0 0
  gen_adv_app "$TMP/adv_g2.sk" 2 0 0 0

  # Scenario 8 (-O2 ThinLTO): Hot-reload immediately after persistent compaction
  "$SKC" --no-std -L "$TMP" -l std -O2 -o "$TMP/adv_g1_o2" "$TMP/adv_g1.sk" --init "$TMP/build_adv_o2.db"
  "$SKC" --no-std -L "$TMP" -l std -O2 -o "$TMP/adv_g2_o2" "$TMP/adv_g2.sk" --data "$TMP/build_adv_o2.db"

  "$TMP/adv_g1_o2" --init "$TMP/adv_compact.db" --compact > "$TMP/adv_compact1.out"
  "$TMP/adv_g2_o2" --data "$TMP/adv_compact.db" > "$TMP/adv_compact2.out"
  grep -q "^ADV GEN=2 TAG=gen_2 EXTRA=extra_2 ARR0=2 FA=DELTA:0 FDA=DELTA:0 FB=DELTA:1 FDB=DELTA:1 VA0=2011 VB7=12140$" "$TMP/adv_compact2.out"
  test "$(grep -c '^RUN_A$' "$TMP/adv_compact2.out" || true)" -eq 0
  test "$(grep -c '^RUN_DB$' "$TMP/adv_compact2.out" || true)" -eq 1
}

case "$SCENARIO" in
  all)
    run_core
    run_adv_o0
    run_adv_o2
    ;;
  core)
    run_core
    ;;
  adv-o0)
    run_adv_o0
    ;;
  adv-o0-chain)
    run_adv_o0_chain
    ;;
  adv-o0-conc)
    run_adv_o0_conc
    ;;
  adv-o0-scc)
    run_adv_o0_scc
    ;;
  adv-o2)
    run_adv_o2
    ;;
esac

echo "state-db hot reload E2E: OK"
