#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#if defined(__APPLE__)
#include <AvailabilityMacros.h>
#endif
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "runtime.h"

// Capture pipes must not leak into unrelated concurrent subprocesses. Linux
// creates these descriptors atomically; the portable path synchronizes its
// pipe/fcntl window with this runtime's spawn calls. The override lets native
// tests exercise the portable implementation on Linux too.
#if defined(__linux__) && !defined(SKIP_POSIX_PIPE_FALLBACK)
#define SKIP_ATOMIC_CAPTURE_PIPE 1
#else
#define SKIP_ATOMIC_CAPTURE_PIPE 0
#include <pthread.h>
static pthread_mutex_t capture_pipe_mutex = PTHREAD_MUTEX_INITIALIZER;

static void capture_pipe_lock(void) {
  int error = pthread_mutex_lock(&capture_pipe_mutex);
  if (error) {
    fprintf(stderr, "capture pipe lock: %s\n", strerror(error));
    exit(EXIT_FAILURE);
  }
}

static void capture_pipe_unlock(void) {
  int error = pthread_mutex_unlock(&capture_pipe_mutex);
  if (error) {
    fprintf(stderr, "capture pipe unlock: %s\n", strerror(error));
    exit(EXIT_FAILURE);
  }
}
#endif

int64_t SKIP_posix_open(char* path, int64_t oflag, int64_t mode) {
  sk_string_check_c_safe(path);
  int fd = open(path, oflag, mode);

  if (fd == -1) {
    perror("open");
    fprintf(stderr, "Could not open file: %s\n", path);
    exit(EXIT_FAILURE);
  }

  return (int64_t)fd;
}

int64_t SKIP_posix_try_open(char* path, int64_t oflag, int64_t mode) {
  sk_string_check_c_safe(path);
  int fd = open(path, (int)oflag, (mode_t)mode);
  if (fd == -1) {
    return (int64_t)(-errno);
  }
  return (int64_t)fd;
}

int64_t SKIP_posix_mkdir(char* path, int64_t mode) {
  sk_string_check_c_safe(path);
  if (mkdir(path, (mode_t)mode) != 0) {
    return (int64_t)(-errno);
  }
  return 0;
}

int64_t SKIP_posix_rename(char* oldpath, char* newpath) {
  sk_string_check_c_safe(oldpath);
  sk_string_check_c_safe(newpath);
  if (rename(oldpath, newpath) != 0) {
    return (int64_t)(-errno);
  }
  return 0;
}

int64_t SKIP_posix_unlink(char* path) {
  sk_string_check_c_safe(path);
  if (unlink(path) != 0) {
    return (int64_t)(-errno);
  }
  return 0;
}

int64_t SKIP_posix_rmdir(char* path) {
  sk_string_check_c_safe(path);
  if (rmdir(path) != 0) {
    return (int64_t)(-errno);
  }
  return 0;
}

char* sk_create_string_option(char* str);
char* sk_create_none_string_option(void);

char* SKIP_posix_mkdtemp_with_err(char* template, int64_t* err_out) {
  sk_string_check_c_safe(template);
  size_t len = SKIP_String_byteSize(template);
  if (len < 6 || memcmp(template + len - 6, "XXXXXX", 6) != 0) {
    if (err_out != NULL) {
      *err_out = EINVAL;
    }
    return sk_create_none_string_option();
  }
  char* copy = (char*)malloc(len + 1);
  if (copy == NULL) {
    if (err_out != NULL) {
      *err_out = ENOMEM;
    }
    return sk_create_none_string_option();
  }
  memcpy(copy, template, len);
  copy[len] = '\0';
  char* res = mkdtemp(copy);
  if (res == NULL) {
    int err = errno;
    free(copy);
    if (err_out != NULL) {
      *err_out = err;
    }
    return sk_create_none_string_option();
  }
  if (err_out != NULL) {
    *err_out = 0;
  }
  char* sk_str = sk_string_create(res, strlen(res));
  free(copy);
  return sk_create_string_option(sk_str);
}

char* SKIP_posix_mkdtemp(char* template) {
  return SKIP_posix_mkdtemp_with_err(template, NULL);
}

int64_t SKIP_posix_open_flags(int64_t read, int64_t write, int64_t append,
                              int64_t truncate, int64_t create,
                              int64_t create_new) {
  int res = 0;
  if (read && write) {
    res = O_RDWR;
  } else if (read) {
    res = O_RDONLY;
  } else if (write) {
    res = O_WRONLY;
  } else {
    return -1;
  }

  if (append) {
    res |= O_APPEND;
  }
  if (truncate) {
    res |= O_TRUNC;
  }
  if (create) {
    res |= O_CREAT;
  }
  if (create_new) {
    res |= O_EXCL;
  }

  return (int64_t)res;
}

void SKIP_posix_close(int64_t fd) {
  int rv = close((int)fd);
  if (rv != 0) {
    perror("close");
    exit(EXIT_FAILURE);
  }
}

int64_t SKIP_posix_write(int64_t fd, char* buf, int64_t len) {
  int rv = write((int)fd, buf, (size_t)len);
  if (rv == -1) {
    return (int64_t)(-errno);
  }
  return (int64_t)rv;
}

int64_t SKIP_posix_read(int64_t fd, char* buf, int64_t len) {
  ssize_t rv = read((int)fd, buf, (size_t)len);
  if (rv == -1) {
    return (int64_t)(-errno);
  }
  return (int64_t)rv;
}

int64_t SKIP_posix_lseek(int64_t fd, int64_t offset, int64_t whence) {
  int rv = lseek((int)fd, (int)offset, (int)whence);
  if (rv == -1) {
    perror("lseek");
    exit(EXIT_FAILURE);
  }
  return rv;
}

char* sk_create_posix_pipe(int64_t output_fd, int64_t input_fd);

char* SKIP_posix_pipe() {
  int fds[] = {-1, -1};
  if (pipe(fds) == -1) {
    perror("pipe");
    exit(EXIT_FAILURE);
  }
  return sk_create_posix_pipe((int64_t)fds[0], (int64_t)fds[1]);
}

// Popen uses this private entry point. Preserve the public Posix.pipe behavior
// for callers that deliberately pass inheritable descriptors to subprocesses.
char* SKIP_posix_pipe_cloexec() {
  int fds[] = {-1, -1};
#if SKIP_ATOMIC_CAPTURE_PIPE
  if (pipe2(fds, O_CLOEXEC) == -1) {
    perror("pipe2");
    exit(EXIT_FAILURE);
  }
#else
  capture_pipe_lock();
  if (pipe(fds) == -1) {
    perror("pipe");
    exit(EXIT_FAILURE);
  }
  for (int i = 0; i < 2; ++i) {
    int flags = fcntl(fds[i], F_GETFD);
    if (flags == -1 || fcntl(fds[i], F_SETFD, flags | FD_CLOEXEC) == -1) {
      perror("capture pipe close-on-exec");
      exit(EXIT_FAILURE);
    }
  }
  capture_pipe_unlock();
#endif
  return sk_create_posix_pipe((int64_t)fds[0], (int64_t)fds[1]);
}

int64_t SKIP_posix_dup(int64_t fd) {
  int rv = -1;
  while ((rv = dup((int)fd)) == -1) {
    if (errno == EINTR) continue;
    perror("dup");
    exit(EXIT_FAILURE);
  }

  return (int64_t)rv;
}

void SKIP_posix_dup2(int64_t oldfd, int64_t newfd) {
  while (dup2((int)oldfd, (int)newfd) == -1) {
    if (errno == EINTR) continue;
    perror("dup2");
    exit(EXIT_FAILURE);
  }
}

int64_t SKIP_posix_getpid(void) {
  return (int64_t)getpid();
}

void SKIP_posix_kill(int64_t pid, int64_t sig) {
  int rv = kill((int)pid, (int)sig);
  if (rv != 0) {
    perror("kill");
    exit(EXIT_FAILURE);
  }
}

int64_t SKIP_posix_try_kill(int64_t pid, int64_t sig) {
  if ((int64_t)(pid_t)pid != pid) {
    return (int64_t)(-ESRCH);
  }
  if ((int64_t)(int)sig != sig) {
    return (int64_t)(-EINVAL);
  }
  int rv = kill((pid_t)pid, (int)sig);
  if (rv != 0) {
    return (int64_t)(-errno);
  }
  return 0;
}

int64_t SKIP_posix_process_exists(int64_t pid) {
  if (pid <= 0 || (int64_t)(pid_t)pid != pid) {
    return 0;
  }
  if (kill((pid_t)pid, 0) == 0) {
    return 1;
  }
  return (errno == EPERM) ? 1 : 0;
}

// Map Posix.Signal.code() (BSD-style portable numbering in Posix.sk) to the
// host OS signal number from <signal.h>. Returns -1 when a signal does not
// exist on this OS (e.g. SIGEMT/SIGINFO on Linux).
int64_t SKIP_posix_signal_os_code(int64_t portable_code) {
  switch (portable_code) {
    case 1:
      return SIGHUP;
    case 2:
      return SIGINT;
    case 3:
      return SIGQUIT;
    case 4:
      return SIGILL;
    case 5:
      return SIGTRAP;
    case 6:
      return SIGABRT;
    case 7:
#ifdef SIGEMT
      return SIGEMT;
#else
      return -1;
#endif
    case 8:
      return SIGFPE;
    case 9:
      return SIGKILL;
    case 10:
      return SIGBUS;
    case 11:
      return SIGSEGV;
    case 12:
      return SIGSYS;
    case 13:
      return SIGPIPE;
    case 14:
      return SIGALRM;
    case 15:
      return SIGTERM;
    case 16:
      return SIGURG;
    case 17:
      return SIGSTOP;
    case 18:
      return SIGTSTP;
    case 19:
      return SIGCONT;
    case 20:
      return SIGCHLD;
    case 21:
      return SIGTTIN;
    case 22:
      return SIGTTOU;
    case 23:
      return SIGIO;
    case 24:
      return SIGXCPU;
    case 25:
      return SIGXFSZ;
    case 26:
      return SIGVTALRM;
    case 27:
      return SIGPROF;
    case 28:
      return SIGWINCH;
    case 29:
#ifdef SIGINFO
      return SIGINFO;
#else
      return -1;
#endif
    case 30:
      return SIGUSR1;
    case 31:
      return SIGUSR2;
    default:
      return -1;
  }
}

#define SKIP_MAX_SIGNAL_SLOTS 64
static volatile sig_atomic_t skip_signal_flags[SKIP_MAX_SIGNAL_SLOTS];

static void skip_signal_flag_handler(int sig) {
  if (sig > 0 && sig < SKIP_MAX_SIGNAL_SLOTS) {
    __atomic_store_n(&skip_signal_flags[sig], 1, __ATOMIC_RELEASE);
  }
}

int64_t SKIP_posix_signal_watch(int64_t os_sig) {
  if (os_sig <= 0 || os_sig >= SKIP_MAX_SIGNAL_SLOTS) {
    return (int64_t)(-EINVAL);
  }
  __atomic_store_n(&skip_signal_flags[os_sig], 0, __ATOMIC_RELAXED);
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = skip_signal_flag_handler;
  sigemptyset(&sa.sa_mask);
  // SA_RESTART keeps blocking syscalls (read/write/waitpid) resilient while
  // poll(2) still returns EINTR promptly on both Linux and macOS.
  sa.sa_flags = SA_RESTART;
  if (sigaction((int)os_sig, &sa, NULL) != 0) {
    return (int64_t)(-errno);
  }
  return 0;
}

int64_t SKIP_posix_signal_unwatch(int64_t os_sig) {
  if (os_sig <= 0 || os_sig >= SKIP_MAX_SIGNAL_SLOTS) {
    return (int64_t)(-EINVAL);
  }
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = SIG_DFL;
  sigemptyset(&sa.sa_mask);
  if (sigaction((int)os_sig, &sa, NULL) != 0) {
    return (int64_t)(-errno);
  }
  __atomic_store_n(&skip_signal_flags[os_sig], 0, __ATOMIC_RELEASE);
  return 0;
}

int64_t SKIP_posix_signal_ignore(int64_t os_sig) {
  if (os_sig <= 0 || os_sig >= SKIP_MAX_SIGNAL_SLOTS) {
    return (int64_t)(-EINVAL);
  }
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = SIG_IGN;
  sigemptyset(&sa.sa_mask);
  if (sigaction((int)os_sig, &sa, NULL) != 0) {
    return (int64_t)(-errno);
  }
  __atomic_store_n(&skip_signal_flags[os_sig], 0, __ATOMIC_RELEASE);
  return 0;
}

int64_t SKIP_posix_signal_take(int64_t os_sig) {
  if (os_sig <= 0 || os_sig >= SKIP_MAX_SIGNAL_SLOTS) {
    return 0;
  }
  return __atomic_exchange_n(&skip_signal_flags[os_sig], 0, __ATOMIC_ACQ_REL) !=
                 0
             ? 1
             : 0;
}

int64_t SKIP_posix_signal_peek(int64_t os_sig) {
  if (os_sig <= 0 || os_sig >= SKIP_MAX_SIGNAL_SLOTS) {
    return 0;
  }
  return __atomic_load_n(&skip_signal_flags[os_sig], __ATOMIC_ACQUIRE) != 0 ? 1
                                                                            : 0;
}

int64_t SKIP_posix_waitpid(int64_t pid, bool nohang) {
  int stat_loc;
  int opts = 0;
  if (nohang) {
    opts |= WNOHANG;
  }
  int rv;
  do {
    rv = waitpid((int)pid, &stat_loc, opts);
  } while (rv == -1 && errno == EINTR);
  if (rv == -1) {
    perror("waitpid");
    exit(EXIT_FAILURE);
  }
  if (nohang && rv == 0) {
    return (int64_t)(-1);
  }
  return (int64_t)stat_loc;
}

bool SKIP_posix_wifexited(int64_t stat_loc) {
  return WIFEXITED(stat_loc) != 0;
}

bool SKIP_posix_wifsignaled(int64_t stat_loc) {
  return WIFSIGNALED(stat_loc) != 0;
}

bool SKIP_posix_wifstopped(int64_t stat_loc) {
  return WIFSTOPPED(stat_loc) != 0;
}

int64_t SKIP_posix_wexitstatus(int64_t stat_loc) {
  return (int64_t)WEXITSTATUS(stat_loc);
}

int64_t SKIP_posix_wtermsig(int64_t stat_loc) {
  return (int64_t)WTERMSIG(stat_loc);
}

int64_t SKIP_posix_wstopsig(int64_t stat_loc) {
  return (int64_t)WSTOPSIG(stat_loc);
}

int64_t SKIP_posix_poll(char* pollfds) {
  unsigned int nfds = skip_array_len(pollfds);

  for (;;) {
    int rv = poll((struct pollfd*)pollfds, nfds, -1);
    if (rv == -1) {
      if (errno == EINTR) {
        continue;
      } else {
        perror("poll");
        exit(EXIT_FAILURE);
      }
    }
    return (int64_t)rv;
  }
}

int64_t SKIP_posix_poll_timeout(char* pollfds, int64_t timeout_ms) {
  unsigned int nfds = skip_array_len(pollfds);
  struct pollfd* fds = (struct pollfd*)pollfds;
  int timeout = -1;
  if (timeout_ms >= 0) {
    timeout = (timeout_ms > (int64_t)INT_MAX) ? INT_MAX : (int)timeout_ms;
  }

  for (;;) {
    int rv = poll(fds, nfds, timeout);
    if (rv == -1) {
      if (errno == EINTR) {
        // Finite polls return 0 immediately on EINTR so event loops can inspect
        // signal flags (e.g. SIGWINCH / SIGINT); infinite polls retry like
        // SKIP_posix_poll. Clear revents so reused arrays never retain stale
        // readiness bits from an earlier call.
        if (timeout >= 0) {
          for (unsigned int i = 0; i < nfds; i++) {
            fds[i].revents = 0;
          }
          return 0;
        }
        continue;
      }
      perror("poll");
      exit(EXIT_FAILURE);
    }
    return (int64_t)rv;
  }
}

void* SKIP_posix_spawn_file_actions_init(void* cls) {
  (void)cls;
  posix_spawn_file_actions_t* file_actionsp =
      malloc(sizeof(posix_spawn_file_actions_t));
  if (file_actionsp == NULL) {
    perror("malloc");
    exit(EXIT_FAILURE);
  }
  int rv = posix_spawn_file_actions_init(file_actionsp);
  if (rv != 0) {
    errno = rv;
    perror("posix_spawn_file_actions_init");
    exit(EXIT_FAILURE);
  }

  return file_actionsp;
}

void SKIP_posix_spawn_file_actions_adddup2(void* file_actionsp, int64_t oldfd,
                                           int64_t newfd) {
  int rv = (int)posix_spawn_file_actions_adddup2(
      (posix_spawn_file_actions_t*)file_actionsp, (int)oldfd, (int)newfd);
  if (rv != 0) {
    errno = rv;
    perror("posix_spawn_file_actions_adddup2");
    exit(EXIT_FAILURE);
  }
}

void SKIP_posix_spawn_file_actions_addclose(void* file_actionsp, int64_t fd) {
  int rv = (int)posix_spawn_file_actions_addclose(
      (posix_spawn_file_actions_t*)file_actionsp, (int)fd);
  if (rv != 0) {
    errno = rv;
    perror("posix_spawn_file_actions_addclose");
    exit(EXIT_FAILURE);
  }
}

int64_t SKIP_posix_dup_min_cloexec(int64_t fd, int64_t min_fd) {
  if (fd < 0 || fd > INT_MAX) {
    return (int64_t)(-EBADF);
  }
  if (min_fd < 0 || min_fd > INT_MAX) {
    return (int64_t)(-EINVAL);
  }
  int dup_fd = fcntl((int)fd, F_DUPFD_CLOEXEC, (int)min_fd);
  if (dup_fd == -1) {
    return (int64_t)(-errno);
  }
  return (int64_t)dup_fd;
}

int64_t SKIP_posix_spawn_file_actions_addopen(void* file_actionsp,
                                              int64_t fildes, char* path,
                                              int64_t oflag, int64_t mode) {
  sk_string_check_c_safe(path);
  if (fildes < 0 || fildes > INT_MAX) {
    return (int64_t)(-EBADF);
  }
  int rv = (int)posix_spawn_file_actions_addopen(
      (posix_spawn_file_actions_t*)file_actionsp, (int)fildes, path, (int)oflag,
      (mode_t)mode);
  if (rv != 0) {
    return (int64_t)(-rv);
  }
  return 0;
}

int64_t SKIP_posix_spawn_file_actions_addchdir(void* file_actionsp,
                                               char* path) {
  sk_string_check_c_safe(path);
#if defined(__APPLE__) && defined(__MAC_26_0) && \
    defined(__MAC_OS_X_VERSION_MIN_REQUIRED) &&  \
    __MAC_OS_X_VERSION_MIN_REQUIRED >= 260000
  return (int64_t)posix_spawn_file_actions_addchdir(
      (posix_spawn_file_actions_t*)file_actionsp, path);
#elif defined(__APPLE__) || \
    (defined(__GLIBC__) &&  \
     (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 29)))
  return (int64_t)posix_spawn_file_actions_addchdir_np(
      (posix_spawn_file_actions_t*)file_actionsp, path);
#else
  (void)file_actionsp;
  (void)path;
  return (int64_t)ENOSYS;
#endif
}

void SKIP_posix_spawn_file_actions_destroy(void* file_actionsp) {
  int rv = (int)posix_spawn_file_actions_destroy(
      (posix_spawn_file_actions_t*)file_actionsp);
  if (rv != 0) {
    errno = rv;
    perror("posix_spawn_file_actions_destroy");
    exit(EXIT_FAILURE);
  }

  free(file_actionsp);
}

// create a NULL-terminated array of pointers to C strings from Array<String>
char** create_argv(char* skargv) {
  size_t sz = skip_array_len(skargv);
  char** argv = (char**)malloc(sizeof(char*) * (sz + 1));
  if (argv == NULL) {
    perror("malloc");
    exit(EXIT_FAILURE);
  }
  for (size_t i = 0; i < sz; ++i) {
    char* arg = ((char**)skargv)[i];
    sk_string_check_c_safe(arg);
    argv[i] = arg;
  }
  argv[sz] = NULL;
  return argv;
}

int64_t SKIP_posix_spawnp_ex(char* skargv, char* skenvp, char* file_actionsp,
                             int64_t detach) {
  if (skip_array_len(skargv) == 0) {
    return (int64_t)(-EINVAL);
  }
  char** argv = create_argv(skargv);
  char** envp = create_argv(skenvp);

  posix_spawnattr_t attr;
  posix_spawnattr_t* attrp = NULL;
  if (detach != 0) {
    int init_rv = posix_spawnattr_init(&attr);
    if (init_rv != 0) {
      free(argv);
      free(envp);
      return (int64_t)(-init_rv);
    }
    short flags = 0;
#ifdef POSIX_SPAWN_SETSID
    flags |= POSIX_SPAWN_SETSID;
#else
    flags |= POSIX_SPAWN_SETPGROUP;
    posix_spawnattr_setpgroup(&attr, 0);
#endif
    int flag_rv = posix_spawnattr_setflags(&attr, flags);
    if (flag_rv != 0) {
      posix_spawnattr_destroy(&attr);
      free(argv);
      free(envp);
      return (int64_t)(-flag_rv);
    }
    attrp = &attr;
  }

  pid_t pid = -1;

#if !SKIP_ATOMIC_CAPTURE_PIPE
  capture_pipe_lock();
#endif
  int rv =
      posix_spawnp(&pid, argv[0], (posix_spawn_file_actions_t*)file_actionsp,
                   attrp, argv, envp);
#if !SKIP_ATOMIC_CAPTURE_PIPE
  capture_pipe_unlock();
#endif
  if (attrp != NULL) {
    posix_spawnattr_destroy(attrp);
  }
  free(argv);
  free(envp);

  if (rv != 0) {
    return (int64_t)(-rv);
  }

  return (int64_t)pid;
}

int64_t SKIP_posix_spawnp(char* skargv, char* skenvp, char* file_actionsp) {
  return SKIP_posix_spawnp_ex(skargv, skenvp, file_actionsp, 0);
}

void SKIP_posix_execvp(char* skargv) {
  char** argv = create_argv(skargv);
  if (argv[0] == NULL) {
    free(argv);
    errno = EINVAL;
    perror("execvp");
    exit(EXIT_FAILURE);
  }

  // TODO: Optional envp with execvpe.
  execvp(argv[0], argv);

  free(argv);
  perror("execvp");
  exit(EXIT_FAILURE);
}

int64_t SKIP_posix_isatty(int64_t fd) {
  int rv = isatty((int)fd);
  if (rv == 0 && errno != ENOTTY) {
    return 0; /* treat this call as best effort and assume not a tty */
  }
  return (char)rv;
}

int64_t SKIP_posix_mkstemp(char* template) {
  sk_string_check_c_safe(template);
  size_t memsize = SKIP_String_byteSize(template) + 1;
  char* copy = (char*)malloc(memsize);
  if (copy == NULL) {
    perror("malloc");
    exit(1);
  }
  memcpy(copy, template, memsize);

  int rv = mkstemp(copy);
  if (rv == -1) {
    perror("mkstemp");
    exit(EXIT_FAILURE);
  }

  free(copy);
  return rv;
}

int64_t SKIP_posix_file_lock_acquire(char* path, int64_t blocking) {
  sk_string_check_c_safe(path);
  int fd = open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
  if (fd < 0) {
    return (int64_t)(-errno);
  }
  int op = blocking ? LOCK_EX : (LOCK_EX | LOCK_NB);
  int rv;
  while ((rv = flock(fd, op)) != 0 && errno == EINTR) {
  }
  if (rv != 0) {
    int err = errno;
    close(fd);
    return (int64_t)(-err);
  }
  return (int64_t)fd;
}

void SKIP_posix_file_lock_release(int64_t fd) {
  if (fd < 0) {
    return;
  }
  while (flock((int)fd, LOCK_UN) != 0 && errno == EINTR) {
  }
  close((int)fd);
}
