import type { float, int, Nullable } from "../skiplang-std/index.js";
import type {
  ptr,
  Links,
  Utils,
  ToWasmManager,
  Environment,
} from "./sk_types.js";
import { Stream } from "./sk_types.js";
import type * as Internal from "../skiplang-std/internal.js";

class LinksImpl implements Links {
  lastTime!: int;

  constructor(private readonly env?: Environment) {}

  SKIP_print_error!: (strPtr: ptr<Internal.String>) => void;
  SKIP_print_error_raw!: (strPtr: ptr<Internal.String>) => void;
  SKIP_print_debug!: (strPtr: ptr<Internal.String>) => void;
  SKIP_print_debug_raw!: (strPtr: ptr<Internal.String>) => void;
  SKIP_print_raw!: (strPtr: ptr<Internal.String>) => void;
  SKIP_print_char!: (code: int) => void;
  SKIP_print_string!: (strPtr: ptr<Internal.String>) => void;
  SKIP_throw_cruntime!: (code: int) => void;
  SKIP_JS_timeStamp!: () => float;

  SKIP_delete_external_exception!: (exc: int) => void;
  SKIP_external_exception_message!: (exc: int) => ptr<Internal.String>;
  SKIP_external_exception_stack!: (exc: int) => ptr<Internal.String>;
  SKIP_FileSystem_appendTextFile!: (
    path: ptr<Internal.String>,
    contents: ptr<Internal.String>,
  ) => void;
  SKIP_js_time_ms_lo!: () => int;
  SKIP_js_time_ms_hi!: () => int;
  SKIP_localetimezone!: (year: int, month: int, day: int) => int;
  SKIP_localetimezonename!: (
    year: int,
    month: int,
    day: int,
  ) => ptr<Internal.String>;

  SKIP_js_get_entropy = () => {
    const buf = new Uint8Array(4);
    const crypto = this.env == undefined ? new Crypto() : this.env.crypto();
    crypto.getRandomValues(buf);
    return new Uint32Array(buf)[0]!; // allocated above
  };

  SKIP_js_get_argc!: () => int;
  SKIP_js_get_argn!: (index: int) => ptr<Internal.String>;
  SKIP_js_get_envc!: () => int;
  SKIP_js_get_envn!: (index: int) => ptr<Internal.String>;
  SKIP_setenv!: (
    skName: ptr<Internal.String>,
    skvalue: ptr<Internal.String>,
  ) => void;
  SKIP_getenv!: (
    skName: ptr<Internal.String>,
  ) => Nullable<ptr<Internal.String>>;
  SKIP_unsetenv!: (skName: ptr<Internal.String>) => void;

  SKIP_glock() {
    /* nop since js is sequential */
  }

  SKIP_gunlock() {
    /* nop since js is sequential */
  }

  complete = (utils: Utils, _exports: object) => {
    this.SKIP_print_error = (msg: ptr<Internal.String>) => {
      utils.sklog(msg, Stream.ERR, true);
    };
    this.SKIP_print_error_raw = (msg: ptr<Internal.String>) => {
      utils.sklog(msg, Stream.ERR);
    };
    this.SKIP_print_debug = (msg: ptr<Internal.String>) => {
      utils.sklog(msg, Stream.DEBUG, true);
    };
    this.SKIP_print_debug_raw = (msg: ptr<Internal.String>) => {
      utils.sklog(msg, Stream.DEBUG);
    };
    this.SKIP_print_raw = (msg: ptr<Internal.String>) => {
      utils.sklog(msg, Stream.OUT);
    };
    this.SKIP_print_string = (msg: ptr<Internal.String>) => {
      utils.sklog(msg, Stream.OUT, true);
    };
    this.SKIP_throw_cruntime = utils.exit;
    this.SKIP_print_char = (c: int) => {
      const str = String.fromCharCode(c);
      utils.log(str, Stream.OUT);
    };
    this.SKIP_delete_external_exception = utils.deleteException;
    this.SKIP_external_exception_message = (exc: int) => {
      return utils.exportString(utils.getExceptionMessage(exc));
    };
    this.SKIP_external_exception_stack = (exc: int) => {
      return utils.exportString(utils.getExceptionStack(exc));
    };

    this.SKIP_js_time_ms_lo = () => {
      this.lastTime = Date.now();
      // right shift forces a coercion to 32-bit int, so this yields
      // the low 32 bits
      return this.lastTime >>> 0;
    };
    this.SKIP_js_time_ms_hi = () => {
      // the high 32 bits, cannot use shift right without it implicitly
      // coercing to 32-bit, thereby clearing the bits we want
      return Math.floor(this.lastTime / 2 ** 32);
    };
    const makeLocalDate = (year: int, month: int, day: int): Date | null => {
      const y = year >>> 0;
      const m = month >>> 0;
      const d = day >>> 0;
      if (m < 1 || m > 12) {
        return null;
      }
      const isLeap = y % 4 === 0 && (y % 100 !== 0 || y % 400 === 0);
      const daysInMonth =
        m === 2
          ? isLeap
            ? 29
            : 28
          : m === 4 || m === 6 || m === 9 || m === 11
            ? 30
            : 31;
      if (d < 1 || d > daysInMonth) {
        return null;
      }
      const date = new Date(0);
      date.setHours(0, 0, 0, 0);
      date.setFullYear(y, m - 1, d);
      if (Number.isNaN(date.getTime())) {
        return null;
      }
      return date;
    };
    this.SKIP_localetimezone = (year: int, month: int, day: int) => {
      const date = makeLocalDate(year, month, day);
      if (date === null) {
        return 0;
      }
      // Compute offset from local components vs UTC epoch to preserve
      // sub-minute historical LMT offsets (Date.getTimezoneOffset truncates to
      // whole minutes).
      const utc = new Date(0);
      utc.setUTCHours(
        date.getHours(),
        date.getMinutes(),
        date.getSeconds(),
        date.getMilliseconds(),
      );
      utc.setUTCFullYear(date.getFullYear(), date.getMonth(), date.getDate());
      if (Number.isNaN(utc.getTime())) {
        return -(date.getTimezoneOffset() * 60) | 0;
      }
      return Math.round((utc.getTime() - date.getTime()) / 1000) | 0;
    };
    this.SKIP_localetimezonename = (year: int, month: int, day: int) => {
      const date = makeLocalDate(year, month, day);
      if (date === null) {
        return utils.exportString("");
      }
      const timeZone =
        new Intl.DateTimeFormat(undefined, { timeZoneName: "short" })
          .formatToParts(date)
          .find((part) => part.type === "timeZoneName")?.value ?? "";
      return utils.exportString(timeZone);
    };

    this.SKIP_js_get_argc = () => utils.args.length;
    this.SKIP_js_get_argn = (index: int) => {
      const arg = utils.args[index];
      if (arg === undefined) throw new Error(`Invalid arg index: ${index}`);
      return utils.exportString(arg);
    };
    this.SKIP_js_get_envc = () => (this.env ? this.env.environment.length : 0);
    this.SKIP_js_get_envn = (index: int) => {
      const env = this.env?.environment[index];
      if (env === undefined)
        throw new Error(`Environment entry not found: ${index}`);
      return utils.exportString(env);
    };

    this.SKIP_FileSystem_appendTextFile = (
      path: ptr<Internal.String>,
      contents: ptr<Internal.String>,
    ) => {
      const strPath = utils.importString(path);
      const strContents = utils.importString(contents);
      if (this.env) {
        this.env.fs().appendToFile(strPath, strContents);
      }
    };

    this.SKIP_setenv = (
      skName: ptr<Internal.String>,
      skValue: ptr<Internal.String>,
    ) => {
      if (this.env) {
        this.env
          .sys()
          .setenv(utils.importString(skName), utils.importString(skValue));
      }
    };
    this.SKIP_getenv = (skName: ptr<Internal.String>) => {
      if (this.env) {
        const value = this.env.sys().getenv(utils.importString(skName));
        return value ? utils.exportString(value) : null;
      }
      return null;
    };
    this.SKIP_unsetenv = (skName: ptr<Internal.String>) => {
      if (this.env) {
        this.env.sys().unsetenv(utils.importString(skName));
      }
    };
  };
}

class Manager implements ToWasmManager {
  constructor(private readonly env?: Environment) {}

  prepare = (wasm: object) => {
    const toWasm = wasm as ToWasm;
    const links = new LinksImpl(this.env);
    toWasm._ZSt9terminatev = () => {
      throw new Error("_ZSt9terminatev");
    };
    toWasm._ZNSt9exceptionD2Ev = () => {
      throw new Error("_ZNSt9exceptionD2Ev");
    };
    toWasm._ZNKSt9exception4whatEv = () => {
      throw new Error("_ZNKSt9exception4whatEv");
    };
    toWasm._ZdlPv = () => {
      throw new Error("_ZdlPv");
    };
    toWasm.abort = (err: ptr<Internal.T<unknown>>) => {
      throw new Error("Abort " + err);
    };
    toWasm.abortOnCannotGrowMemory = (err: ptr<Internal.T<unknown>>) => {
      throw new Error("Abort on cannot grow memory " + err);
    };
    toWasm.__setErrNo = (err: ptr<Internal.T<unknown>>) => {
      throw new Error("ErrNo " + err);
    };
    toWasm.__cxa_throw = (
      _exn: ptr<Internal.T<unknown>>,
      _infi: ptr<Internal.T<unknown>>,
      _dest: ptr<Internal.T<unknown>>,
    ) => {
      throw new Error("Not managed exception");
    };
    toWasm.SKIP_throw_cruntime = (code: int) => links.SKIP_throw_cruntime(code);
    toWasm.cos = Math.cos;
    toWasm.sin = Math.sin;
    toWasm.sqrt = Math.sqrt;
    toWasm.round = Math.round;
    toWasm.ceil = Math.ceil;
    toWasm.pow = Math.pow;
    toWasm.floor = Math.floor;
    // JS `%` is the truncated remainder (sign of the dividend), matching C fmod
    toWasm.fmod = (v: float, d: float) => v % d;
    toWasm.SKIP_Math_log = Math.log;
    toWasm.SKIP_Math_acos = Math.acos;
    toWasm.SKIP_Math_arcCos = Math.acos;
    toWasm.SKIP_Math_asin = Math.asin;
    toWasm.SKIP_Math_log10 = Math.log10;
    toWasm.SKIP_Math_exp = Math.exp;
    toWasm.SKIP_JS_timeStamp = () => links.SKIP_JS_timeStamp();
    toWasm.SKIP_print_error = (strPtr: ptr<Internal.String>) =>
      links.SKIP_print_error(strPtr);
    toWasm.SKIP_print_error_raw = (strPtr: ptr<Internal.String>) =>
      links.SKIP_print_error_raw(strPtr);
    toWasm.SKIP_print_debug = (strPtr: ptr<Internal.String>) =>
      links.SKIP_print_debug(strPtr);
    toWasm.SKIP_print_debug_raw = (strPtr: ptr<Internal.String>) =>
      links.SKIP_print_debug_raw(strPtr);
    toWasm.SKIP_print_raw = (strPtr: ptr<Internal.String>) =>
      links.SKIP_print_raw(strPtr);
    toWasm.SKIP_print_char = (strPtr: ptr<Internal.String>) =>
      links.SKIP_print_char(strPtr);
    toWasm.SKIP_print_string = (strPtr: ptr<Internal.String>) =>
      links.SKIP_print_string(strPtr);
    toWasm.SKIP_delete_external_exception = (actor: int) =>
      links.SKIP_delete_external_exception(actor);
    toWasm.SKIP_external_exception_message = (actor: int) =>
      links.SKIP_external_exception_message(actor);
    toWasm.SKIP_external_exception_stack = (actor: int) =>
      links.SKIP_external_exception_stack(actor);
    toWasm.SKIP_js_time_ms_lo = () => links.SKIP_js_time_ms_lo();
    toWasm.SKIP_js_time_ms_hi = () => links.SKIP_js_time_ms_hi();
    toWasm.SKIP_localetimezone = (year: int, month: int, day: int) =>
      links.SKIP_localetimezone(year, month, day);
    toWasm.SKIP_localetimezonename = (year: int, month: int, day: int) =>
      links.SKIP_localetimezonename(year, month, day);
    toWasm.SKIP_js_get_entropy = () => links.SKIP_js_get_entropy();
    toWasm.SKIP_js_get_argc = () => links.SKIP_js_get_argc();
    toWasm.SKIP_js_get_argn = (index: int) => links.SKIP_js_get_argn(index);
    toWasm.SKIP_js_get_envc = () => links.SKIP_js_get_envc();
    toWasm.SKIP_js_get_envn = (index: int) => links.SKIP_js_get_envn(index);
    toWasm.SKIP_FileSystem_appendTextFile = (
      path: ptr<Internal.String>,
      contents: ptr<Internal.String>,
    ) => links.SKIP_FileSystem_appendTextFile(path, contents);
    toWasm.SKIP_setenv = (
      skName: ptr<Internal.String>,
      skValue: ptr<Internal.String>,
    ) => links.SKIP_setenv(skName, skValue);
    toWasm.SKIP_getenv = (skName: ptr<Internal.String>) =>
      links.SKIP_getenv(skName);
    toWasm.SKIP_unsetenv = (skName: ptr<Internal.String>) =>
      links.SKIP_unsetenv(skName);
    return links;
  };
}

interface ToWasm {
  _ZSt9terminatev: () => void;
  _ZNSt9exceptionD2Ev: () => void;
  _ZNKSt9exception4whatEv: () => void;
  _ZdlPv: () => void;
  abort: (err: ptr<Internal.T<unknown>>) => void;
  abortOnCannotGrowMemory: (err: ptr<Internal.T<unknown>>) => void;
  __setErrNo: (err: ptr<Internal.T<unknown>>) => void;
  __cxa_throw: (
    exn: ptr<Internal.T<unknown>>,
    infi: ptr<Internal.T<unknown>>,
    dest: ptr<Internal.T<unknown>>,
  ) => void;
  SKIP_throw_cruntime: (code: int) => void;
  SKIP_JS_timeStamp: () => float;
  cos: (v: float) => float;
  sin: (v: float) => float;
  sqrt: (v: float) => float;
  round: (v: float) => float;
  ceil: (v: float) => float;
  pow: (v: float, p: float) => float;
  floor: (v: float) => float;
  fmod: (v: float, d: float) => float;
  SKIP_Math_log: (v: float) => float;
  SKIP_Math_acos: (v: float) => float;
  SKIP_Math_arcCos: (v: float) => float;
  SKIP_Math_asin: (v: float) => float;
  SKIP_Math_log10: (v: float) => float;
  SKIP_Math_exp: (v: float) => float;
  SKIP_print_error: (strPtr: ptr<Internal.String>) => void;
  SKIP_print_error_raw: (strPtr: ptr<Internal.String>) => void;
  SKIP_print_debug: (strPtr: ptr<Internal.String>) => void;
  SKIP_print_debug_raw: (strPtr: ptr<Internal.String>) => void;
  SKIP_print_raw: (strPtr: ptr<Internal.String>) => void;
  SKIP_print_char: (strPtr: ptr<Internal.String>) => void;
  SKIP_print_string: (strPtr: ptr<Internal.String>) => void;
  SKIP_delete_external_exception: (exc: int) => void;
  SKIP_external_exception_message: (exc: int) => ptr<Internal.String>;
  SKIP_external_exception_stack: (exc: int) => ptr<Internal.String>;
  SKIP_js_time_ms_lo: () => int;
  SKIP_js_time_ms_hi: () => int;
  SKIP_localetimezone: (year: int, month: int, day: int) => int;
  SKIP_localetimezonename: (
    year: int,
    month: int,
    day: int,
  ) => ptr<Internal.String>;
  SKIP_js_get_entropy: () => int;
  SKIP_js_get_argc: () => int;
  SKIP_js_get_argn: (index: int) => ptr<Internal.String>;
  SKIP_js_get_envc: () => int;
  SKIP_js_get_envn: (index: int) => ptr<Internal.String>;
  SKIP_FileSystem_appendTextFile: (
    path: ptr<Internal.String>,
    contents: ptr<Internal.String>,
  ) => void;
  SKIP_setenv: (
    skName: ptr<Internal.String>,
    skvalue: ptr<Internal.String>,
  ) => void;
  SKIP_getenv: (skName: ptr<Internal.String>) => Nullable<ptr<Internal.String>>;
  SKIP_unsetenv: (skName: ptr<Internal.String>) => void;
}

/* @sk runtime */
export function init(env?: Environment) {
  return Promise.resolve(new Manager(env));
}
