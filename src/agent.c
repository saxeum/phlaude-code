/* agent.c -- self-reporting to Herdr, plus the "turn is done" say hook.

   The CLI path shells out to `herdr pane report-agent`; the native path
   writes OSC 7501 (status) and, when the terminal handed us a token, OSC
   7577 (resume) to the tty. Both are best effort: a report that fails never
   interrupts a turn.

   agent_say_done() is the odd one out: it is not a Herdr report at all, just
   one detached command from $CHAT_SAY. It lives here because it shares the
   fire-and-forget fork/exec shape and the "never disturb the turn" rule. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/wait.h>
#include <unistd.h>

#include "agent.h"
#include "backend.h"
#include "session.h"
#include "sha256.h"
#include "util.h"

#define AGENT_NAME "phlaude"
#define AGENT_SOURCE "phlaude"

/* Rises within the process and across restarts (seeded from the clock); the
   CLI drops a report whose seq does not rise. */
static long g_seq;

static long next_seq(void) {
  if (g_seq == 0) g_seq = (long)time(NULL) * 1000;
  return ++g_seq;
}

/* ------------------------------------------------------------ native (OSC) */

/* Write a raw escape sequence to the controlling terminal. Best effort. */
static int tty_write_raw(const char *s, size_t n) {
  int fd = open("/dev/tty", O_WRONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  size_t got = 0;
  while (got < n) {
    ssize_t w = write(fd, s + got, n - got);
    if (w < 0) { if (errno == EINTR) continue; close(fd); return -1; }
    got += (size_t)w;
  }
  close(fd);
  return 0;
}

/* Control characters become spaces (the protocol discards a report that
   carries one). Those code points are single bytes with the high bit clear,
   so a byte test is exact over UTF-8. */
static void strip_ctl(buf *o, const char *s, size_t n) {
  for (size_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)s[i];
    buf_addc(o, (c < 0x20 || (c >= 0x7f && c < 0xa0)) ? ' ' : (char)c);
  }
}

/* Standard-alphabet base64 of s[0,n) into o. */
void agent_b64(buf *o, const char *s, size_t n) {
  static const char t[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t i = 0;
  while (i + 3 <= n) {
    unsigned v = (unsigned char)s[i] << 16 | (unsigned char)s[i + 1] << 8 |
                 (unsigned char)s[i + 2];
    buf_addc(o, t[v >> 18 & 63]); buf_addc(o, t[v >> 12 & 63]);
    buf_addc(o, t[v >> 6 & 63]);  buf_addc(o, t[v & 63]);
    i += 3;
  }
  if (n - i == 1) {
    unsigned v = (unsigned char)s[i] << 16;
    buf_addc(o, t[v >> 18 & 63]); buf_addc(o, t[v >> 12 & 63]);
    buf_adds(o, "==");
  } else if (n - i == 2) {
    unsigned v = (unsigned char)s[i] << 16 | (unsigned char)s[i + 1] << 8;
    buf_addc(o, t[v >> 18 & 63]); buf_addc(o, t[v >> 12 & 63]);
    buf_addc(o, t[v >> 6 & 63]);  buf_addc(o, '=');
  }
}

/* OSC 7501: ESC ] 7501 ; state=<s>:app=..[:kind=..][:msg=base64] ESC \ */
void agent_osc_status(buf *out, const char *state, const char *kind,
                      const char *message) {
  buf_adds(out, "\033]7501;state=");
  buf_adds(out, state);
  buf_adds(out, ":app=");
  buf_adds(out, AGENT_NAME);
  if (kind && *kind) { buf_adds(out, ":kind="); buf_adds(out, kind); }
  if (message && *message) {
    buf clean = {0};
    strip_ctl(&clean, message, strlen(message));
    buf b = {0};
    agent_b64(&b, clean.p ? clean.p : "", clean.n);
    buf_adds(out, ":msg=");
    buf_adds(out, b.p ? b.p : "");
    buf_free(&b);
    buf_free(&clean);
  }
  buf_adds(out, "\033\\");
}

/* OSC 7577 resume report: carries <exe> --resume <id> so a Herdr restore runs
   it back in the same session. mac = sha256("<body>:<token>") over the encoded
   body (plain SHA-256 with the token last, per the spec). Does nothing when
   the terminal gave no token: no token, no trust. */
int agent_osc_resume(buf *out, const char *self, const char *sid,
                     const char *token, long pid, long now) {
  if (!self || !*self || !sid || !sid[0] || !token || !*token) return -1;

  buf argv = {0};
  buf e = {0};
  const char *parts[3] = {self, "--resume", sid};
  for (int i = 0; i < 3; i++) {
    if (i) buf_adds(&argv, ",");
    e.n = 0; if (e.p) e.p[0] = 0;
    agent_b64(&e, parts[i], strlen(parts[i]));
    buf_copy(&argv, &e);
  }
  buf_free(&e);

  buf body = {0};
  buf_addf(&body, "pid=%ld:time=%ld:argv=%s", pid, now, argv.p ? argv.p : "");
  buf_free(&argv);

  char mac[65];
  buf h = {0};
  buf_addf(&h, "%s:%s", body.p, token);
  sha256_hex(h.p, h.n, mac);
  buf_free(&h);

  buf_addf(out, "\033]7577;%s:mac=%s\033\\", body.p, mac);
  buf_free(&body);
  return 0;
}

/* Emit a status report to the terminal. */
static void osc_status(const char *state, const char *kind, const char *message) {
  buf s = {0};
  agent_osc_status(&s, state, kind, message);
  tty_write_raw(s.p, s.n);
  buf_free(&s);
}

/* Emit the resume report, if we can build one. */
static void osc_resume(const char *token) {
  buf s = {0};
  if (agent_osc_resume(&s, self_exe_path(), session_id(), token,
                       (long)getpid(), (long)time(NULL)) == 0)
    tty_write_raw(s.p, s.n);
  buf_free(&s);
}

/* ------------------------------------------------------------- CLI (socket) */

/* Fork a detached `herdr` and never wait on it. PATH is searched, so the
   standalone binary and a PATH entry both work. */
static void spawn_herdr(char *const argv[]) {
  pid_t pid = fork();
  if (pid < 0) return;
  if (pid == 0) {
    int d = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (d >= 0) { dup2(d, 0); dup2(d, 1); dup2(d, 2); close(d); }
    execvp("herdr", argv);
    _exit(127);
  }
}

static void cli_report(const char *state, const char *message) {
  const char *pane = getenv("HERDR_PANE_ID");
  if (!pane || !*pane) return;
  char seq[32];
  snprintf(seq, sizeof seq, "%ld", next_seq());
  char *argv[16];
  int k = 0;
  argv[k++] = "herdr"; argv[k++] = "pane"; argv[k++] = "report-agent";
  argv[k++] = (char *)pane;
  argv[k++] = "--source"; argv[k++] = AGENT_SOURCE;
  argv[k++] = "--agent";  argv[k++] = AGENT_NAME;
  argv[k++] = "--state";  argv[k++] = (char *)state;
  argv[k++] = "--seq";    argv[k++] = seq;
  if (session_id()[0]) { argv[k++] = "--agent-session-id"; argv[k++] = (char *)session_id(); }
  if (message && *message) { argv[k++] = "--message"; argv[k++] = (char *)message; }
  argv[k] = NULL;
  spawn_herdr(argv);
}

/* The CLI requires the resume command's first word to be a bare name on PATH
   (no "/"), so it can only be expressed when `phlaude` is actually installed.
   The native app also accepts an absolute path, so there we use our own. */
static const char *resume_program(Backend b) {
  if (b == BK_NATIVE) return self_exe_path();
  return on_path("phlaude") ? "phlaude" : NULL;
}

static void cli_resume(void) {
  const char *pane = getenv("HERDR_PANE_ID");
  const char *prog = resume_program(BK_CLI);
  if (!pane || !*pane || !prog || !session_id()[0]) return;
  char seq[32];
  snprintf(seq, sizeof seq, "%ld", next_seq());
  char *argv[16];
  int k = 0;
  argv[k++] = "herdr"; argv[k++] = "pane"; argv[k++] = "report-agent-session";
  argv[k++] = (char *)pane;
  argv[k++] = "--source"; argv[k++] = AGENT_SOURCE;
  argv[k++] = "--agent";  argv[k++] = AGENT_NAME;
  argv[k++] = "--agent-session-id"; argv[k++] = (char *)session_id();
  argv[k++] = "--seq";    argv[k++] = seq;
  argv[k++] = "--";
  argv[k++] = (char *)prog;
  argv[k++] = "--resume";
  argv[k++] = (char *)session_id();
  argv[k] = NULL;
  spawn_herdr(argv);
}

/* ------------------------------------------------------------- say on done */

/* The player started by agent_say_done(), or 0 when none is running. Kept so
   a lone ESC can silence a long clip: the child is its own process group, so
   killing -pid reaches the whole line (`piper ... | aplay`) and not just the
   shell that ran it. */
static pid_t g_say_pid;

/* Fork a shell running `cmd` in its own process group and return its pid, or
   0 on a fork failure. Like spawn_herdr, but the command is a whole shell line
   through /bin/bash -c, so it inherits PATH. The child's stdio is /dev/null: a
   player's own chatter (or a not-found message) must not land in the
   transcript. A fork failure is silent -- a missing chime is never worth a
   word. */
static pid_t spawn_say(const char *cmd) {
  pid_t pid = fork();
  if (pid < 0) return 0;
  if (pid == 0) {
    setpgid(0, 0); /* own group: the clip's player dies with the shell */
    int d = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (d >= 0) { dup2(d, 0); dup2(d, 1); dup2(d, 2); close(d); }
    execl("/bin/bash", "bash", "-c", cmd, (char *)NULL);
    _exit(127);
  }
  setpgid(pid, pid); /* also here: ESC can arrive before the child runs */
  return pid;
}

/* Silence a clip still playing: SIGTERM the player's process group, then
   SIGKILL if it lingers past a short grace. A no-op with nothing playing. Safe
   from the ESC paths -- it never blocks beyond ~200ms, and the pid is cleared
   either way, so the child is always reaped and no zombie is left behind. */
void agent_say_stop(void) {
  if (g_say_pid <= 0) return;
  pid_t pid = g_say_pid;
  g_say_pid = 0;
  if (kill(-pid, SIGTERM) != 0) kill(pid, SIGTERM);
  int status = 0;
  for (int i = 0; i < 20; i++) {
    if (waitpid(pid, &status, WNOHANG) == pid) return; /* gone */
    struct timespec ts = {0, 10 * 1000 * 1000};
    nanosleep(&ts, NULL);
  }
  if (kill(-pid, SIGKILL) != 0) kill(pid, SIGKILL);
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
}

void agent_say_done(void) {
  const char *cmd = getenv("CHAT_SAY");
  if (!cmd || !*cmd) return;
  agent_say_stop(); /* silence and reap any clip from the previous turn */
  g_say_pid = spawn_say(cmd);
}

/* ------------------------------------------------------------------ public */

void agent_begin(void) {
  Backend b = backend();
  if (b == BK_NONE) return;
  if (b == BK_NATIVE) {
    osc_status("idle", NULL, NULL);
    osc_resume(getenv("OSC7577_TOKEN"));
  } else {
    cli_report("idle", NULL); /* hold the pane before attaching a resume cmd */
    cli_resume();
  }
}

void agent_state(const char *state, const char *message) {
  Backend b = backend();
  if (b == BK_NONE) return;
  if (b == BK_NATIVE) osc_status(state, /*kind=*/NULL, message);
  else cli_report(state, message);
}

void agent_done(void) {
  Backend b = backend();
  if (b == BK_NONE) return;
  if (b == BK_NATIVE) osc_status("done", NULL, NULL);
  else cli_report("idle", NULL); /* the CLI has no `done`; end the turn idle */
}

void agent_release(void) {
  Backend b = backend();
  if (b == BK_NONE) return;
  if (b == BK_NATIVE) {
    /* Remove the record so a clean quit leaves no stale agent. */
    osc_status("clear", NULL, NULL);
    return;
  }
  const char *pane = getenv("HERDR_PANE_ID");
  if (!pane || !*pane) return;
  char seq[32];
  snprintf(seq, sizeof seq, "%ld", next_seq());
  char *argv[12];
  int k = 0;
  argv[k++] = "herdr"; argv[k++] = "pane"; argv[k++] = "release-agent";
  argv[k++] = (char *)pane;
  argv[k++] = "--source"; argv[k++] = AGENT_SOURCE;
  argv[k++] = "--agent";  argv[k++] = AGENT_NAME;
  argv[k++] = "--seq";    argv[k++] = seq;
  argv[k] = NULL;
  spawn_herdr(argv);
}
