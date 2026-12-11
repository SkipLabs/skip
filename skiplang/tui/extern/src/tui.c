/**
 * Copyright (c) Mistral AI.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#elif defined(__linux__)
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#endif

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static int saved_tty_fd = -1;
static struct termios saved_termios;
static int tty_in_cbreak = 0;
static int saved_stdout_fd = -1;
static int alt_screen_active = 0;
static int atexit_registered = 0;

static int tcgetattr_retry(int fd, struct termios* out) {
  int rv;
  do {
    rv = tcgetattr(fd, out);
  } while (rv != 0 && errno == EINTR);
  return rv;
}

static int tcsetattr_retry(int fd, int action, const struct termios* t) {
  int rv;
  do {
    rv = tcsetattr(fd, action, t);
  } while (rv != 0 && errno == EINTR);
  return rv;
}

static int64_t write_all_raw(int fd, const char* buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = write(fd, buf + off, len - off);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return (int64_t)(-errno);
    }
    if (n == 0) {
      return (int64_t)(-EIO);
    }
    off += (size_t)n;
  }
  return 0;
}

static void skip_tui_restore_atexit(void) {
  if (alt_screen_active && saved_stdout_fd >= 0) {
    static const char kRestoreSeq[] = "\x1b[0m\x1b[?25h\x1b[?1049l";
    (void)write_all_raw(saved_stdout_fd, kRestoreSeq, sizeof(kRestoreSeq) - 1);
    alt_screen_active = 0;
    saved_stdout_fd = -1;
  }
  if (tty_in_cbreak && saved_tty_fd >= 0) {
    if (tcsetattr_retry(saved_tty_fd, TCSANOW, &saved_termios) == 0) {
      tty_in_cbreak = 0;
      saved_tty_fd = -1;
    }
  }
}

static void ensure_atexit_registered(void) {
  if (!atexit_registered) {
    atexit(skip_tui_restore_atexit);
    atexit_registered = 1;
  }
}

// Write all bytes to `fd`, retrying EINTR and partial writes.
int64_t SKIP_tui_write_all(int64_t fd, const char* buf, int64_t len) {
  if (fd < 0 || fd > INT_MAX) {
    return (int64_t)(-EBADF);
  }
  if (len <= 0) {
    return 0;
  }
  return write_all_raw((int)fd, buf, (size_t)len);
}

// Record whether alternate-screen mode is active on `fd` so atexit can restore
// cursor visibility and exit the alternate screen on abrupt exit.
void SKIP_tui_set_alt_screen(int64_t fd, int64_t active) {
  if (active != 0 && fd >= 0 && fd <= INT_MAX) {
    saved_stdout_fd = (int)fd;
    alt_screen_active = 1;
    ensure_atexit_registered();
  } else {
    alt_screen_active = 0;
    saved_stdout_fd = -1;
  }
}

// Query terminal dimensions via TIOCGWINSZ.
// Returns ((int64_t)rows << 32) | (int64_t)cols on success, or 0 if not a TTY.
int64_t SKIP_tui_winsize(int64_t fd) {
  if (fd < 0 || fd > INT_MAX) {
    return 0;
  }
  struct winsize ws;
  int rv;
  do {
    rv = ioctl((int)fd, TIOCGWINSZ, &ws);
  } while (rv != 0 && errno == EINTR);
  if (rv != 0) {
    return 0;
  }
  if (ws.ws_col == 0 || ws.ws_row == 0) {
    return 0;
  }
  return (((int64_t)ws.ws_row) << 32) | (int64_t)ws.ws_col;
}

// Put `fd` into cbreak/no-echo mode (ICANON, ECHO, IEXTEN, IXON disabled; ISIG
// preserved so Ctrl-C still delivers SIGINT cleanly). Saves original termios
// and installs an atexit safety net.
int64_t SKIP_tui_enter_cbreak(int64_t fd) {
  if (fd < 0 || fd > INT_MAX) {
    return (int64_t)(-EBADF);
  }
  struct termios orig;
  if (tcgetattr_retry((int)fd, &orig) != 0) {
    return (int64_t)(-errno);
  }
  struct termios cbreak = orig;
  cbreak.c_iflag &= ~(tcflag_t)(IXON);
  cbreak.c_lflag &= ~(tcflag_t)(ICANON | ECHO | IEXTEN);
  cbreak.c_cc[VMIN] = 1;
  cbreak.c_cc[VTIME] = 0;
  if (tcsetattr_retry((int)fd, TCSANOW, &cbreak) != 0) {
    return (int64_t)(-errno);
  }
  if (!tty_in_cbreak) {
    saved_termios = orig;
    saved_tty_fd = (int)fd;
    tty_in_cbreak = 1;
    ensure_atexit_registered();
  }
  return 0;
}

int64_t SKIP_tui_leave_cbreak(int64_t fd) {
  if (!tty_in_cbreak || saved_tty_fd < 0) {
    return 0;
  }
  if (fd >= 0 && (int)fd != saved_tty_fd) {
    return 0;
  }
  int rv = tcsetattr_retry(saved_tty_fd, TCSANOW, &saved_termios);
  if (rv != 0) {
    return (int64_t)(-errno);
  }
  tty_in_cbreak = 0;
  saved_tty_fd = -1;
  return 0;
}

// Temporarily enable or disable canonical input + echo (e.g. for inline line
// prompts inside an active TUI session).
int64_t SKIP_tui_set_canonical_echo(int64_t fd, int64_t enabled) {
  if (fd < 0 || fd > INT_MAX) {
    return (int64_t)(-EBADF);
  }
  struct termios t;
  if (tcgetattr_retry((int)fd, &t) != 0) {
    return (int64_t)(-errno);
  }
  if (enabled != 0) {
    t.c_lflag |= (tcflag_t)(ICANON | ECHO);
  } else {
    t.c_iflag &= ~(tcflag_t)(IXON);
    t.c_lflag &= ~(tcflag_t)(ICANON | ECHO | IEXTEN);
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
  }
  if (tcsetattr_retry((int)fd, TCSANOW, &t) != 0) {
    return (int64_t)(-errno);
  }
  return 0;
}

// Locale-independent Unicode terminal column width (0, 1, or 2).
// Avoids wcwidth()'s C-locale pitfall where non-ASCII characters return -1.
static int is_combining_or_zero_width(uint32_t cp) {
  return (cp == 0) || (cp >= 0x0300 && cp <= 0x036F) ||
         (cp >= 0x1AB0 && cp <= 0x1AFF) || (cp >= 0x1DC0 && cp <= 0x1DFF) ||
         (cp >= 0x200B && cp <= 0x200F) || (cp >= 0x202A && cp <= 0x202E) ||
         (cp >= 0x2060 && cp <= 0x206F) || (cp >= 0x20D0 && cp <= 0x20FF) ||
         (cp >= 0xFE00 && cp <= 0xFE0F) || (cp >= 0xFE20 && cp <= 0xFE2F) ||
         (cp == 0xFEFF) || (cp >= 0xE0100 && cp <= 0xE01EF);
}

static int is_wide_codepoint(uint32_t cp) {
  return (cp >= 0x1100 && cp <= 0x115F) || (cp == 0x2329 || cp == 0x232A) ||
         (cp >= 0x2E80 && cp <= 0x303E) || (cp >= 0x3040 && cp <= 0xA4CF) ||
         (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
         (cp >= 0xFE10 && cp <= 0xFE19) || (cp >= 0xFE30 && cp <= 0xFE6F) ||
         (cp >= 0xFF00 && cp <= 0xFF60) || (cp >= 0xFFE0 && cp <= 0xFFE6) ||
         (cp >= 0x1F300 && cp <= 0x1F9FF) || (cp >= 0x1FA00 && cp <= 0x1FAFF) ||
         (cp >= 0x20000 && cp <= 0x2FFFD) || (cp >= 0x30000 && cp <= 0x3FFFD);
}

int64_t SKIP_tui_char_width(int64_t codepoint) {
  if (codepoint < 0) {
    return 0;
  }
  uint32_t cp = (uint32_t)codepoint;
  if (cp >= 0x20 && cp <= 0x7E) {
    return 1;
  }
  if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) {
    return 0;
  }
  if (is_combining_or_zero_width(cp)) {
    return 0;
  }
  if (is_wide_codepoint(cp)) {
    return 2;
  }
  return 1;
}
