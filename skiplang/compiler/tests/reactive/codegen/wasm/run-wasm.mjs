import { readFileSync } from "node:fs";

const bytes = readFileSync(process.argv[2]);
const arg = BigInt(process.argv[3] ?? "5");
let instance;
const env = {
  js_throw(exc, rethrow) {
    throw { skipExc: exc, rethrow };
  },
  js_replace_exn() {},
  SKIP_etry(f, onError) {
    const savedGCFrame = instance.exports.SKIP_gc_get_frame?.();
    try {
      instance.exports.SKIP_call0(f);
    } catch {
      if (savedGCFrame !== undefined) {
        instance.exports.SKIP_gc_restore_frame?.(savedGCFrame);
      }
      instance.exports.SKIP_call0(onError);
    }
  },
  SKIP_js_get_entropy() {
    return 42;
  },
  SKIP_print_raw() {},
  SKIP_print_error() {},
  SKIP_print_debug() {},
  SKIP_print_debug_raw() {},
  SKIP_exit(code) {
    throw new Error(`SKIP_exit(${code})`);
  },
  SKIP_print_last_exception_stack_trace_and_exit() {
    throw new Error("SKIP_abort");
  },
  SKIP_unreachableWithExplanation() {
    throw new Error("SKIP_unreachable");
  },
  SKIP_unreachableMethodCall() {
    throw new Error("SKIP_unreachableMethodCall");
  },
  SKIP_Math_random() {
    return 0.5;
  },
  SKIP_time_ns() {
    return 0n;
  },
  SKIP_time_ms() {
    return 0;
  },
  SKIP_getArgc() {
    return 0;
  },
  SKIP_getArgN() {
    return 0;
  },
  SKIP_getenv() {
    return 0;
  },
  SKIP_external_exception_message() {
    return 0;
  },
  SKIP_delete_external_pointer() {},
  SKIP_delete_external_exception() {},
};

const mod = await WebAssembly.compile(bytes);
for (const imp of WebAssembly.Module.imports(mod)) {
  if (imp.module === "env" && !(imp.name in env)) {
    env[imp.name] = () => {
      throw new Error(`Unimplemented import: ${imp.name}`);
    };
  }
}
instance = await WebAssembly.instantiate(mod, { env });
instance.exports.SKIP_skstore_init(1024 * 1024 * 64);
instance.exports.SKIP_initializeSkip();
console.log(instance.exports.run_smoke(arg).toString());
