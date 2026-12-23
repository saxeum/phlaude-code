/* tty.h -- everything that knows the terminal is a terminal: styling, width,
   column arithmetic, escape-sequence handling, raw mode and the keyboard. */
#ifndef CHAT_TTY_H
#define CHAT_TTY_H

#include <signal.h>
#include <stdarg.h>
#include <stddef.h>

extern int g_tty;   /* stderr is a terminal (layout: width, rows) */
extern int g_color; /* ...and colour is wanted: TERM is not dumb, NO_COLOR unset */
extern int g_ui;  /* stdin+stdout+stderr all are: draw the prompt and footer */
extern volatile sig_atomic_t g_cancel; /* set by ESC or ^C during a turn */

#define C_DIM (g_color ? "\033[2m" : "")
#define C_RST (g_color ? "\033[0m" : "")
#define C_TOOL (g_color ? "\033[1;36m" : "")
#define C_ERR (g_color ? "\033[1;31m" : "")
#define C_USER (g_color ? "\033[1;32m" : "")
#define C_WARN (g_color ? "\033[33m" : "")
/* Thinking gets a register nothing else uses: grey italic. Dim alone would
   collide with the harness's own meta lines (footer, timings). */
#define C_THINK (g_color ? "\033[2m\033[3m\033[38;5;244m" : "")
#define C_THINK_H (g_color ? "\033[2m\033[38;5;246m" : "")

/* True when stderr is a terminal and the environment asks for colour:
   TERM is set and not "dumb", and $NO_COLOR is unset/empty. */
int tty_want_color(void);

/* Write to stderr, wrapped in colour when given one. */
void ewf(const char *color, const char *fmt, ...);

int term_width(void);   /* columns; 80/100 only as a pipe fallback */
int term_rows(void);    /* rows; 24 only as a pipe fallback */
int utf8_locale(void);  /* can we emit box-drawing and ellipses? */
size_t glyph_len(const char *s, size_t n, int *cols); /* bytes; *cols wide */
size_t disp_cols(const char *s, size_t n); /* screen columns in s[0..n) */

/* One state machine for terminal escape sequences, shared by the live output
   filter and the prompt sanitiser. Returns nonzero if c was consumed. */
int ansi_skip(int *state, unsigned char c);

/* 1 if a SIGWINCH arrived since the last call (and clears it). Installed only
   when the pinned bar is active; a resized terminal must be relaid out. */
int tty_winch(void);

void tty_restore(void);
void tty_cbreak(void); /* no echo, no line buffering: ESC arrives alone */
void tty_cooked(void);
int tty_raw(void);   /* in raw mode: the keyboard is ours to read */

/* One decoded key, with the escape sequences the terminals send for the
   navigation keys. A lone ESC is TTY_KEY_ESC; a complete End/PgUp/PgDn
   sequence is not. */
typedef enum {
  TTY_KEY_NONE = 0,
  TTY_KEY_EOF,
  TTY_KEY_INTR, /* interrupted by a signal */
  TTY_KEY_CHAR, /* *ch holds the byte */
  TTY_KEY_ESC,
  TTY_KEY_UP,
  TTY_KEY_DOWN,
  TTY_KEY_LEFT,
  TTY_KEY_RIGHT,
  TTY_KEY_HOME,
  TTY_KEY_END,
  TTY_KEY_PGUP,
  TTY_KEY_PGDN,
  TTY_KEY_WHEEL_UP,   /* a scroll-wheel notch: SGR 1006 or X10 encoding */
  TTY_KEY_WHEEL_DOWN,
  TTY_KEY_PASTE_BEGIN,
  TTY_KEY_PASTE_END,
  TTY_KEY_OTHER
} tty_key;

tty_key tty_read_key(int timeout_ms, unsigned char *ch);

/* Map an already-read key sequence to a key. s[0] is ESC for a sequence (a
   lone ESC, or CSI/SS3 ...) or a plain byte otherwise. Pure, so the mapping
   the navigation keys rely on is unit-testable with no tty. */
tty_key tty_decode(const unsigned char *s, size_t n);

/* All transcript output goes through these: in fullscreen mode it is captured
   in the scroll view; otherwise written directly to fd. */
void out_write(int fd, const char *s, size_t n);
void out_puts(int fd, const char *s);
void out_putc(int fd, char c);
void out_vprintf(int fd, const char *fmt, va_list ap);
void out_printf(int fd, const char *fmt, ...);

#endif
