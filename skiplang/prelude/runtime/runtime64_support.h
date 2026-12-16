#ifndef SKIP_RUNTIME64_SUPPORT_H
#define SKIP_RUNTIME64_SUPPORT_H

#include <cstdint>
#include <exception>

extern "C" {
#include "runtime.h"

typedef struct {
  char* head;
  char* page;
  char* end;
} sk_saved_obstack_t;

void* sk_get_exception_type(void*);
void* sk_get_exception_message(void*);
sk_saved_obstack_t* SKIP_new_Obstack();
void SKIP_destroy_Obstack(sk_saved_obstack_t*);
void sk_obstack_set_on_free_page_hook(void (*hook)(const void*, const void*));
void sk_obstack_set_trace_doom_hooks(void (*mark_doomed_fn)(const void*,
                                                            const void*),
                                     void (*sweep_doomed_fn)(void));
}

namespace skip {

constexpr uint16_t kMaxBacktraceFrames = 64;

struct RawBacktrace {
  uintptr_t pcs[kMaxBacktraceFrames];
  uint16_t count = 0;
  bool truncated = false;
};

struct SkipException : std::exception {
  explicit SkipException(void* exc) : m_skipException(exc), m_trace{} {}
  explicit SkipException(void* exc, const RawBacktrace& trace)
      : m_skipException(exc), m_trace(trace) {}

  virtual const char* what() const noexcept override {
    char* str = (char*)sk_get_exception_message(m_skipException);
    sk_string_check_c_safe(str);
    return str;
  }

  const char* name() const noexcept {
    char* str = (char*)sk_get_exception_type(m_skipException);
    sk_string_check_c_safe(str);
    return str;
  }

  // Offset +8: MUST remain the first data member for bootstrap skc ABI.
  void* m_skipException;
  RawBacktrace m_trace;
};

namespace stacktrace {
enum class BacktraceMode {
  Off,
  Normal,
  Full,
};

BacktraceMode getBacktraceMode();
void invalidateBacktraceModeCache();
bool shouldCaptureOnThrow();
void captureRawBacktrace(RawBacktrace& out, int skipFrames = 0);
void recordActiveTrace(void* exc, const RawBacktrace& trace);
void sweepDeadActiveTraces(int (*isLive)(const void*));
bool lookupActiveTrace(void* exc, RawBacktrace& out,
                       bool includeStatic = false);
void rekeyActiveTrace(void* oldExc, void* newExc);
void onMoveActiveTrace(void* oldExc, void* newExc);
void clearActiveTracesInRange(const void* start, const void* end);
void markActiveTracesDoomedInRange(const void* start, const void* end);
void sweepDoomedActiveTraces(void);
void printBacktrace(const RawBacktrace& trace, bool full = false);
void printCurrentStackTrace(bool full = false);
void initHooks();
}  // namespace stacktrace

}  // namespace skip
#endif
