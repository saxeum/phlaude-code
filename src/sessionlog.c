/* sessionlog.c -- the session markdown transcript. See sessionlog.h. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "api.h"
#include "session.h"
#include "sessionlog.h"
#include "util.h"

void sessionlog_path(char *out, size_t cap, const char *dir, const char *id) {
  snprintf(out, cap, "%s/%s/transcript.md", dir, id);
}

void sessionlog_pdf_path(char *out, size_t cap, const char *dir, const char *id) {
  snprintf(out, cap, "%s/%s/transcript.pdf", dir, id);
}

/* A UTC timestamp for a turn heading: "2026-12-14 08:03:11 UTC". */
static void stamp_now(char *out, size_t cap) {
  time_t t = time(NULL);
  struct tm tm;
  gmtime_r(&t, &tm);
  strftime(out, cap, "%Y-%m-%d %H:%M:%S UTC", &tm);
}

/* Fenced block for a tool call's arguments. The fence widens if the JSON
   itself contains a ``` run, so the block cannot be broken open. */
static void fence(buf *b, const char *lang, const char *body) {
  int longest = 0, run = 0;
  for (const char *p = body ? body : ""; *p; p++) {
    run = (*p == '`') ? run + 1 : 0;
    if (run > longest) longest = run;
  }
  int n = longest >= 3 ? longest + 1 : 3;
  buf_addc(b, '\n');
  for (int i = 0; i < n; i++) buf_addc(b, '`');
  buf_adds(b, lang);
  buf_addc(b, '\n');
  buf_adds(b, body ? body : "");
  buf_addc(b, '\n');
  for (int i = 0; i < n; i++) buf_addc(b, '`');
  buf_addc(b, '\n');
}

int sessionlog_turn(int turn, const char *user, const Msg *assistant) {
  const char *dir = session_dir();
  if (!dir) return -1;
  const char *id = session_id();
  if (!id || !*id) return -1; /* no session opened yet: nothing to name it */

  /* The folder already exists once session_open() has run; make sure, so a
     transcript written before the meta file cannot fail. */
  char folder[4096];
  session_folder(folder, sizeof folder, dir, id);
  mkdir_p(folder);

  char path[4096];
  sessionlog_path(path, sizeof path, dir, id);

  int fresh = access(path, F_OK) != 0;
  FILE *f = fopen(path, "a");
  if (!f) return -1;

  buf o = {0};
  if (fresh) {
    char stamp[32];
    stamp_now(stamp, sizeof stamp);
    buf_addf(&o, "# phlaude session %s\n\n", id);
    buf_addf(&o, "- model: `%s`\n", model_id());
    buf_addf(&o, "- started: %s\n\n", stamp);
  }

  buf_addf(&o, "## Turn %d\n\n", turn);
  if (user && *user) {
    buf_adds(&o, "**You:**\n\n");
    buf_adds(&o, user);
    buf_adds(&o, "\n\n");
  }

  buf_adds(&o, "**phlaude:**\n\n");
  if (assistant && assistant->content && *assistant->content) {
    buf_adds(&o, assistant->content);
    if (assistant->content[strlen(assistant->content) - 1] != '\n')
      buf_addc(&o, '\n');
  } else if (assistant && assistant->ntc) {
    buf_adds(&o, "_(called tools; no text)_\n");
  } else {
    buf_adds(&o, "_(no output)_\n");
  }

  if (assistant && assistant->ntc) {
    for (int i = 0; i < assistant->ntc; i++) {
      const ToolCall *tc = &assistant->tcs[i];
      buf_addf(&o, "\n**tool: `%s`**\n", tc->name ? tc->name : "?");
      fence(&o, "json", tc->args.p);
    }
  }
  buf_addc(&o, '\n');

  size_t n = fwrite(o.p, 1, o.n, f);
  int rc = (n == o.n) ? 0 : -1;
  if (fclose(f) != 0) rc = -1;
  buf_free(&o);
  return rc;
}

/* Try one md2pdf helper: fork, exec it, return the exit status (or -1 when
   it could not be run at all). argv[0] is the program to exec. */
static int run_md2pdf(const char *prog, const char *in, const char *out) {
  pid_t pid = fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    /* Quiet: the helper narrates its progress on stderr, which would land in
       the middle of the live transcript. Detach all three streams. */
    int d = open("/dev/null", O_RDWR);
    if (d >= 0) { dup2(d, 0); dup2(d, 1); dup2(d, 2); if (d > 2) close(d); }
    execlp(prog, prog, in, "-o", out, (char *)NULL);
    _exit(127); /* exec failed: execlp only ever returns on error */
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int sessionlog_render_pdf(void) {
  const char *dir = session_dir();
  if (!dir) return -1;
  const char *id = session_id();
  if (!id || !*id) return -1; /* no session opened: nothing to name */
  char md[4096], pdf[4096];
  sessionlog_path(md, sizeof md, dir, id);
  sessionlog_pdf_path(pdf, sizeof pdf, dir, id);
  if (access(md, R_OK) != 0) return -1; /* nothing written yet */

  /* Prefer md2pdf.sh on PATH (it may be installed as `md2pdf`); otherwise the
     universal ~/.local/bin location, which PATH does not always carry. */
  static const char *cands[] = {"md2pdf", "md2pdf.sh"};
  for (size_t i = 0; i < sizeof cands / sizeof cands[0]; i++) {
    if (!on_path(cands[i])) continue;
    if (run_md2pdf(cands[i], md, pdf) == 0) return 0;
  }
  const char *home = getenv("HOME");
  if (home && *home) {
    char script[4096];
    snprintf(script, sizeof script, "%s/.local/bin/md2pdf.sh", home);
    if (access(script, X_OK) == 0)
      return run_md2pdf(script, md, pdf) == 0 ? 0 : -1;
  }
  return -1;
}
