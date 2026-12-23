/* tty.c -- styling, width, column arithmetic, raw mode, the keyboard. */
#define _GNU_SOURCE
#include <errno.h>
#include <langinfo.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

#include "tty.h"
#include "util.h"

static int g_cbreak;
static struct termios g_tio;

int g_tty = 0;   /* stderr is a terminal */
int g_color = 0; /* ...and colour is wanted */
int g_ui = 0;  /* stdin+stdout+stderr are all terminals: draw the bar */
/* Thinking gets a register nothing else uses: grey italic, indented. Dim on
   its own would collide with the harness's own meta lines (footer, timings). */

/* Terminal width in columns; the footer and the thinking block both wrap
   against it. 80/100 are only fallbacks for a pipe. */
int term_width(void) {
  int width = g_tty ? 80 : 100;
  struct winsize ws;
  /* accept anything down to a usable 20 columns: the footer clips against
     this and a wrong (too-wide) value makes it wrap into the status bar */
  if (ioctl(2, TIOCGWINSZ, &ws) == 0 && ws.ws_col >= 20) width = (int)ws.ws_col;
  return width;
}

/* Terminal height in rows; 24 only when there is no tty to ask. */
int term_rows(void) {
  int rows = g_tty ? 24 : 24;
  struct winsize ws;
  if (ioctl(2, TIOCGWINSZ, &ws) == 0 && ws.ws_row >= 5) rows = (int)ws.ws_row;
  return rows;
}

int utf8_locale(void) {
  static int cached = -1;
  if (cached < 0) {
    const char *cs = nl_langinfo(CODESET);
    cached = cs && (!strcmp(cs, "UTF-8") || !strcasecmp(cs, "utf8"));
  }
  return cached;
}

/* The glyph at s[0..n) (n >= 1): its byte length -- a lead byte and the
   continuation bytes after it -- and, in *cols, the screen columns it takes.
   Under a UTF-8 locale that is wcwidth: 2 for CJK and emoji, 0 for a
   combining mark, and 1 for anything it cannot place, so a stray byte still
   advances. Outside UTF-8 wcwidth knows no non-ASCII, so every glyph is 1. */
size_t glyph_len(const char *s, size_t n, int *cols) {
  size_t len = 1;
  while (len < n && ((unsigned char)s[len] & 0xC0) == 0x80) len++;
  *cols = 1;
  if (len > 1 && utf8_locale()) {
    wchar_t wc;
    mbstate_t st = {0};
    if (mbrtowc(&wc, s, len, &st) == len) {
      int w = wcwidth(wc);
      if (w >= 0) *cols = w;
    }
  }
  return len;
}

/* Screen columns in s[0..n); escape sequences (colour) cost none. */
size_t disp_cols(const char *s, size_t n) {
  size_t cols = 0;
  int state = 0;
  for (size_t i = 0; i < n;) {
    if (ansi_skip(&state, (unsigned char)s[i])) { i++; continue; }
    int w;
    i += glyph_len(s + i, n - i, &w);
    cols += (size_t)w;
  }
  return cols;
}

volatile sig_atomic_t g_cancel;
static volatile sig_atomic_t g_winch;

/* A resize does not redraw anything by itself: the default SIGWINCH action is
   ignore, so the pinned footer would stay at its old rows (stranding dead rows
   below it) until the next Enter. Catch it and let the UI redraw on the next
   read. Installed only when the bar is pinned (g_ui), so a piped run is
   untouched. */
static void on_sigwinch(int sig) {
  (void)sig;
  g_winch = 1;
}

/* 1 if a SIGWINCH arrived since the last call, and clears it. */
int tty_winch(void) {
  if (!g_winch) return 0;
  g_winch = 0;
  return 1;
}

void tty_restore(void) {
  if (!g_cbreak) return;
  tcsetattr(0, TCSAFLUSH, &g_tio);
  g_cbreak = 0;
}

static void on_sigint(int sig) {
  (void)sig;
  g_cancel = 1;
}

/* Non-canonical, no echo: a lone ESC reaches us without a newline. The
   SIGINT handler goes in either way, so ^C stops the turn instead of the
   process when stdin is a pipe. */
void tty_cbreak(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_sigint; /* sa_flags stays 0: read() returns EINTR */
  sigaction(SIGINT, &sa, NULL);
  if (g_ui) {
    struct sigaction sw;
    memset(&sw, 0, sizeof sw);
    sw.sa_handler = on_sigwinch;
    sigaction(SIGWINCH, &sw, NULL);
  }

  /* The keyboard is chat's for the whole session: the prompt editor and the
     turn both read raw keys, so ESC and ^C reach chat and a wedged command is
     cancellable. tty_cooked() hands the terminal back between reads. */
  if (g_cbreak || !isatty(0)) return;
  if (tcgetattr(0, &g_tio) < 0) return;
  struct termios t = g_tio;
  t.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
  t.c_cc[VMIN] = 1;
  t.c_cc[VTIME] = 0;
  if (tcsetattr(0, TCSAFLUSH, &t) == 0) g_cbreak = 1;
}

int tty_raw(void) { return g_cbreak; }

void tty_cooked(void) {
  tty_restore();
  signal(SIGINT, SIG_DFL);
}

/* Read one byte, waiting up to timeout_ms (-1 blocks). Returns 1 on a byte,
   0 on timeout, -1 on EOF/error, -2 on EINTR. */
static int read_byte(int timeout_ms, unsigned char *c) {
  struct pollfd p = {0, POLLIN, 0};
  int pr = poll(&p, 1, timeout_ms);
  if (pr < 0) return errno == EINTR ? -2 : -1;
  if (pr == 0) return 0;
  ssize_t n = read(0, c, 1);
  if (n == 1) return 1;
  if (n < 0 && errno == EINTR) return -2;
  return -1;
}

/* The wheel is buttons 64/65 in both mouse encodings; the low two bits name
   the button and 4/8/16 are the shift/alt/ctrl modifiers we ignore. */
static tty_key wheel_key(int btn) {
  if (!(btn & 0x40)) return TTY_KEY_OTHER; /* not the wheel bit */
  switch (btn & 0x03) {
    case 0: return TTY_KEY_WHEEL_UP;
    case 1: return TTY_KEY_WHEEL_DOWN;
    default: return TTY_KEY_OTHER; /* wheel left/right: not scrolling */
  }
}

/* `ESC [ < btn ; col ; row M|m`: an SGR 1006 mouse report. Only the wheel is a
   key; clicks and drags are dropped so they never reach the prompt. */
static int sgr_mouse(const unsigned char *s, size_t n, tty_key *out) {
  if (n < 7 || (s[n - 1] != 'm' && s[n - 1] != 'M')) return 0;
  size_t i = 3; /* after ESC [ < */
  int v[3] = {0, 0, 0};
  for (int k = 0; k < 3; k++) {
    size_t digits = 0;
    while (i < n - 1 && s[i] >= '0' && s[i] <= '9') {
      /* Clamp: an absurd coordinate in a hostile report must not overflow. */
      if (v[k] < 100000) v[k] = v[k] * 10 + (s[i] - '0');
      i++;
      digits++;
    }
    if (!digits) return 0;
    if (k < 2) {
      if (i >= n - 1 || s[i] != ';') return 0;
      i++;
    }
  }
  if (i != n - 1) return 0; /* exactly three fields, no trailing junk */
  *out = wheel_key(v[0]);
  return 1;
}

/* `ESC [ M btn col row`: the X10 encoding, where each field is one byte
   biased by 32. The three bytes are part of the sequence, never typeahead. */
static int x10_mouse(const unsigned char *s, size_t n, tty_key *out) {
  if (n != 6) return 0;
  *out = wheel_key((int)s[3] - 32);
  return 1;
}

static int csi_num(const unsigned char *s, size_t n) {
  size_t i = 2; /* after ESC [ */
  int v = 0, any = 0;
  while (i < n && s[i] >= '0' && s[i] <= '9') {
    v = v * 10 + (s[i] - '0');
    i++;
    any = 1;
  }
  return any ? v : 0;
}

/* Map a complete, already-read key sequence to a key. `s[0]` is either ESC
   (a sequence: ESC alone, CSI ... or SS3 ...) or a plain byte. Split out from
   tty_read_key() so the mapping is pure and unit-testable without a tty: this
   is what keeps End/PageUp/PageDown and mouse reports from being mistaken for
   a lone ESC or falling through as typed text. */
tty_key tty_decode(const unsigned char *s, size_t n) {
  if (!n) return TTY_KEY_NONE;
  if (s[0] != 27) return TTY_KEY_CHAR;
  if (n == 1) return TTY_KEY_ESC; /* a real ESC: nothing followed it */
  if (s[1] != '[' && s[1] != 'O') return TTY_KEY_OTHER; /* Alt+key, etc. */
  size_t fin_i = n - 1;
  unsigned char fin = s[fin_i];
  if (s[1] == '[' && n > 3 && s[2] == '<') { /* SGR 1006 mouse report */
    tty_key m = TTY_KEY_OTHER;
    return sgr_mouse(s, n, &m) ? m : TTY_KEY_OTHER;
  }
  if (s[1] == '[' && n == 6 && s[2] == 'M') { /* X10 mouse report */
    tty_key m = TTY_KEY_OTHER;
    return x10_mouse(s, n, &m) ? m : TTY_KEY_OTHER;
  }
  if (s[1] == 'O') { /* SS3: a single final byte */
    if (fin == 'A') return TTY_KEY_UP;
    if (fin == 'B') return TTY_KEY_DOWN;
    if (fin == 'C') return TTY_KEY_RIGHT;
    if (fin == 'D') return TTY_KEY_LEFT;
    if (fin == 'H') return TTY_KEY_HOME;
    if (fin == 'F') return TTY_KEY_END;
    return TTY_KEY_OTHER;
  }
  if (fin == '~') {
    int pnum = csi_num(s, n);
    if (pnum == 1 || pnum == 7) return TTY_KEY_HOME;
    if (pnum == 4 || pnum == 8) return TTY_KEY_END;
    if (pnum == 5) return TTY_KEY_PGUP;
    if (pnum == 6) return TTY_KEY_PGDN;
    if (pnum == 200) return TTY_KEY_PASTE_BEGIN;
    if (pnum == 201) return TTY_KEY_PASTE_END;
    return TTY_KEY_OTHER;
  }
  if (fin == 'A') return TTY_KEY_UP;
  if (fin == 'B') return TTY_KEY_DOWN;
  if (fin == 'C') return TTY_KEY_RIGHT;
  if (fin == 'D') return TTY_KEY_LEFT;
  if (fin == 'H') return TTY_KEY_HOME;
  if (fin == 'F') return TTY_KEY_END;
  return TTY_KEY_OTHER;
}

/* Read one key from the terminal, collecting an escape sequence whole so a
   navigation key (End/PageUp/PageDown/arrow) is never mistaken for a lone
   ESC. Only an ESC with nothing behind it is TTY_KEY_ESC. */
tty_key tty_read_key(int timeout_ms, unsigned char *ch) {
  if (!isatty(0)) return TTY_KEY_NONE;
  unsigned char c = 0;
  int r = read_byte(timeout_ms, &c);
  if (r == -2) return TTY_KEY_INTR;
  if (r == 0) return TTY_KEY_NONE;
  if (r < 0) return TTY_KEY_EOF;
  if (c != 27) {
    if (ch) *ch = c;
    return TTY_KEY_CHAR;
  }

  /* 32 bytes: an SGR mouse report on a wide terminal is `ESC [ <` plus three
     decimal fields (button, column, row) and a final M/m -- up to 17 bytes --
     and a sequence that overflows the buffer would leave its tail to be read
     back as typed junk. */
  unsigned char seq[32];
  size_t n = 0;
  seq[n++] = 27;
  r = read_byte(40, &c);
  if (r <= 0) return TTY_KEY_ESC; /* nothing followed: a real ESC */
  seq[n++] = c;
  if (c == '[' || c == 'O') {
    if (c == 'O') { /* SS3: one final byte */
      r = read_byte(40, &c);
      if (r <= 0) return TTY_KEY_OTHER;
      seq[n++] = c;
    } else { /* CSI: parameters then a final byte in 0x40..0x7e */
      for (;;) {
        if (n >= sizeof seq) return TTY_KEY_OTHER;
        r = read_byte(40, &c);
        if (r <= 0) return TTY_KEY_OTHER;
        seq[n++] = c;
        if (c >= 0x40 && c <= 0x7e) break;
      }
      /* The X10 mouse encoding puts three raw bytes after `ESC [ M`; without
         them the button byte would be read back as if it were typed. */
      if (n == 3 && seq[1] == '[' && seq[2] == 'M') {
        for (int i = 0; i < 3; i++) {
          if (n >= sizeof seq) return TTY_KEY_OTHER;
          if (read_byte(40, &c) <= 0) return TTY_KEY_OTHER;
          seq[n++] = c;
        }
      }
    }
  }
  return tty_decode(seq, n);
}

/* Decide once whether to colour. Respect the two conventions a colour
   terminal user relies on: NO_COLOR (any non-empty value wins) and a dumb
   terminal (TERM unset or "dumb"), which is exactly what the Plan 9
   terminals (9term, acme win) and other escape-less ptys present. */
int tty_want_color(void) {
  const char *term = getenv("TERM");
  const char *nc = getenv("NO_COLOR");
  if (nc && *nc) return 0;
  if (term == NULL || strcmp(term, "dumb") == 0) return 0;
  return 1;
}

/* fprintf to stderr wrapped in a colour (NULL = none). Routed through
   out_write so fullscreen mode captures it in the transcript view. */
void ewf(const char *color, const char *fmt, ...) {
  buf b = {0};
  if (color) buf_adds(&b, color);
  va_list ap, ap2;
  va_start(ap, fmt);
  va_copy(ap2, ap);
  int n = vsnprintf(NULL, 0, fmt, ap2);
  va_end(ap2);
  if (n > 0) {
    buf_reserve(&b, b.n + (size_t)n + 1);
    vsnprintf(b.p + b.n, (size_t)n + 1, fmt, ap);
    b.n += (size_t)n;
  }
  va_end(ap);
  if (color) buf_adds(&b, C_RST);
  out_write(2, b.p, b.n);
  buf_free(&b);
}

/* One machine for the escape sequences a careless or hostile program can emit:
   ESC [ ... final byte, and ESC ] ... BEL (OSC, which can retitle the terminal
   or write the clipboard). Both the live output filter and the prompt
   sanitiser want the same rules, so both drive this. */
int ansi_skip(int *state, unsigned char c) {
  switch (*state) {
    case 1: *state = (c == '[') ? 2 : (c == ']') ? 3 : 0; return 1;
    case 2: if (c >= '@' && c <= '~') *state = 0; return 1;
    case 3: *state = (c == 0x07) ? 0 : (c == 0x1b) ? 4 : 3; return 1;
    case 4: *state = (c == '\\') ? 0 : 3; return 1;
    default: break;
  }
  if (c == 0x1b) { *state = 1; return 1; }
  return 0;
}
