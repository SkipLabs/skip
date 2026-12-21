// Validates the stack-first linear-memory layout of a linked wasm module
// (issue #90 §6): the shadow stack must sit at the START of linear memory
// so a stack overflow traps on the out-of-bounds access below address 0
// instead of growing down into the data segment and silently corrupting it.
//
// With skc's default 64 KiB stack (the wasm-ld `-z stack-size` default,
// matched by filin's own default), a stack-first module has:
//   - `__stack_pointer` (a mutable i32 global) initialized to 65536, and
//   - every active data segment at an offset >= 65536 (above the stack).
// The old data-first layout instead places data at low addresses (wasm-ld's
// default global base is 1024) and initializes `__stack_pointer` above the
// data end, so these assertions fail there.
//
// Usage: node --experimental-strip-types check-stack-first.mts <module.wasm>

import assert from "node:assert/strict";
import { readFileSync } from "node:fs";

const K_DEFAULT_STACK_SIZE = 65536;

// Minimal wasm binary reader. Uses only erasable TypeScript syntax so the
// script runs under Node's type stripping (no parameter properties, enums,
// or namespaces).
class Reader {
  private readonly bytes: Uint8Array;
  private pos = 0;

  constructor(bytes: Uint8Array) {
    this.bytes = bytes;
  }

  get done(): boolean {
    return this.pos >= this.bytes.length;
  }

  get position(): number {
    return this.pos;
  }

  seek(pos: number): void {
    this.pos = pos;
  }

  skip(n: number): void {
    this.pos += n;
  }

  private byteAt(i: number): number {
    const b = this.bytes[i];
    assert.ok(b !== undefined, "unexpected end of wasm binary");
    return b;
  }

  u8(): number {
    const b = this.byteAt(this.pos);
    this.pos += 1;
    return b;
  }

  uleb(): number {
    let result = 0;
    let shift = 0;
    for (;;) {
      const b = this.u8();
      result += (b & 0x7f) * 2 ** shift;
      if ((b & 0x80) === 0) return result;
      shift += 7;
      assert.ok(shift <= 35, "uleb128 too long");
    }
  }

  sleb(): number {
    let result = 0;
    let shift = 0;
    for (;;) {
      const b = this.u8();
      result += (b & 0x7f) * 2 ** shift;
      shift += 7;
      if ((b & 0x80) === 0) {
        if (shift < 32 && (b & 0x40) !== 0) result -= 2 ** shift;
        return result;
      }
      assert.ok(shift <= 35, "sleb128 too long");
    }
  }

  // Reads a global init expr, returning the first i32.const value it contains
  // (linker-synthesized globals such as `__stack_pointer` initialize with a
  // single i32.const) or null when the expr has no i32.const.
  readGlobalInit(): number | null {
    let i32Const: number | null = null;
    for (;;) {
      const op = this.u8();
      switch (op) {
        case 0x0b:
          return i32Const;
        case 0x41: {
          const v = this.sleb();
          i32Const ??= v;
          break;
        }
        case 0x42:
          this.sleb();
          break;
        case 0x43:
          this.skip(4);
          break;
        case 0x44:
          this.skip(8);
          break;
        case 0x23:
          this.uleb();
          break;
        case 0xd0:
          this.u8();
          break;
        case 0xd2:
          this.uleb();
          break;
        default:
          assert.fail(`unexpected init expr opcode ${op}`);
      }
    }
  }

  // Reads an active data segment offset expr, which is always i32.const N end.
  readOffsetExpr(): number {
    const op = this.u8();
    assert.ok(op === 0x41, `expected i32.const data offset, got opcode ${op}`);
    const off = this.sleb();
    const end = this.u8();
    assert.ok(end === 0x0b, "expected end of data offset expr");
    return off;
  }
}

const wasmPath = process.argv[2];
assert.ok(wasmPath, "Expected path to wasm binary as argv[2]");

const bytes = new Uint8Array(readFileSync(wasmPath));
const r = new Reader(bytes);
assert.ok(
  r.u8() === 0x00 && r.u8() === 0x61 && r.u8() === 0x73 && r.u8() === 0x6d,
  "bad wasm magic",
);
assert.ok(
  r.u8() === 0x01 && r.u8() === 0x00 && r.u8() === 0x00 && r.u8() === 0x00,
  "bad wasm version",
);

let stackPointerInit: number | null = null;
const dataOffsets: number[] = [];
while (!r.done) {
  const id = r.u8();
  const size = r.uleb();
  const sectionEnd = r.position + size;
  if (id === 6) {
    // Global section: find the mutable i32 global initialized to the default
    // stack size — the linker-synthesized `__stack_pointer`.
    const count = r.uleb();
    for (let i = 0; i < count; i++) {
      const valtype = r.u8();
      const mut = r.u8();
      const init = r.readGlobalInit();
      if (valtype === 0x7f && mut === 1 && init === K_DEFAULT_STACK_SIZE) {
        stackPointerInit = init;
      }
    }
  } else if (id === 11) {
    // Data section: collect the offsets of all active data segments.
    const count = r.uleb();
    for (let i = 0; i < count; i++) {
      const flags = r.uleb();
      if ((flags & 1) === 0) {
        if ((flags & 2) !== 0) r.uleb(); // explicit memory index
        dataOffsets.push(r.readOffsetExpr());
        r.skip(r.uleb());
      } else {
        r.skip(r.uleb()); // passive segment
      }
    }
  }
  r.seek(sectionEnd);
}

assert.ok(
  stackPointerInit !== null,
  "no mutable i32 global initialized to the default 64 KiB stack size: " +
    "__stack_pointer is not at the start of linear memory (data-first layout?)",
);
assert.ok(
  dataOffsets.length > 0,
  "no active data segments found; layout check would be vacuous",
);
const minDataOffset = Math.min(...dataOffsets);
assert.ok(
  minDataOffset >= K_DEFAULT_STACK_SIZE,
  `data segment at offset ${minDataOffset} overlaps the shadow stack ` +
    `(stack region is [0, ${K_DEFAULT_STACK_SIZE})): data-first layout?`,
);
console.log(
  `ok stack-first layout: __stack_pointer=${stackPointerInit}, ` +
    `min data offset=${minDataOffset} (${dataOffsets.length} active segments)`,
);
