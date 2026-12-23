/* view.c -- the fullscreen transcript store and scrollable viewport.
   All transcript output goes through out_write(); in fullscreen mode it is
   parsed into logical lines (with SGR colour state per line), wrapped to the
   terminal width, and drawn in the alternate screen. PageUp/PageDown, the
   mouse wheel and Up/Down move the viewport independently of the incoming
   stream, like pi's fullscreen TUI. Outside fullscreen mode out_write() is a
   thin write() wrapper so one-shot and piped runs are unchanged. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "caps.h"
#include "tty.h"
#include "util.h"
#include "view.h"

typedef struct {
  buf text; /* raw line bytes: SGR escapes plus printable glyphs */
} VLine;

typedef struct {
  int line;
  size_t start, end; /* byte range inside VLine.text */
} VRow;

static VLine *g_lines;
static int g_nlines, g_caplines;

static VRow *g_rows;
static int g_nrows, g_caprows;
static int g_nfixed;     /* rows belonging to completed lines */
static int g_row_width;  /* width the rows were wrapped for */

static int g_follow = 1; /* viewport follows the live end */
static int g_top;        /* first visible row when not following */
static int g_active;     /* alternate screen is up */

static buf g_sgr;        /* active SGR attributes since the last reset */
static buf g_esc;        /* pending escape sequence */
static int g_esc_mode;   /* 0 after ESC, 1 CSI, 2 OSC, 3 OSC after ESC */
static int g_pending_cr; /* a CR waiting to see whether LF follows */

static void write_all(int fd, const char *s, size_t n) {
  while (n) {
    ssize_t w = write(fd, s, n);
    if (w < 0) {
      if (errno == EINTR) continue;
      return;
    }
    if (!w) return;
    s += w;
    n -= (size_t)w;
  }
}

static int transcript_height(void) {
  int h = term_rows() - UI_FOOT_ROWS - 1; /* footer plus prompt row */
  return h > 0 ? h : 1;
}

/* match the SGR sequence s[0,n) (starting with ESC [): 1 if it resets */
static int sgr_is_reset(const char *s, size_t n) {
  if (n < 3) return 0;
  int seen = 0;
  for (size_t i = 2; i + 1 < n;) {
    int v = 0, digits = 0;
    while (i + 1 < n && s[i] >= '0' && s[i] <= '9') {
      v = v * 10 + (s[i] - '0');
      i++;
      digits = 1;
    }
    seen = 1;
    if (!digits || v == 0) return 1;
    if (i + 1 < n && s[i] == ';') i++;
  }
  return !seen;
}

/* Capture the SGR state in s[0,upto) so a wrapped continuation row can
   restore the colour it starts in. */
static void sgr_at(const char *s, size_t upto, buf *out) {
  out->n = 0;
  size_t i = 0;
  while (i < upto) {
    if ((unsigned char)s[i] != 27) {
      i++;
      continue;
    }
    if (i + 1 < upto && s[i + 1] == '[') {
      size_t k = i + 2;
      while (k < upto && !(s[k] >= '@' && s[k] <= '~')) k++;
      if (k >= upto) break;
      if (s[k] == 'm') {
        if (sgr_is_reset(s + i, k - i + 1)) out->n = 0;
        else buf_add(out, s + i, k - i + 1);
      }
      i = k + 1;
    } else if (i + 1 < upto) {
      i += 2;
    } else {
      break;
    }
  }
}

static void add_line(void) {
  if (g_nlines == g_caplines) {
    g_caplines = g_caplines ? g_caplines * 2 : 128;
    g_lines = realloc(g_lines, (size_t)g_caplines * sizeof *g_lines);
    if (!g_lines) die("out of memory");
  }
  VLine *l = &g_lines[g_nlines++];
  memset(l, 0, sizeof *l);
  buf_copy(&l->text, &g_sgr);
}

static void add_row(int line, size_t start, size_t end) {
  if (g_nrows == g_caprows) {
    g_caprows = g_caprows ? g_caprows * 2 : 256;
    g_rows = realloc(g_rows, (size_t)g_caprows * sizeof *g_rows);
    if (!g_rows) die("out of memory");
  }
  g_rows[g_nrows++] = (VRow){line, start, end};
}

static void wrap_line_into(int li) {
  VLine *l = &g_lines[li];
  int width = g_row_width > 0 ? g_row_width : 80;
  size_t start = 0, i = 0;
  int cols = 0, state = 0;
  while (i < l->text.n) {
    unsigned char c = (unsigned char)l->text.p[i];
    if (ansi_skip(&state, c)) {
      i++;
      continue;
    }
    int w = 0;
    size_t g = glyph_len(l->text.p + i, l->text.n - i, &w);
    if (w < 0) w = 0;
    if (cols > 0 && cols + w > width) {
      add_row(li, start, i);
      start = i;
      cols = 0;
    }
    cols += w;
    i += g;
  }
  add_row(li, start, l->text.n);
}

static void rewrap_last(void) {
  if (g_nlines < 1) return;
  g_nrows = g_nfixed;
  wrap_line_into(g_nlines - 1);
}

static void rebuild_rows(int width) {
  g_row_width = width;
  g_nrows = 0;
  g_nfixed = 0;
  for (int i = 0; i < g_nlines; i++) {
    wrap_line_into(i);
    if (i + 1 < g_nlines) g_nfixed = g_nrows;
  }
}

static void ensure_width(void) {
  int width = term_width();
  if (width < 1) width = 1;
  if (width == g_row_width && g_nrows > 0) return;
  int anchor_line = -1;
  size_t anchor_start = 0;
  if (!g_follow && g_top >= 0 && g_top < g_nrows) {
    anchor_line = g_rows[g_top].line;
    anchor_start = g_rows[g_top].start;
  }
  rebuild_rows(width);
  if (anchor_line >= 0) {
    int found = -1;
    for (int i = 0; i < g_nrows; i++) {
      if (g_rows[i].line != anchor_line) continue;
      found = i;
      if (g_rows[i].start <= anchor_start && anchor_start < g_rows[i].end)
        break;
    }
    if (found >= 0) g_top = found;
  }
}

static void render_row(buf *b, const VRow *r) {
  if (r->line < 0 || r->line >= g_nlines) return;
  VLine *l = &g_lines[r->line];
  const char *s = l->text.p ? l->text.p : "";
  buf st = {0};
  sgr_at(s, r->start, &st);
  if (st.n) buf_add(b, st.p, st.n);
  if (r->end > r->start) buf_add(b, s + r->start, r->end - r->start);
  buf_adds(b, C_RST);
  buf_free(&st);
}

int view_active(void) { return g_active; }

void view_render(void) {
  if (!g_active) return;
  ensure_width();
  int h = transcript_height();
  int max_top = g_nrows > h ? g_nrows - h : 0;
  if (g_follow) g_top = max_top;
  if (g_top > max_top) g_top = max_top;
  if (g_top < 0) g_top = 0;

  buf b = {0};
  for (int r = 0; r < h; r++) {
    cap_cup(&b, r, 0);
    cap_el(&b);
    int idx = g_top + r;
    if (idx >= 0 && idx < g_nrows) render_row(&b, &g_rows[idx]);
    buf_adds(&b, C_RST);
  }
  cap_cup(&b, h, 0); /* prompt row */
  cap_el(&b);
  cap_cup(&b, h, 0);
  write_all(1, b.p, b.n);
  buf_free(&b);
}

static void append_char(unsigned char c) {
  if (g_nlines < 1) return;
  VLine *l = &g_lines[g_nlines - 1];
  if (c == '\t') {
    int col = (int)disp_cols(l->text.p ? l->text.p : "", l->text.n);
    int spaces = 8 - (col % 8);
    for (int i = 0; i < spaces; i++) buf_addc(&l->text, ' ');
    return;
  }
  if (c < 0x20 || c == 0x7f) return;
  buf_addc(&l->text, (char)c);
}

static void feed_char(unsigned char c) {
  if (g_pending_cr) {
    g_pending_cr = 0;
    if (c != '\n') {
      VLine *l = &g_lines[g_nlines - 1];
      l->text.n = 0;
      if (l->text.p) l->text.p[0] = 0;
      buf_copy(&l->text, &g_sgr);
    }
  }
  if (g_esc.n > 0 || g_esc_mode) {
    if (g_esc_mode == 0) {
      if (c == '[') {
        buf_addc(&g_esc, (char)c);
        g_esc_mode = 1;
        return;
      }
      if (c == ']') {
        buf_addc(&g_esc, (char)c);
        g_esc_mode = 2;
        return;
      }
      g_esc.n = 0;
      g_esc_mode = 0;
      return;
    }
    if (g_esc_mode == 1) {
      buf_addc(&g_esc, (char)c);
      if (c >= 0x40 && c <= 0x7e) {
        if (c == 'm') {
          if (sgr_is_reset(g_esc.p, g_esc.n)) g_sgr.n = 0;
          else buf_copy(&g_sgr, &g_esc);
          VLine *l = &g_lines[g_nlines - 1];
          buf_add(&l->text, g_esc.p, g_esc.n);
        }
        g_esc.n = 0;
        g_esc_mode = 0;
      }
      return;
    }
    if (g_esc_mode == 2) {
      if (c == 0x07) {
        g_esc.n = 0;
        g_esc_mode = 0;
      } else if (c == 27) {
        g_esc_mode = 3;
      }
      return;
    }
    if (g_esc_mode == 3) {
      g_esc_mode = c == '\\' ? 0 : 2;
      if (!g_esc_mode) g_esc.n = 0;
      return;
    }
  }
  if (c == 27) {
    g_esc.n = 0;
    buf_addc(&g_esc, 27);
    g_esc_mode = 0;
    return;
  }
  if (c == '\r') {
    g_pending_cr = 1;
    return;
  }
  if (c == '\n') {
    rewrap_last();
    g_nfixed = g_nrows;
    add_line();
    rewrap_last();
    return;
  }
  append_char(c);
}

static void view_feed(const char *s, size_t n) {
  if (!g_active || !n) return;
  if (g_nlines < 1) add_line();
  for (size_t i = 0; i < n; i++) feed_char((unsigned char)s[i]);
  rewrap_last();
  if (g_follow) view_render();
}

void view_page(int dir) {
  if (!g_active) return;
  ensure_width();
  int h = transcript_height();
  int max_top = g_nrows > h ? g_nrows - h : 0;
  if (max_top <= 0) {
    g_follow = 1;
    g_top = 0;
    view_render();
    return;
  }
  int step = h > 5 ? h - 4 : (h > 1 ? h - 1 : 1);
  int start = g_follow ? max_top : g_top;
  if (dir < 0) {
    g_top = start - step;
    if (g_top < 0) g_top = 0;
    g_follow = 0;
  } else {
    g_top = start + step;
    if (g_top >= max_top) {
      g_top = max_top;
      g_follow = 1;
    } else {
      g_follow = 0;
    }
  }
  view_render();
}

/* Scroll `lines` rows (negative = up), clamped to the transcript. Landing on
   the last row re-arms follow so new output resumes tracking the live end;
   scrolling up from the live end leaves follow and keeps the current row as
   the anchor, like a page. */
void view_scroll(int lines) {
  if (!g_active || !lines) return;
  ensure_width();
  int h = transcript_height();
  int max_top = g_nrows > h ? g_nrows - h : 0;
  if (max_top <= 0) {
    g_follow = 1;
    g_top = 0;
    view_render();
    return;
  }
  int top = g_follow ? max_top : g_top;
  top += lines;
  if (top >= max_top) {
    g_top = max_top;
    g_follow = 1;
  } else {
    if (top < 0) top = 0;
    g_top = top;
    g_follow = 0;
  }
  view_render();
}

void view_bottom(void) {
  if (!g_active) return;
  g_follow = 1;
  view_render();
}

int view_scrolled(void) {
  if (!g_active || g_follow) return 0;
  return g_nrows > transcript_height();
}

int view_start(void) {
  if (g_active) return 1;
  caps_init();
  if (!caps_has_altscreen()) return 0;

  for (int i = 0; i < g_nlines; i++) buf_free(&g_lines[i].text);
  free(g_lines);
  g_lines = NULL;
  g_nlines = g_caplines = 0;
  free(g_rows);
  g_rows = NULL;
  g_nrows = g_caprows = 0;
  g_nfixed = 0;
  g_row_width = 0;
  g_follow = 1;
  g_top = 0;
  g_sgr.n = 0;
  if (g_sgr.p) g_sgr.p[0] = 0;
  g_esc.n = 0;
  if (g_esc.p) g_esc.p[0] = 0;
  g_esc_mode = 0;
  g_pending_cr = 0;

  add_line();
  g_row_width = term_width();
  if (g_row_width < 1) g_row_width = 1;
  rebuild_rows(g_row_width);

  buf b = {0};
  cap_smcup(&b);
  cap_mouse(&b, 1); /* the wheel is the scroll view's, now that it exists */
  cap_cup(&b, 0, 0);
  cap_ed(&b);
  write_all(1, b.p, b.n);
  buf_free(&b);
  g_active = 1;
  return 1;
}

void view_stop(void) {
  if (!g_active) return;
  g_active = 0;
  buf b = {0};
  cap_mouse(&b, 0); /* hand the wheel back before the transcript is printed */
  cap_rmcup(&b);
  cap_smam(&b);
  buf_adds(&b, C_RST);
  write_all(1, b.p, b.n);
  buf_free(&b);

  /* Preserve the session in the primary screen's scrollback, like pi does on
     leaving fullscreen mode. */
  for (int i = 0; i < g_nlines; i++) {
    VLine *l = &g_lines[i];
    if (i == g_nlines - 1 && (!l->text.p || l->text.n == 0)) break;
    if (l->text.n) write_all(1, l->text.p, l->text.n);
    write_all(1, C_RST, strlen(C_RST));
    write_all(1, "\n", 1);
  }

  for (int i = 0; i < g_nlines; i++) buf_free(&g_lines[i].text);
  free(g_lines);
  g_lines = NULL;
  g_nlines = g_caplines = 0;
  free(g_rows);
  g_rows = NULL;
  g_nrows = g_caprows = 0;
}

/* ------------------------------------------------------------- output routing */

void out_write(int fd, const char *s, size_t n) {
  if (!s || !n) return;
  if (g_active) {
    view_feed(s, n);
    return;
  }
  write_all(fd, s, n);
}

void out_puts(int fd, const char *s) { out_write(fd, s, s ? strlen(s) : 0); }

void out_putc(int fd, char c) { out_write(fd, &c, 1); }

void out_vprintf(int fd, const char *fmt, va_list ap) {
  va_list ap2;
  va_copy(ap2, ap);
  int n = vsnprintf(NULL, 0, fmt, ap2);
  va_end(ap2);
  if (n < 0) return;
  buf b = {0};
  buf_reserve(&b, (size_t)n + 1);
  vsnprintf(b.p, (size_t)n + 1, fmt, ap);
  b.n = (size_t)n;
  out_write(fd, b.p, b.n);
  buf_free(&b);
}

void out_printf(int fd, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  out_vprintf(fd, fmt, ap);
  va_end(ap);
}
