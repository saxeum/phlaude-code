/* caps.c -- terminal capabilities from terminfo (the ncurses database).
   See caps.h for the policy. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <term.h>

#include "caps.h"

static int g_ready, g_has_csr, g_has_cursor, g_has_altscreen, g_tried;

/* terminfo lookups; defined below, used by the capability predicates here. */
static char *capstr(const char *cap);
static void emitn(buf *b, const char *cap, long a, long c);

void caps_init(void) {
  if (g_tried) return;
  g_tried = 1;
  int err = 0;
  /* fd 2 is a terminal whenever the bar would be pinned; TERM carries the
     capability set. A failure just means no csr (and the VT100 fallbacks). */
  g_ready = setupterm(NULL, 2, &err) == 0;
  g_has_csr = g_ready && tigetstr("csr") != (char *)-1 && tigetstr("csr");
  /* The interactive editor re-homes a prompt and wipes rows, which needs the
     terminal to address the cursor and clear lines. A terminal without cup is
     a dumb one (TERM=dumb: no cup/el/ed), and is exactly the case where the
     VT100 fallbacks below would leak raw \033[K/\033[J into a terminal that
     stores them verbatim (9term, acme win). */
  g_has_cursor = g_ready && tigetstr("cup") != (char *)-1 && tigetstr("cup") &&
                 tigetstr("el") != (char *)-1 && tigetstr("el") &&
                 tigetstr("ed") != (char *)-1 && tigetstr("ed");
  g_has_altscreen = g_ready && tigetstr("smcup") != (char *)-1 &&
                    tigetstr("smcup") && tigetstr("rmcup") != (char *)-1 &&
                    tigetstr("rmcup");
}

/* The mouse protocol. `kmous` is the prefix of every event the terminal sends:
   `ESC [ <` for SGR (1006, decimal button and coordinates), `ESC [ M` for the
   original X10 encoding (each field one byte, biased by 32). A terminal that
   advertises no protocol at all gets no mouse reporting: a mode it does not
   know would only leak bytes into the input stream. */
int caps_has_mouse(void) {
  caps_init();
  return capstr("kmous") != NULL;
}

int caps_has_csr(void) { return g_has_csr; }

int caps_has_cursor(void) { return g_has_cursor; }

int caps_has_altscreen(void) { return g_has_altscreen; }

/* tputs() emits one character at a time and has no context argument, so the
   sink is module-global for the duration of one emit. tputs also strips the
   terminfo padding (`$<5>`) and applies it as a real delay, which writing the
   string raw would not do. */
static buf *g_sink;

static int put_cb(int c) {
  if (g_sink) buf_addc(g_sink, (char)c);
  return c;
}

/* tigetstr returns (char*)-1 when the capability is absent: that is the
   "do not use it" case ncurses honours. */
static char *capstr(const char *cap) {
  if (!g_ready) return NULL;
  char *t = tigetstr((char *)cap);
  return (t && t != (char *)-1) ? t : NULL;
}

/* Emit a terminfo string (padding processed); absent is a no-op. */
static void emit(buf *b, const char *cap) {
  char *t = capstr(cap);
  if (!t) return;
  g_sink = b;
  tputs(t, 1, put_cb);
  g_sink = NULL;
}

/* Emit a capability rendered with parameters; absent is a no-op. */
static void emitn(buf *b, const char *cap, long a, long c) {
  char *t = capstr(cap);
  if (!t) return;
  char *s = tparm(t, a, c);
  if (!s) return;
  g_sink = b;
  tputs(s, 1, put_cb);
  g_sink = NULL;
}

/* Emit the terminfo string, else the VT100 fallback. `csr` is the one
   capability with no fallback (caps_has_csr gates the whole bar). */
static void emit_or(buf *b, const char *cap, const char *fb) {
  if (capstr(cap)) emit(b, cap);
  else buf_adds(b, fb);
}

static void emitn_or(buf *b, const char *cap, long a, long c,
                     const char *fmt, long p1, long p2) {
  if (capstr(cap)) {
    emitn(b, cap, a, c);
  } else {
    buf_addf(b, fmt, p1, p2);
  }
}

void cap_csr(buf *b, int top, int bot) { emitn(b, "csr", top, bot); }
void cap_cup(buf *b, int row, int col) {
  emitn_or(b, "cup", (long)row, (long)col, "\033[%ld;%ldH",
           (long)row + 1, (long)col + 1);
}
void cap_cuu(buf *b, int n) {
  if (capstr("cuu")) emitn(b, "cuu", (long)n, 0);
  else buf_addf(b, "\033[%dA", n);
}
void cap_cub(buf *b, int n) {
  if (n <= 0) return;
  if (capstr("cub")) emitn(b, "cub", (long)n, 0);
  else buf_addf(b, "\033[%dD", n);
}
void cap_cuf(buf *b, int n) {
  if (n <= 0) return;
  if (capstr("cuf")) emitn(b, "cuf", (long)n, 0);
  else buf_addf(b, "\033[%dC", n);
}
void cap_el(buf *b) { emit_or(b, "el", "\033[K"); }
void cap_ed(buf *b) { emit_or(b, "ed", "\033[J"); }
void cap_smcup(buf *b) { emit(b, "smcup"); }
void cap_rmcup(buf *b) { emit(b, "rmcup"); }
void cap_sc(buf *b) { emit_or(b, "sc", "\0337"); }
void cap_rc(buf *b) { emit_or(b, "rc", "\0338"); }
void cap_smam(buf *b) { emit_or(b, "smam", "\033[?7h"); }
void cap_rmam(buf *b) { emit_or(b, "rmam", "\033[?7l"); }
/* Mouse reporting on/off. `XM` is the capability that names both the mode and
   its parameters (ncurses reads it the same way for mousemask); when it is
   absent the two modes the `kmous` prefix implies are spelled out instead, so
   tmux/screen (which carry `kmous` but no `XM`) still work. */
void cap_mouse(buf *b, int on) {
  if (!caps_has_mouse()) return; /* would only leak bytes into the input */
  if (capstr("XM")) {
    emitn(b, "XM", on ? 1 : 0, 0);
    return;
  }
  /* No XM (tmux, screen): name the modes the `kmous` prefix implies. `<`
     means SGR (decimal fields); `M` means the X10 bytes. */
  buf_adds(b, !strcmp(capstr("kmous"), "\033[<") ? "\033[?1006;1000"
                                                    : "\033[?1000");
  buf_addc(b, on ? 'h' : 'l');
}

/* Bracketed paste has no VT100 fallback: enabling a mode the terminal does
   not know would not produce the markers anyway, so absence means "off". */
void cap_be(buf *b) { emit(b, "BE"); }
void cap_bd(buf *b) { emit(b, "BD"); }
