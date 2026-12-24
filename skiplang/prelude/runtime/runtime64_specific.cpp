#ifndef SKIP64
#error "This file requires -DSKIP64"
#endif

extern "C" {
#include "runtime.h"
}
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#ifdef __APPLE__
#include <sys/syslimits.h>
#else
#include <linux/limits.h>
#endif
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdint>
#include <exception>
#include <iostream>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "runtime64_support.h"

extern "C" {
#include "xoroshiro128plus.h"
}

extern "C" __attribute__((weak)) char* sk_format_exception_chain(void*,
                                                                 int32_t) {
  return nullptr;
}

namespace {
void terminate() {
  skip::RawBacktrace trace{};
  bool have_trace = false;
  bool trace_already_printed = false;
  const bool bt_enabled = skip::stacktrace::getBacktraceMode() !=
                          skip::stacktrace::BacktraceMode::Off;

  try {
    std::exception_ptr eptr = std::current_exception();
    if (eptr) {
      std::rethrow_exception(eptr);
    }
  } catch (skip::SkipException& e) {
    trace = e.m_trace;
    have_trace = (trace.count > 0);
    bool printed = false;
    try {
      if (bt_enabled && have_trace) {
        // Re-record e.m_trace into the active ring in case the 8-slot ring
        // evicted it before terminate(), so sk_format_exception_chain always
        // finds and prints the captured trace.
        skip::stacktrace::recordActiveTrace(e.m_skipException, trace);
      }
      char* formatted = sk_format_exception_chain(
          e.m_skipException, (bt_enabled && have_trace) ? 1 : 0);
      if (formatted != nullptr) {
        size_t size = SKIP_String_byteSize(formatted);
        fprintf(stderr, "*** Uncaught exception: ");
        fwrite(formatted, 1, size, stderr);
        fputc('\n', stderr);
        printed = true;
        if (bt_enabled && have_trace) {
          trace_already_printed = true;
        }
      }
    } catch (...) {
      // Fall back to minimal C++ formatting below.
    }
    if (!printed) {
      try {
        fprintf(stderr, "*** Uncaught exception of type %s: %s\n", e.name(),
                e.what());
      } catch (...) {
        fprintf(stderr, "*** Uncaught Skip exception at %p\n",
                e.m_skipException);
      }
    }
  } catch (std::exception& e) {
    fprintf(stderr, "*** Uncaught exception: %s\n", e.what());
  } catch (...) {
    fprintf(stderr, "*** Uncaught unknown exception\n");
  }

  if (bt_enabled && !trace_already_printed) {
    fprintf(stderr, "*** Stack trace:\n");
    if (have_trace) {
      skip::stacktrace::printBacktrace(trace);
    } else {
      skip::stacktrace::printCurrentStackTrace();
    }
  }
  fflush(stderr);
  abort();
}
}  // namespace

extern "C" {

void SKIP_call0(void*);
void SKIP_initializeSkip();
void skip_main();
void SKIP_throw_EndOfFile();

void sk_string_check_c_safe(char* str) {
  size_t size = SKIP_String_byteSize(str);
  size_t len = strlen(str);
  if (len < size) {
    fprintf(stderr,
            "String contains embedded nul character. addr: %p size: %zu "
            "length: %zu bytes: ",
            str, size, len);
    fwrite(str, size, 1, stderr);
    fprintf(stderr, "\n");
    abort();
  } else if (len > size) {
    fprintf(stderr,
            "String not nul-terminated. addr: %p size: %zu length: %zu bytes: ",
            str, size, len);
    fwrite(str, size, 1, stderr);
    fprintf(stderr, "\n");
    abort();
  }
}

void SKIP_print_char(uint32_t x) {
  printf("%c", x);
}

void SKIP_throw(void* exc) {
  SKIP_gc_set_exn_root(exc);
  skip::RawBacktrace trace{};
  if (!skip::stacktrace::lookupActiveTrace(exc, trace,
                                           /*includeStatic=*/false)) {
    if (skip::stacktrace::shouldCaptureOnThrow()) {
      skip::stacktrace::captureRawBacktrace(trace, 0);
      skip::stacktrace::recordActiveTrace(exc, trace);
    }
  }
  throw skip::SkipException(exc, trace);
}

thread_local void* exn;

void* SKIP_getExn() {
  return exn;
}

void SKIP_saveExn(void* e) {
  exn = e;
  SKIP_gc_set_exn_root(e);
}

void SKIP_replaceExn(void* e) {
  void* prev = exn;
  exn = e;
  SKIP_gc_set_exn_root(e);
  if (prev != nullptr && prev != e) {
    skip::stacktrace::rekeyActiveTrace(prev, e);
  }
}

void SKIP_replaceExnWithOld(void* old_exc, void* new_exc) {
  exn = new_exc;
  SKIP_gc_set_exn_root(new_exc);
  skip::stacktrace::rekeyActiveTrace(old_exc, new_exc);
}

void SKIP_clearExn(void) {
  exn = NULL;
  SKIP_gc_set_exn_root(NULL);
}

static int argc = 0;
static char** argv = NULL;
extern char** environ;

int64_t SKIP_getArgc() {
  return argc;
}

char* SKIP_getArgN(int64_t n) {
  return sk_string_create(argv[n], strlen(argv[n]));
}

int64_t SKIP_get_envc() {
  char** p = nullptr;
  for (p = environ; *p != nullptr; ++p);
  return (int)(p - environ);
}

char* SKIP_get_envN(int64_t n) {
  return sk_string_create(environ[n], strlen(environ[n]));
}

char* sk_create_none_string_option();
char* sk_create_string_option(char* str);

char* SKIP_getenv(char* name) {
  sk_string_check_c_safe(name);
  char* value = getenv(name);
  if (value == nullptr) {
    return sk_create_none_string_option();
  }
  return sk_create_string_option(sk_string_create(value, strlen(value)));
}

void SKIP_setenv(char* name, char* value) {
  sk_string_check_c_safe(name);
  sk_string_check_c_safe(value);
  int rv = setenv(name, value, 1);
  if (rv != 0) {
    perror("setenv");
    exit(EXIT_FAILURE);
  }
  skip::stacktrace::invalidateBacktraceModeCache();
}

void SKIP_unsetenv(char* name) {
  sk_string_check_c_safe(name);
  int rv = unsetenv(name);
  if (rv != 0) {
    perror("unsetenv");
    exit(EXIT_FAILURE);
  }
  skip::stacktrace::invalidateBacktraceModeCache();
}

void SKIP_memory_init(int pargc, char** pargv);
void sk_persist_consts();

void sk_init(int pargc, char** pargv) {
  struct InitGuard {
    sk_saved_obstack_t* saved = nullptr;
    bool finished = false;
    ~InitGuard() {
      if (!finished) {
        sk_abort_persistent_init();
      }
      if (saved != nullptr) {
        SKIP_destroy_Obstack(saved);
      }
    }
  };

  argc = pargc;
  argv = pargv;
  skip::stacktrace::initHooks();
  InitGuard guard;
  sk_defer_shared_lock_downgrade(1);
#ifdef SKIP_LIBRARY
  // In shared-library mode, never pass synthetic argv to SKIP_memory_init (and
  // prevent macOS sk_disable_aslr from trying to re-exec the host process).
  SKIP_memory_init(0, NULL);
#else
  SKIP_memory_init(pargc, pargv);
#endif
  guard.saved = SKIP_new_Obstack();
  SKIP_initializeSkip();
  sk_persist_consts();
  guard.finished = true;
}

static void print(FILE* descr, char* str) {
  size_t size = SKIP_String_byteSize((char*)str);
  fwrite(str, size, 1, descr);
}

void SKIP_print_raw(char* str) {
  print(stdout, str);
}

void SKIP_print_error_raw(char* str) {
  print(stderr, str);
}

void SKIP_print_debug_raw(char* str) {
  SKIP_print_error_raw(str);
}

void SKIP_flush_stdout() {
  fflush(stdout);
  fflush(stderr);
}

void print_string(char* str) {
  print(stdout, str);
  printf("\n");
}

void SKIP_print_error(char* str) {
  print(stderr, str);
  fprintf(stderr, "\n");
}

void SKIP_print_debug(char* str) {
  SKIP_print_error(str);
}

char* SKIP_open_file(char* filename) {
  struct stat s;
  sk_string_check_c_safe(filename);

  int fd = open(filename, O_RDONLY);
  if (fd == -1) {
    perror("ERROR (open failed)");
    fprintf(stderr, "Could not open file: %s\n", filename);
    exit(ERROR_FILE_IO);
  }
  sk_fs_trace_record(filename, 0);
  int status = fstat(fd, &s);
  if (status == -1) {
    perror("ERROR (fstat failed)");
    fprintf(stderr, "Could not open file: %s\n", filename);
    exit(ERROR_FILE_IO);
  }
  size_t size = s.st_size;

  char* result;
  if (size == 0) {
    result = sk_string_create("", 0);
  } else {
    void* f = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (f == MAP_FAILED) {
      perror("ERROR (MAP FAILED)");
      fprintf(stderr, "Could not open file: %s\n", filename);
      exit(ERROR_FILE_IO);
    }
    result = sk_string_create((char*)f, size);
    munmap(f, size);
  }
  close(fd);
  return result;
}

void SKIP_write_to_file(int64_t fd, char* str) {
  size_t size = SKIP_String_byteSize(str);
  while (size > 0) {
    ssize_t written = write(fd, str, size);
    if (written < 0) {
      int err = errno;
      fprintf(stderr, "Could not write to file. %" PRId64 " (%d)\n", fd, err);
      exit(ERROR_FILE_IO);
    }
    size -= written;
  }
}

void SKIP_FileSystem_appendTextFile(char* filename, char* str_obj) {
  sk_string_check_c_safe(filename);

  int trace_active = sk_fs_trace_is_active();
  int existed_before = trace_active ? (access(filename, F_OK) == 0) : 1;
  int fd = open(filename, O_WRONLY | O_CREAT | O_APPEND, 0775);
  if (trace_active && fd >= 0 && !existed_before) {
    sk_fs_trace_record_created(filename);
  }
  (void)write(fd, str_obj, SKIP_String_byteSize(str_obj));
  close(fd);
}

bool SKIP_check_if_file_exists(char* filename) {
  sk_string_check_c_safe(filename);

  sk_fs_trace_record(filename, 0);
  bool res = (access(filename, F_OK) == 0);

  return res;
}

int32_t SKIP_notify(char* filename, int32_t tick) {
  sk_string_check_c_safe(filename);

  int fd = open(filename, O_CREAT | O_WRONLY, 0644);

  if (fd == -1) {
    return -1;
  }

  char buf_data[256];
  char* buf = buf_data;
  snprintf(buf, 256, "%d\n", tick);
  size_t size = strlen(buf);

  while (size > 0) {
    ssize_t written = write(fd, buf, size);
    if (written == -1) {
      close(fd);
      return -1;
    }
    buf += written;
    size -= written;
  }

  if (close(fd) == -1) {
    return -1;
  }

  return 0;
}

void SKIP_random_init() {
  std::random_device rd;
  std::uniform_int_distribution<uint64_t> dist(0, UINT64_MAX);
  uint64_t seed = dist(rd);
  xoroshiro128plus_init(seed);
}

uint64_t SKIP_random_next() {
  return xoroshiro128plus_next();
}

int64_t SKIP_time() {
  time_t res = time(nullptr);
  if (res == -1) {
    perror("time");
    exit(EXIT_FAILURE);
  }
  return (int64_t)res;
}

uint64_t SKIP_time_ms() {
  using namespace std::chrono;

  return duration_cast<milliseconds>(system_clock::now().time_since_epoch())
      .count();
}

uint64_t SKIP_time_ns() {
  using namespace std::chrono;

  return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch())
      .count();
}

void SKIP_sleep_ms(uint64_t ms) {
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

char* SKIP_unix_strftime(char* formatp, char* timep) {
  sk_string_check_c_safe(formatp);
  struct tm* tm = (struct tm*)timep;
  char buffer[1024];
  char cformat[1024];
  uint32_t byteSize = SKIP_String_byteSize(formatp);
  if (byteSize == 0) {
    return sk_string_create("", 0);
  }
  if (byteSize >= 1024) {
    fprintf(stderr, "format string too large");
    exit(ERROR_INVALID_STRING);
  }
  cformat[byteSize] = 0;
  memcpy(cformat, formatp, byteSize);
  size_t size = strftime(buffer, sizeof(buffer), cformat, tm);
  if (size > 0) {
    return sk_string_create(buffer, size);
  }
  // Retry with progressively larger buffers when a valid format expands past
  // 1024 bytes (e.g. "%2000Y").
  for (size_t cap = 2048; cap <= 65536; cap *= 2) {
    char* dyn = (char*)malloc(cap);
    if (dyn == NULL) {
      break;
    }
    size = strftime(dyn, cap, cformat, tm);
    if (size > 0) {
      char* out = sk_string_create(dyn, size);
      free(dyn);
      return out;
    }
    free(dyn);
  }
  return sk_string_create("", 0);
}

char* SKIP_strftime(char* formatp, int64_t timestamp) {
  time_t t = (time_t)timestamp;
  if ((int64_t)t != timestamp) {
    return sk_string_create("", 0);
  }
  struct tm tm = {};
  if (localtime_r(&t, &tm) == NULL) {
    return sk_string_create("", 0);
  }
  return SKIP_unix_strftime(formatp, (char*)&tm);
}

char* SKIP_strftime_utc(char* formatp, int64_t timestamp) {
  time_t t = (time_t)timestamp;
  if ((int64_t)t != timestamp) {
    return sk_string_create("", 0);
  }
  struct tm tm = {};
  if (gmtime_r(&t, &tm) == NULL) {
    return sk_string_create("", 0);
  }
  return SKIP_unix_strftime(formatp, (char*)&tm);
}

static uint32_t sk_days_in_month(uint32_t year, uint32_t month) {
  static const uint8_t kDays[12] = {31, 28, 31, 30, 31, 30,
                                    31, 31, 30, 31, 30, 31};
  if (month == 2 && (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0))) {
    return 29;
  }
  return kDays[month - 1];
}

static bool sk_localtime_for_date(struct tm* local, uint32_t year,
                                  uint32_t month, uint32_t day) {
  memset(local, 0, sizeof(*local));
  if (month < 1 || month > 12 || day < 1 ||
      day > sk_days_in_month(year, month)) {
    return false;
  }
  int64_t tm_year = (int64_t)year - 1900;
  if (tm_year < INT_MIN || tm_year > INT_MAX) {
    return false;
  }
  struct tm tm_info;
  memset(&tm_info, 0, sizeof(tm_info));
  tm_info.tm_year = (int)tm_year;
  tm_info.tm_mon = (int)(month - 1);
  tm_info.tm_mday = (int)day;
  tm_info.tm_isdst = -1;
  tm_info.tm_wday = -1;
  time_t t = mktime(&tm_info);
  if (t == (time_t)-1 && tm_info.tm_wday == -1) {
    return false;
  }
  return localtime_r(&t, local) != nullptr;
}

int32_t SKIP_localetimezone(uint32_t year, uint32_t month, uint32_t day) {
  struct tm local;
  if (!sk_localtime_for_date(&local, year, month, day)) {
    return 0;
  }
  return (int32_t)local.tm_gmtoff;
}

char* SKIP_localetimezonename(uint32_t year, uint32_t month, uint32_t day) {
  char buffer[128];
  struct tm local;
  if (!sk_localtime_for_date(&local, year, month, day)) {
    return sk_string_create("", 0);
  }
  size_t size = strftime(buffer, sizeof(buffer), "%Z", &local);
  return sk_string_create(buffer, size);
}

char* SKIP_getcwd() {
  char path[PATH_MAX];
  char* res = getcwd(path, PATH_MAX);
  if (res == NULL) {
    perror("getcwd");
    exit(EXIT_FAILURE);
  }
  return sk_string_create(path, strlen(path));
}

void SKIP_chdir(char* path) {
  sk_string_check_c_safe(path);
  int rv = chdir(path);
  if (rv != 0) {
    perror("chdir");
    exit(EXIT_FAILURE);
  }
}

int64_t SKIP_numThreads() {
  return 1;
}

void SKIP_string_to_file(char* str, char* file) {
  sk_string_check_c_safe(file);

  int fd = open(file, O_WRONLY | O_CREAT | O_TRUNC,
                S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH);
  if (fd >= 0) {
    sk_fs_trace_record_created(file);
  }
  if (fd < 0) {
    perror("open");
    exit(EXIT_FAILURE);
  }
  FILE* out = fdopen(fd, "w");
  if (out == NULL) {
    close(fd);
    perror("fdopen");
    exit(EXIT_FAILURE);
  }
  size_t size = SKIP_String_byteSize(str);
  while (size != 0) {
    size_t written = fwrite(str, 1, size, out);
    size -= written;
  }
  fclose(out);
}

int64_t SKIP_get_mtime(char* path) {
  sk_fs_trace_record(path, 0);
  struct stat st;
  if (stat(path, &st) < 0) {
    return 0;
  }
  return st.st_mtime;
}

int64_t SKIP_get_mtime_ns(char* path) {
  sk_fs_trace_record(path, 0);
  struct stat st;
  if (stat(path, &st) < 0 || !S_ISREG(st.st_mode)) {
    return 0;
  }
#ifdef __APPLE__
  return (int64_t)st.st_mtimespec.tv_sec * 1000000000LL +
         (int64_t)st.st_mtimespec.tv_nsec;
#else
  return (int64_t)st.st_mtim.tv_sec * 1000000000LL +
         (int64_t)st.st_mtim.tv_nsec;
#endif
}

bool SKIP_is_directory(char* path) {
  sk_fs_trace_record(path, 0);
  struct stat st;
  if (stat(path, &st) < 0) {
    return 0;
  }
  return st.st_mode & S_IFDIR;
}

// Must match legacy 5-field FileStat layout for stage0 bootstrap binaries.
typedef struct {
  int64_t mode;
  int64_t size;
  int64_t mtime;
  int64_t atime;
  int64_t ctime;
} sk_file_stat_t;

// Must match FileStat field layout: mode, size, mtime, atime, ctime, dev, ino.
typedef struct {
  int64_t mode;
  int64_t size;
  int64_t mtime;
  int64_t atime;
  int64_t ctime;
  int64_t dev;
  int64_t ino;
} sk_file_stat_ex_t;

static void fill_file_stat_ex(sk_file_stat_ex_t* result,
                              const struct stat* st) {
  result->mode = st->st_mode;
  result->size = st->st_size;
  result->mtime = st->st_mtime;
  result->atime = st->st_atime;
  result->ctime = st->st_ctime;
  result->dev = (int64_t)st->st_dev;
  result->ino = (int64_t)st->st_ino;
}

int64_t SKIP_file_stat(sk_file_stat_t* result, char* path) {
  sk_fs_trace_record(path, 0);
  struct stat st;
  int rc = stat(path, &st);
  if (rc < 0) {
    return rc;
  }
  result->mode = st.st_mode;
  result->size = st.st_size;
  result->mtime = st.st_mtime;
  result->atime = st.st_atime;
  result->ctime = st.st_ctime;
  return 0;
}

int64_t SKIP_file_stat_ex(sk_file_stat_ex_t* result, char* path) {
  sk_string_check_c_safe(path);
  sk_fs_trace_record(path, 0);
  struct stat st;
  int rc = stat(path, &st);
  if (rc < 0) {
    return rc;
  }
  fill_file_stat_ex(result, &st);
  return 0;
}

int64_t SKIP_file_lstat_ex(sk_file_stat_ex_t* result, char* path) {
  sk_string_check_c_safe(path);
  sk_fs_trace_record(path, 0);
  struct stat st;
  int rc = lstat(path, &st);
  if (rc < 0) {
    return rc;
  }
  fill_file_stat_ex(result, &st);
  return 0;
}

int64_t SKIP_file_fstat_ex(sk_file_stat_ex_t* result, int64_t fd) {
  if (fd < 0 || fd > INT_MAX) {
    return -1;
  }
  struct stat st;
  int rc = fstat((int)fd, &st);
  if (rc < 0) {
    return rc;
  }
  fill_file_stat_ex(result, &st);
  return 0;
}

int64_t SKIP_system(char* cmd) {
  sk_string_check_c_safe(cmd);
  sk_fs_trace_mark_overflow();
  int64_t res = system(cmd);
  return res;
}

int64_t SKIP_opendir(char* path) {
  sk_string_check_c_safe(path);

  DIR* res = opendir(path);
  if (res == NULL) {
    int saved_errno = errno;
    sk_fs_trace_record(path, 1);
    errno = saved_errno;
    perror("Error opening dir");
  } else {
    sk_fs_trace_record(path, 1);
  }

  return (int64_t)res;
}

int64_t SKIP_try_opendir(int64_t* handle_out, char* path) {
  sk_string_check_c_safe(path);

  DIR* res = opendir(path);
  if (res == NULL) {
    int saved_errno = errno;
    sk_fs_trace_record(path, 1);
    if (handle_out != NULL) {
      *handle_out = 0;
    }
    return (int64_t)(-saved_errno);
  }
  sk_fs_trace_record(path, 1);
  if (handle_out != NULL) {
    *handle_out = (int64_t)res;
  }
  return 0;
}

char* SKIP_readdir(int64_t dir_handle) {
  struct dirent* dp = readdir((DIR*)dir_handle);
  if (dp == NULL) {
    return sk_string_create("", 0);
  }
  size_t len = strlen(dp->d_name);
  return sk_string_create(dp->d_name, len);
}

void SKIP_closedir(int64_t dir_handle) {
  int rv = closedir((DIR*)dir_handle);

  if (rv != 0) {
    perror("closedir");
  }
}

char* SKIP_realpath(char* path) {
  sk_string_check_c_safe(path);

  char res[PATH_MAX];
  char* rv = realpath(path, res);
  if (rv == NULL) {
    // Failure is reported to the caller as None(), which keeps the original
    // path available for diagnostics (#1491).
    return sk_create_none_string_option();
  }

  return sk_create_string_option(sk_string_create(res, strlen(res)));
}

__attribute__((noreturn)) void SKIP_exit(uint64_t code) {
  exit(code);
}

char* SKIP_call_external_fun(int32_t, char*) {
  fprintf(stderr, "SKIP_call_external_fun not implemented in native mode");
  exit(2);
}

/*****************************************************************************/
/* Primitives used to output js objects directly, doesn't do anything
 * in native mode.
 */
/*****************************************************************************/

void SKIP_last_tick(uint32_t) {
  // Not implemented
}
void SKIP_switch_to(uint32_t) {
  // Not implemented
}
void SKIP_clear_field_names() {
  // Not implemented
}
void SKIP_push_field_name(char*) {
  // Not implemented
}
void SKIP_clear_object() {
  // Not implemented
}
void SKIP_push_object_field_null() {
  // Not implemented
}
void SKIP_push_object_field_int32(int32_t) {
  // Not implemented
}
void SKIP_push_object_field_int64(int64_t) {
  // Not implemented
}
void SKIP_push_object_field_float(double) {
  // Not implemented
}
void SKIP_push_object_field_string(char*) {
  // Not implemented
}
void SKIP_push_object_field_json(void*) {
  // Not implemented
}
void SKIP_push_object() {
  // Not implemented
}
void SKIP_js_delete_fun() {
  // Not implemented
}
}

#ifdef SKIP_LIBRARY
__attribute__((constructor)) static void lib_init() {
  argc = 1;
  char* argv0 = strdup("library");
  argv = (char**)malloc(2 * sizeof(char*));
  argv[0] = argv0;
  argv[1] = NULL;
  sk_init(argc, argv);
}
#else
int main(int pargc, char** pargv) {
  std::set_terminate(terminate);
  // TODO: Make memory initialization read state.db path from the environment
  // rather than command line arguments, and let the above constructor handle
  // it.
  sk_init(pargc, pargv);
  skip_main();
}
#endif  // SKIP_LIBRARY
