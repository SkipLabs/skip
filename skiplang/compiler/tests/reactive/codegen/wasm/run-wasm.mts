import assert from "node:assert/strict";
import { readFileSync } from "node:fs";

type WasmTag = object;

interface WasmEHGlobal {
  Tag: new (...args: unknown[]) => WasmTag;
}

interface Exports {
  __cpp_exception: WasmTag;
  SKIP_skstore_init: (size: number) => void;
  SKIP_initializeSkip: () => void;
  run_smoke: (arg: bigint) => bigint;
}

const WasmEH = WebAssembly as unknown as WasmEHGlobal;

const wasmPath = process.argv[2];
assert.ok(wasmPath, "Expected path to wasm binary as argv[2]");

const bytes = new Uint8Array(readFileSync(wasmPath));
const arg = BigInt(process.argv[3] ?? "5");
const env: Record<string, WebAssembly.ImportValue> = {
  SKIP_js_get_entropy(): number {
    return 42;
  },
  SKIP_print_raw(): void {},
  SKIP_print_error(): void {},
  SKIP_print_debug(): void {},
  SKIP_print_debug_raw(): void {},
  SKIP_exit(code: number): never {
    throw new Error(`SKIP_exit(${code})`);
  },
  SKIP_print_last_exception_stack_trace_and_exit(): never {
    throw new Error("SKIP_abort");
  },
  SKIP_unreachableWithExplanation(): never {
    throw new Error("SKIP_unreachable");
  },
  SKIP_unreachableMethodCall(): never {
    throw new Error("SKIP_unreachableMethodCall");
  },
  SKIP_Math_random(): number {
    return 0.5;
  },
  SKIP_time_ns(): bigint {
    return 0n;
  },
  SKIP_time_ms(): number {
    return 0;
  },
  SKIP_getArgc(): number {
    return 0;
  },
  SKIP_getArgN(): number {
    return 0;
  },
  SKIP_getenv(): number {
    return 0;
  },
  SKIP_external_exception_message(): number {
    return 0;
  },
  SKIP_external_exception_stack(): number {
    return 0;
  },
  SKIP_delete_external_pointer(): void {},
  SKIP_delete_external_exception(): void {},
};

const legacyEhImports = new Set(["js_throw", "js_replace_exn", "SKIP_etry"]);
const mod = await WebAssembly.compile(bytes);
for (const imp of WebAssembly.Module.imports(mod)) {
  assert.ok(
    !legacyEhImports.has(imp.name),
    `Unexpected legacy Wasm EH import: ${imp.name}`,
  );
  if (imp.module === "env" && !(imp.name in env)) {
    env[imp.name] = (): never => {
      throw new Error(`Unimplemented import: ${imp.name}`);
    };
  }
}
const instance = await WebAssembly.instantiate(mod, { env });
const exports = instance.exports as unknown as Exports;
assert.ok(
  exports.__cpp_exception instanceof WasmEH.Tag,
  "__cpp_exception tag must be exported",
);
exports.SKIP_skstore_init(1024 * 1024 * 64);
exports.SKIP_initializeSkip();
console.log(exports.run_smoke(arg).toString());
