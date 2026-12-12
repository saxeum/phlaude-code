/* dump.c -- the /dump command. See dump.h. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "dump.h"
#include "api.h"
#include "session.h"

const char *dump_dir(void) {
  const char *e = getenv("CHAT_DUMP_DIR");
  static char path[4096];
  if (e && *e) return e;
  const char *home = getenv("HOME");
  if (!home) return NULL;
  snprintf(path, sizeof path, "%s/.config/phlaude", home);
  return path;
}

void dump_path(char *out, size_t cap, const char *dir, const char *id,
               long epoch) {
  time_t t = (time_t)epoch;
  struct tm tm;
  char stamp[32];
  gmtime_r(&t, &tm);
  strftime(stamp, sizeof stamp, "%Y%m%dT%H%M%SZ", &tm);
  snprintf(out, cap, "%s/%s-%s.json", dir, id, stamp);
}

/* mkdir -p, ignoring EEXIST. */
static void mkdir_p(const char *path) {
  char tmp[4096];
  snprintf(tmp, sizeof tmp, "%s", path);
  for (char *p = tmp + 1; *p; p++) {
    if (*p != '/') continue;
    *p = 0;
    mkdir(tmp, 0700);
    *p = '/';
  }
  mkdir(tmp, 0700);
}

int dump_write(const Msg *msgs, int nmsgs, char *out, size_t cap) {
  const char *dir = dump_dir();
  if (!dir) return -1;
  mkdir_p(dir);
  dump_path(out, cap, dir, session_id(), (long)time(NULL));
  FILE *f = fopen(out, "w");
  if (!f) return -1;
  request_dump(msgs, nmsgs, 0, f); /* max_msgs 0 = every message */
  return fclose(f) == 0 ? 0 : -1;
}
