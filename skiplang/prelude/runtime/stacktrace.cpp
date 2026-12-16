#ifndef SKIP64
#error "This file requires -DSKIP64"
#endif

#include <backtrace.h>
#include <cxxabi.h>
#include <dlfcn.h>

#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "runtime64_support.h"

namespace skip {
namespace stacktrace {

namespace {

constexpr size_t kActiveTraceRingSize = 8;

struct ActiveTraceSlot {
  void* exc = nullptr;
  RawBacktrace trace{};
  bool doomed = false;
};

thread_local ActiveTraceSlot g_active_traces[kActiveTraceRingSize];
thread_local size_t g_active_trace_next = 0;
thread_local size_t g_active_trace_count = 0;

// Packed SKIP_BACKTRACE mode cache: upper 56 bits = invalidation generation,
// low 8 bits = 0xff (uninitialized) | 0 (Off) | 1 (Normal) | 2 (Full).
constexpr uint64_t kBtModeUninit = 0xffu;
std::atomic<uint64_t> g_bt_mode_state{kBtModeUninit};

// Thread-local staging buffers for Skip FFI (avoids sret/layout coupling).
thread_local RawBacktrace g_ffi_captured{};
thread_local std::vector<uintptr_t> g_ffi_sym_input;

struct ResolvedFrame {
  uintptr_t address = 0;
  std::string symbol;
  std::string file;
  int32_t line = 0;
  bool inlined = false;
};

thread_local std::vector<ResolvedFrame> g_ffi_sym_frames;

void lbtErrorCallback(void* /* data */, const char* /* msg */,
                      int /* errnum */) {
  // Suppress noisy libbacktrace diagnostics on stripped binaries or missing
  // debug info; symbolization falls back cleanly to syminfo / dladdr.
}

struct backtrace_state* getBacktraceState() {
  static struct backtrace_state* const state = backtrace_create_state(
      nullptr, 1 /* threaded */, lbtErrorCallback, nullptr);
  return state;
}

struct CaptureContext {
  RawBacktrace* out;
  int skip;
};

int simpleCaptureCallback(void* data, uintptr_t pc) {
  auto* ctx = static_cast<CaptureContext*>(data);
  if (ctx->skip > 0) {
    ctx->skip--;
    return 0;
  }
  if (pc == 0 || pc == UINTPTR_MAX) {
    return 0;
  }
  if (ctx->out->count >= kMaxBacktraceFrames) {
    ctx->out->truncated = true;
    return 1;
  }
  ctx->out->pcs[ctx->out->count++] = pc;
  return 0;
}

std::string demangleSymbol(const char* raw) {
  if (raw == nullptr || raw[0] == '\0') {
    return std::string();
  }
  // Skip symbols emitted by skc start with "sk.".
  if (strncmp(raw, "sk.", 3) == 0) {
    const char* rest = raw + 3;
    // Reactive backend symbols already look like "Module.Class::method<T>".
    // Legacy backend symbols use "__" for "::" and "_" between segments.
    if (strstr(rest, "::") != nullptr || strchr(rest, '<') != nullptr ||
        strchr(rest, '.') != nullptr) {
      return std::string(rest);
    }
    std::string out;
    out.reserve(strlen(rest));
    for (const char* p = rest; *p != '\0';) {
      if (p[0] == '_' && p[1] == '_') {
        out += "::";
        p += 2;
      } else {
        out.push_back(*p++);
      }
    }
    return out;
  }
  // C++ Itanium ABI mangled symbols start with "_Z".
  if (raw[0] == '_' && raw[1] == 'Z') {
    int status = 0;
    char* demangled = abi::__cxa_demangle(raw, nullptr, nullptr, &status);
    if (status == 0 && demangled != nullptr) {
      std::string res(demangled);
      free(demangled);
      return res;
    }
    free(demangled);
  }
  return std::string(raw);
}

struct PcInfoContext {
  uintptr_t pc;
  std::vector<ResolvedFrame>* frames;
  size_t count;
};

int pcInfoCallback(void* data, uintptr_t /* pc */, const char* filename,
                   int lineno, const char* function) {
  auto* ctx = static_cast<PcInfoContext*>(data);
  if (function == nullptr && filename == nullptr && lineno == 0) {
    return 0;
  }
  ResolvedFrame frame;
  frame.address = ctx->pc;
  if (function != nullptr) {
    frame.symbol = demangleSymbol(function);
  }
  if (filename != nullptr) {
    frame.file = filename;
  }
  frame.line = lineno;
  frame.inlined = false;
  ctx->frames->push_back(std::move(frame));
  ctx->count++;
  return 0;
}

struct SyminfoContext {
  uintptr_t pc;
  std::string symbol;
  bool found = false;
};

void syminfoCallback(void* data, uintptr_t /* pc */, const char* symname,
                     uintptr_t symval, uintptr_t /* symsize */) {
  auto* ctx = static_cast<SyminfoContext*>(data);
  if (symname != nullptr && symname[0] != '\0') {
    ctx->symbol = demangleSymbol(symname);
    if (symval != 0 && ctx->pc >= symval) {
      uintptr_t offset = ctx->pc - symval;
      if (offset > 0) {
        char buf[32];
        snprintf(buf, sizeof(buf), "+0x%" PRIxPTR, offset);
        ctx->symbol += buf;
      }
    }
    ctx->found = true;
  }
}

void symbolizeSinglePc(struct backtrace_state* state, uintptr_t pc,
                       std::vector<ResolvedFrame>& out) {
  // backtrace_simple already decrements return PCs by 1 when !ip_before_insn.
  const uintptr_t query_pc = pc;
  const size_t before = out.size();

  if (state != nullptr && query_pc != 0) {
    PcInfoContext pc_ctx{pc, &out, 0};
    backtrace_pcinfo(state, query_pc, pcInfoCallback, lbtErrorCallback,
                     &pc_ctx);
    // libbacktrace reports frames from innermost inlined callee to outermost
    // physical caller, so all but the last frame emitted for this PC are inlined.
    if (out.size() > before + 1) {
      for (size_t i = before; i + 1 < out.size(); i++) {
        out[i].inlined = true;
      }
    }
  }

  // If DWARF gave frames with filenames/lines but no symbol name on the outer
  // physical frame, or gave nothing at all, try syminfo and dladdr.
  bool have_symbol = (out.size() > before) && !out.back().symbol.empty();

  if (!have_symbol) {
    SyminfoContext sym_ctx;
    sym_ctx.pc = pc;
    if (state != nullptr && query_pc != 0) {
      backtrace_syminfo(state, query_pc, syminfoCallback, lbtErrorCallback,
                        &sym_ctx);
    }

    std::string fallback_file;
    if (!sym_ctx.found && query_pc != 0) {
      Dl_info info;
      if (dladdr(reinterpret_cast<void*>(query_pc), &info) != 0) {
        if (info.dli_sname != nullptr && info.dli_sname[0] != '\0') {
          sym_ctx.symbol = demangleSymbol(info.dli_sname);
          if (info.dli_saddr != nullptr &&
              query_pc >= reinterpret_cast<uintptr_t>(info.dli_saddr)) {
            uintptr_t offset =
                query_pc - reinterpret_cast<uintptr_t>(info.dli_saddr);
            if (offset > 0) {
              char buf[32];
              snprintf(buf, sizeof(buf), "+0x%" PRIxPTR, offset);
              sym_ctx.symbol += buf;
            }
          }
          sym_ctx.found = true;
        }
        if (info.dli_fname != nullptr) {
          fallback_file = info.dli_fname;
        }
      }
    }

    if (out.size() == before) {
      ResolvedFrame frame;
      frame.address = pc;
      frame.symbol = sym_ctx.symbol;
      frame.file = fallback_file;
      out.push_back(std::move(frame));
    } else if (sym_ctx.found) {
      out.back().symbol = sym_ctx.symbol;
    }
  }
}

bool symbolMatches(const std::string& sym, const char* name) {
  const size_t len = strlen(name);
  if (sym.size() < len) return false;
  if (sym.compare(0, len, name) != 0) return false;
  if (sym.size() == len) return true;
  // Allow "+0x..." offset suffix or C++ parameter list "(...)".
  char next = sym[len];
  return next == '+' || next == '(';
}

bool isThrowMarker(const std::string& sym) {
  return symbolMatches(sym, "SKIP_throw") ||
         symbolMatches(sym, "SKIP_rethrow") ||
         symbolMatches(sym, "SKIP_throw_cruntime") ||
         symbolMatches(sym, "SKIP_throw_UnreachableMethodCall") ||
         symbolMatches(sym, "SKIP_throw_UnreachableWithExplanation") ||
         symbolMatches(sym, "SKIP_unreachableMethodCall") ||
         symbolMatches(sym, "SKIP_unreachableWithExplanation") ||
         symbolMatches(sym, "SKIP_backtrace_capture") ||
         symbolMatches(sym, "skip::stacktrace::captureRawBacktrace");
}

void symbolizePcs(const uintptr_t* pcs, size_t count, bool full,
                  std::vector<ResolvedFrame>& out) {
  out.clear();
  if (count == 0) return;

  struct backtrace_state* state = getBacktraceState();
  std::vector<ResolvedFrame> all;
  all.reserve(count);
  for (size_t i = 0; i < count; i++) {
    symbolizeSinglePc(state, pcs[i], all);
  }

  if (full || getBacktraceMode() == BacktraceMode::Full) {
    out = std::move(all);
    return;
  }

  // Drop runtime throw/capture frames above the last marker ONLY if a marker
  // is present (never drop everything on stripped binaries or terminate()).
  size_t start = 0;
  for (size_t i = 0; i < all.size(); i++) {
    if (isThrowMarker(all[i].symbol)) {
      start = i + 1;
    }
  }
  if (start >= all.size()) {
    start = 0;
  }

  size_t end = all.size();
  for (size_t i = start; i < all.size(); i++) {
    if (symbolMatches(all[i].symbol, "skip_main")) {
      end = i + 1;
      break;
    }
    if (symbolMatches(all[i].symbol, "main")) {
      end = i;
      break;
    }
  }

  out.reserve(end - start);
  for (size_t i = start; i < end; i++) {
    out.push_back(std::move(all[i]));
  }
}

void printResolvedFrames(const std::vector<ResolvedFrame>& frames,
                         bool truncated) {
  for (size_t i = 0; i < frames.size(); i++) {
    const auto& f = frames[i];
    const char* sym = f.symbol.empty() ? "???" : f.symbol.c_str();
    if (!f.file.empty() && f.line > 0) {
      fprintf(stderr, "  #%zu %s at %s:%d%s\n", i, sym, f.file.c_str(), f.line,
              f.inlined ? " [inlined]" : "");
    } else if (!f.file.empty()) {
      fprintf(stderr, "  #%zu %s (%s) [0x%" PRIxPTR "]\n", i, sym,
              f.file.c_str(), f.address);
    } else {
      fprintf(stderr, "  #%zu %s [0x%" PRIxPTR "]\n", i, sym, f.address);
    }
  }
  if (truncated) {
    fprintf(stderr, "  ... (backtrace truncated at %u frames)\n",
            (unsigned)kMaxBacktraceFrames);
  }
}

}  // namespace

static BacktraceMode parseBacktraceModeFromEnv() {
  const char* env = getenv("SKIP_BACKTRACE");
  if (env != nullptr) {
    if (strcmp(env, "0") == 0 || strcmp(env, "off") == 0 ||
        strcmp(env, "false") == 0) {
      return BacktraceMode::Off;
    }
    if (strcmp(env, "full") == 0) {
      return BacktraceMode::Full;
    }
    if (strcmp(env, "1") == 0 || strcmp(env, "on") == 0 ||
        strcmp(env, "true") == 0) {
      return BacktraceMode::Normal;
    }
  }
#ifdef SKIP_RELEASE
  return BacktraceMode::Off;
#else
  return BacktraceMode::Normal;
#endif
}

BacktraceMode getBacktraceMode() {
  uint64_t st = g_bt_mode_state.load(std::memory_order_acquire);
  uint64_t val = st & 0xffu;
  if (val != kBtModeUninit) {
    return static_cast<BacktraceMode>(val);
  }
  BacktraceMode mode = parseBacktraceModeFromEnv();
  uint64_t desired = (st & ~uint64_t{0xffu}) | static_cast<uint64_t>(mode);
  if (g_bt_mode_state.compare_exchange_strong(st, desired,
                                              std::memory_order_release,
                                              std::memory_order_acquire)) {
    return mode;
  }
  val = st & 0xffu;
  return (val != kBtModeUninit) ? static_cast<BacktraceMode>(val) : mode;
}

void invalidateBacktraceModeCache() {
  uint64_t st = g_bt_mode_state.load(std::memory_order_relaxed);
  for (;;) {
    uint64_t next_gen = ((st >> 8) + 1) << 8;
    uint64_t desired = next_gen | kBtModeUninit;
    if (g_bt_mode_state.compare_exchange_weak(st, desired,
                                              std::memory_order_release,
                                              std::memory_order_relaxed)) {
      return;
    }
  }
}

bool shouldCaptureOnThrow() {
  return getBacktraceMode() != BacktraceMode::Off;
}

__attribute__((noinline)) void captureRawBacktrace(RawBacktrace& out,
                                                   int skipFrames) {
  out.count = 0;
  out.truncated = false;
  struct backtrace_state* state = getBacktraceState();
  if (state == nullptr) return;
  CaptureContext ctx{&out, skipFrames};
  backtrace_simple(state, 1 /* skip captureRawBacktrace */,
                   simpleCaptureCallback, lbtErrorCallback, &ctx);
}

void recordActiveTrace(void* exc, const RawBacktrace& trace) {
  if (exc == nullptr) return;
  // Update existing slot for exc if present.
  for (size_t i = 0; i < kActiveTraceRingSize; i++) {
    if (g_active_traces[i].exc == exc) {
      g_active_traces[i].trace = trace;
      g_active_traces[i].doomed = false;
      return;
    }
  }
  size_t idx = g_active_trace_next % kActiveTraceRingSize;
  g_active_trace_next++;
  if (g_active_traces[idx].exc == nullptr) {
    g_active_trace_count++;
  }
  g_active_traces[idx].exc = exc;
  g_active_traces[idx].trace = trace;
  g_active_traces[idx].doomed = false;
}

static bool isStaticSingleton(void* exc) {
  if (exc == nullptr) return true;
  if (!sk_is_static(exc)) return false;
  if (sk_gc_get_current_heap() != nullptr) {
    return sk_gc_owns_ptr(exc) == 0;
  }
  SKIP_gc_type_t* ty = get_gc_type(static_cast<char*>(exc));
  return ty != nullptr && ty->m_userByteSize == 0;
}

bool lookupActiveTrace(void* exc, RawBacktrace& out, bool includeStatic) {
  if (exc == nullptr || g_active_trace_count == 0) return false;
  if (!includeStatic && isStaticSingleton(exc)) return false;
  for (size_t k = 0; k < kActiveTraceRingSize; k++) {
    size_t idx = (g_active_trace_next + kActiveTraceRingSize - 1 - k) %
                 kActiveTraceRingSize;
    if (g_active_traces[idx].exc == exc) {
      out = g_active_traces[idx].trace;
      return true;
    }
  }
  return false;
}

void rekeyActiveTrace(void* oldExc, void* newExc) {
  if (g_active_trace_count == 0 || oldExc == nullptr || newExc == nullptr) {
    return;
  }
  if (oldExc == newExc) {
    for (size_t i = 0; i < kActiveTraceRingSize; i++) {
      if (g_active_traces[i].exc == oldExc) {
        g_active_traces[i].doomed = false;
      }
    }
    return;
  }
  size_t oldIdx = kActiveTraceRingSize;
  for (size_t i = 0; i < kActiveTraceRingSize; i++) {
    if (g_active_traces[i].exc == oldExc) {
      oldIdx = i;
      break;
    }
  }
  // If oldExc is not in the ring (e.g. a copy/GC move hook already rekeyed it
  // to newExc before SKIP_replaceExnWithOld ran), leave any live entry at
  // newExc intact.
  if (oldIdx == kActiveTraceRingSize) {
    return;
  }
  for (size_t i = 0; i < kActiveTraceRingSize; i++) {
    if (i != oldIdx && g_active_traces[i].exc == newExc) {
      g_active_traces[i].exc = nullptr;
      g_active_traces[i].trace.count = 0;
      g_active_traces[i].trace.truncated = false;
      g_active_traces[i].doomed = false;
      g_active_trace_count--;
    }
  }
  g_active_traces[oldIdx].exc = newExc;
  g_active_traces[oldIdx].doomed = false;
}

void onMoveActiveTrace(void* oldExc, void* newExc) {
  if (g_active_trace_count == 0 || oldExc == nullptr || newExc == nullptr) {
    return;
  }
  if (oldExc == newExc) {
    for (size_t i = 0; i < kActiveTraceRingSize; i++) {
      if (g_active_traces[i].exc == oldExc) {
        g_active_traces[i].doomed = false;
      }
    }
    return;
  }
  size_t oldIdx = kActiveTraceRingSize;
  // Single pass: locate oldExc while evicting any stale slot already holding
  // newExc (a memory copy/evacuation overwrote address newExc).
  for (size_t i = 0; i < kActiveTraceRingSize; i++) {
    if (g_active_traces[i].exc == oldExc) {
      oldIdx = i;
    } else if (g_active_traces[i].exc == newExc) {
      g_active_traces[i].exc = nullptr;
      g_active_traces[i].trace.count = 0;
      g_active_traces[i].trace.truncated = false;
      g_active_traces[i].doomed = false;
      g_active_trace_count--;
    }
  }
  if (oldIdx == kActiveTraceRingSize) {
    return;
  }
  g_active_traces[oldIdx].exc = newExc;
  g_active_traces[oldIdx].doomed = false;
}

void clearActiveTracesInRange(const void* start, const void* end) {
  if (g_active_trace_count == 0) return;
  const auto lo = reinterpret_cast<uintptr_t>(start);
  const auto hi = reinterpret_cast<uintptr_t>(end);
  for (size_t i = 0; i < kActiveTraceRingSize; i++) {
    if (g_active_traces[i].exc != nullptr) {
      const auto addr = reinterpret_cast<uintptr_t>(g_active_traces[i].exc);
      if (addr >= lo && addr < hi) {
        g_active_traces[i].exc = nullptr;
        g_active_traces[i].trace.count = 0;
        g_active_traces[i].trace.truncated = false;
        g_active_traces[i].doomed = false;
        g_active_trace_count--;
      }
    }
  }
}

void markActiveTracesDoomedInRange(const void* start, const void* end) {
  if (g_active_trace_count == 0) return;
  const auto lo = reinterpret_cast<uintptr_t>(start);
  const auto hi = reinterpret_cast<uintptr_t>(end);
  for (size_t i = 0; i < kActiveTraceRingSize; i++) {
    if (g_active_traces[i].exc != nullptr) {
      const auto addr = reinterpret_cast<uintptr_t>(g_active_traces[i].exc);
      g_active_traces[i].doomed = (addr >= lo && addr < hi);
    } else {
      g_active_traces[i].doomed = false;
    }
  }
}

void sweepDoomedActiveTraces(void) {
  if (g_active_trace_count == 0) return;
  for (size_t i = 0; i < kActiveTraceRingSize; i++) {
    if (g_active_traces[i].exc != nullptr && g_active_traces[i].doomed) {
      g_active_traces[i].exc = nullptr;
      g_active_traces[i].trace.count = 0;
      g_active_traces[i].trace.truncated = false;
      g_active_traces[i].doomed = false;
      g_active_trace_count--;
    }
  }
}

void sweepDeadActiveTraces(int (*isLive)(const void*)) {
  if (g_active_trace_count == 0 || isLive == nullptr) return;
  for (size_t i = 0; i < kActiveTraceRingSize; i++) {
    if (g_active_traces[i].exc != nullptr && !isLive(g_active_traces[i].exc)) {
      g_active_traces[i].exc = nullptr;
      g_active_traces[i].trace.count = 0;
      g_active_traces[i].trace.truncated = false;
      g_active_traces[i].doomed = false;
      g_active_trace_count--;
    }
  }
}

void printBacktrace(const RawBacktrace& trace, bool full) {
  std::vector<ResolvedFrame> frames;
  symbolizePcs(trace.pcs, trace.count, full, frames);
  printResolvedFrames(frames, trace.truncated);
}

void printCurrentStackTrace(bool full) {
  RawBacktrace trace{};
  captureRawBacktrace(trace, 1);
  printBacktrace(trace, full);
}

void initHooks() {
  sk_obstack_set_on_free_page_hook(clearActiveTracesInRange);
  sk_obstack_set_trace_doom_hooks(markActiveTracesDoomedInRange,
                                  sweepDoomedActiveTraces);
  sk_copy_set_on_move_hook(onMoveActiveTrace);
  sk_gc_set_trace_hooks(onMoveActiveTrace, clearActiveTracesInRange,
                        sweepDeadActiveTraces);
}

extern "C" {

void SKIP_rethrow(void* exc) {
  SKIP_gc_set_exn_root(exc);
  RawBacktrace trace{};
  if (!lookupActiveTrace(exc, trace, /*includeStatic=*/true)) {
    if (shouldCaptureOnThrow()) {
      captureRawBacktrace(trace, 0);
      recordActiveTrace(exc, trace);
    }
  }
  throw SkipException(exc, trace);
}

int32_t SKIP_backtrace_capture(int32_t skip_frames) {
  int skip = (skip_frames < 0) ? 0 : (int)skip_frames;
  captureRawBacktrace(g_ffi_captured, skip);
  return (int32_t)g_ffi_captured.count;
}

int32_t SKIP_backtrace_load_exception(void* exc) {
  RawBacktrace trace{};
  if (!lookupActiveTrace(exc, trace, /*includeStatic=*/true)) {
    return -1;
  }
  g_ffi_captured = trace;
  return (int32_t)trace.count;
}

int64_t SKIP_backtrace_get_pc(int32_t idx) {
  if (idx < 0 || static_cast<size_t>(idx) >= g_ffi_captured.count) {
    return 0;
  }
  return (int64_t)g_ffi_captured.pcs[idx];
}

int32_t SKIP_backtrace_is_truncated(void) {
  return g_ffi_captured.truncated ? 1 : 0;
}

void SKIP_backtrace_sym_reset(void) {
  g_ffi_sym_input.clear();
  g_ffi_sym_frames.clear();
}

void SKIP_backtrace_sym_push_pc(int64_t pc) {
  g_ffi_sym_input.push_back((uintptr_t)pc);
}

int32_t SKIP_backtrace_sym_run(int32_t full) {
  symbolizePcs(g_ffi_sym_input.data(), g_ffi_sym_input.size(), full != 0,
               g_ffi_sym_frames);
  return (int32_t)g_ffi_sym_frames.size();
}

int64_t SKIP_backtrace_sym_address(int32_t idx) {
  if (idx < 0 || (size_t)idx >= g_ffi_sym_frames.size()) {
    return 0;
  }
  return (int64_t)g_ffi_sym_frames[idx].address;
}

char* SKIP_backtrace_sym_symbol(int32_t idx) {
  if (idx < 0 || (size_t)idx >= g_ffi_sym_frames.size()) {
    return sk_string_create("", 0);
  }
  const auto& s = g_ffi_sym_frames[idx].symbol;
  return sk_string_create(s.c_str(), (uint32_t)s.size());
}

char* SKIP_backtrace_sym_file(int32_t idx) {
  if (idx < 0 || (size_t)idx >= g_ffi_sym_frames.size()) {
    return sk_string_create("", 0);
  }
  const auto& s = g_ffi_sym_frames[idx].file;
  return sk_string_create(s.c_str(), (uint32_t)s.size());
}

int32_t SKIP_backtrace_sym_line(int32_t idx) {
  if (idx < 0 || (size_t)idx >= g_ffi_sym_frames.size()) {
    return 0;
  }
  return g_ffi_sym_frames[idx].line;
}

int32_t SKIP_backtrace_sym_inlined(int32_t idx) {
  if (idx < 0 || (size_t)idx >= g_ffi_sym_frames.size()) {
    return 0;
  }
  return g_ffi_sym_frames[idx].inlined ? 1 : 0;
}

char* SKIP_backtrace_wasm_raw(void* /* exc */) {
  return sk_string_create("", 0);
}

}  // extern "C"

}  // namespace stacktrace
}  // namespace skip
