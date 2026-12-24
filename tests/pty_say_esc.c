/* pty_say_esc.c -- end-to-end check that a lone ESC at the prompt silences a
   clip the turn's $CHAT_SAY is still playing. `make test-say` builds and runs
   it; like pty_history.c it is kept out of tests/test.c, which promises
   unit-only tests (no terminal, no fork, no socket).

   The turn has to actually finish for the clip to start, so the test stands up
   a mock OpenRouter endpoint (a tiny python SSE server) and points the binary
   at it with OPENROUTER_API_BASE. $CHAT_SAY is a script that records its own
   pid and then sleeps, standing in for a player mid-clip: if ESC did not stop
   it, the pid would still be alive seconds later.

   Against the pre-fix binary $CHAT_SAY's child is never tracked, so ESC at the
   prompt cannot reach it and the pid stays alive: this test fails there. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#if defined(__APPLE__)
#include <util.h> /* openpty/forkpty: libSystem on Darwin, no <pty.h> */
#else
#include <pty.h> /* glibc: forkpty; -lutil on Linux */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BIN "phlaude"
#define ESC "\033"

static int fails;
#define CHECK(cond)                                                     \
  do {                                                                  \
    if (!(cond)) {                                                      \
      fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
      fails++;                                                          \
    }                                                                   \
  } while (0)

static double now_s(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void pump(int fd, double dur) {
  double end = now_s() + dur;
  while (now_s() < end) {
    struct timeval tv = {0, 50000};
    fd_set r;
    FD_ZERO(&r);
    FD_SET(fd, &r);
    if (select(fd + 1, &r, NULL, NULL, &tv) <= 0) continue;
    char tmp[4096];
    if (read(fd, tmp, sizeof tmp) <= 0) return;
  }
}

/* Read a whole small file into buf; returns length or -1. */
static long slurp(const char *path, char *buf, size_t cap) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return -1;
  ssize_t n = read(fd, buf, cap - 1);
  close(fd);
  if (n < 0) return -1;
  buf[n] = 0;
  return n;
}

/* A mock OpenRouter endpoint: one assistant turn that says "ok" and stops.
   Writes its port to <dir>/port once listening. */
static pid_t start_mock(const char *dir, int port) {
  char path[512];
  snprintf(path, sizeof path, "%s/mock.py", dir);
  FILE *f = fopen(path, "w");
  if (!f) return -1;
  fputs(
    "import http.server, socketserver, sys, threading\n"
    "port = int(sys.argv[1])\n"
    "body = (b'data: {\"choices\":[{\"delta\":{\"content\":\"ok\"}}]}\\n\\n'\n"
    "        b'data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\\n\\n'\n"
    "        b'data: [DONE]\\n\\n')\n"
    "class H(http.server.BaseHTTPRequestHandler):\n"
    "    def log_message(self, *a): pass\n"
    "    def do_POST(self):\n"
    "        n = int(self.headers.get('Content-Length', 0))\n"
    "        self.rfile.read(n)\n"
    "        self.send_response(200)\n"
    "        self.send_header('Content-Type', 'text/event-stream')\n"
    "        self.end_headers()\n"
    "        self.wfile.write(body)\n"
    "socketserver.TCPServer.allow_reuse_address = True\n"
    "srv = socketserver.ThreadingTCPServer(('127.0.0.1', port), H)\n"
    "open(sys.argv[2], 'w').write(str(port))\n"
    "srv.serve_forever()\n", f);
  fclose(f);

  char portfile[512];
  snprintf(portfile, sizeof portfile, "%s/port", dir);
  pid_t pid = fork();
  if (pid == 0) {
    char ps[32];
    snprintf(ps, sizeof ps, "%d", port);
    execlp("python3", "python3", path, ps, portfile, (char *)NULL);
    _exit(127);
  }
  /* wait for the port file */
  for (int i = 0; i < 100; i++) {
    char b[32];
    if (slurp(portfile, b, sizeof b) > 0) return pid;
    struct timespec ts = {0, 50 * 1000 * 1000};
    nanosleep(&ts, NULL);
  }
  return pid;
}

int main(void) {
  char dir[] = "/tmp/pty_say_XXXXXX";
  if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }

  int port = 18700 + (int)(getpid() % 200);
  pid_t mock = start_mock(dir, port);
  CHECK(mock > 0);

  /* CHAT_SAY: record our pid, then sleep like a player mid-clip. */
  char saypath[512], pidfile[512];
  snprintf(saypath, sizeof saypath, "%s/say.sh", dir);
  snprintf(pidfile, sizeof pidfile, "%s/say.pid", dir);
  FILE *sf = fopen(saypath, "w");
  fprintf(sf, "#!/bin/sh\necho $$ > %s\nexec sleep 30\n", pidfile);
  fclose(sf);
  chmod(saypath, 0755);

  struct winsize ws = {0};
  ws.ws_row = 24;
  ws.ws_col = 80;
  int master;
  pid_t p = forkpty(&master, NULL, NULL, &ws);
  if (p < 0) { perror("forkpty"); return 1; }
  if (p == 0) {
    /* putenv() keeps the pointer, not a copy: each value needs its own
       storage, or a later snprintf over one buffer rewrites an earlier var. */
    static char ebase[256], esay[1200];
    snprintf(ebase, sizeof ebase, "OPENROUTER_API_BASE=http://127.0.0.1:%d", port);
    snprintf(esay, sizeof esay, "CHAT_SAY=%s", saypath);
    putenv(ebase);
    putenv(esay);
    putenv("OPENROUTER_API_KEY=sk-test-not-used");
    putenv("TERM=xterm");
    putenv("LC_ALL=C.UTF-8");
    execl(BIN, BIN, (char *)NULL);
    _exit(127);
  }

  pump(master, 2.0);                    /* boot to the prompt */
  (void)!write(master, "hi\n", 3);      /* a turn: the mock answers, say starts */

  /* Wait for the say child to record its pid. */
  char b[64];
  long pidlen = -1;
  for (int i = 0; i < 200 && (pidlen = slurp(pidfile, b, sizeof b)) <= 0; i++) {
    pump(master, 0.1);
  }
  CHECK(pidlen > 0); /* the clip started: a successful turn spoke */

  pid_t saypid = pidlen > 0 ? (pid_t)strtol(b, NULL, 10) : -1;
  if (saypid > 0) CHECK(kill(saypid, 0) == 0); /* alive before ESC */

  /* Let the turn *finish* so the prompt is back: an ESC sent while the turn
     still runs cancels the turn (and is consumed by the poll loop) rather than
     reaching the prompt editor. The clip starts when the turn ends, so we wait
     for the prompt to settle, then send the lone ESC. */
  pump(master, 1.5);
  CHECK(saypid > 0 ? kill(saypid, 0) == 0 : 1); /* still playing at the prompt */

  /* A lone ESC at the prompt must stop it. */
  (void)!write(master, ESC, 1);
  int gone = 0;
  for (int i = 0; i < 30; i++) {        /* up to ~3s */
    pump(master, 0.1);
    if (saypid > 0 && kill(saypid, 0) != 0 && errno == ESRCH) { gone = 1; break; }
  }
  CHECK(gone); /* ESC silenced the clip */

  (void)!write(master, "\004", 1);      /* ^D at the empty prompt: exit */
  int status = 0;
  for (int i = 0; i < 50 && waitpid(p, &status, WNOHANG) == 0; i++) {
    struct timespec ts = {0, 100 * 1000 * 1000};
    nanosleep(&ts, NULL);
  }
  if (waitpid(p, &status, WNOHANG) == 0) { kill(p, SIGTERM); waitpid(p, NULL, 0); }
  close(master);
  if (mock > 0) { kill(mock, SIGTERM); waitpid(mock, NULL, 0); }
  if (saypid > 0) kill(saypid, SIGKILL); /* belt and braces if ESC failed */

  if (fails) { printf("%d check(s) failed\n", fails); return 1; }
  printf("all checks passed\n");
  return 0;
}
