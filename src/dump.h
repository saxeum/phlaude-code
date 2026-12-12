/* dump.h -- the /dump command: the whole live context written to a file.

   /head prints the head of the request to the agent output, where it is at
   best scrolled past and at worst lost. /dump is the sibling for the whole
   thing: every message and the tool catalog, as pretty JSON, in a file that
   outlives the scrollback. It lands in the phlaude config folder
   (~/.config/phlaude, or $CHAT_DUMP_DIR) named
   <session id>-<UTC timestamp>.json, so a dump can be told apart from its
   session and from dumps taken at other turns. */
#ifndef CHAT_DUMP_H
#define CHAT_DUMP_H

#include <stddef.h>

#include "api.h"

/* The directory dumps go to: $CHAT_DUMP_DIR when set and non-empty, else
   <home>/.config/phlaude. NULL when there is no HOME. Pure. */
const char *dump_dir(void);

/* The file for a session and a time: <dir>/<id>-<YYYYmmddTHHMMSSZ>.json,
   appended to out. Pure. */
void dump_path(char *out, size_t cap, const char *dir, const char *id,
               long epoch);

/* Write the whole context (every message and the tool catalog) as pretty JSON
   to a fresh file in dump_dir(). On success returns 0 and writes the path
   (cap bytes) to `out`; returns -1 when there is no directory or the file
   cannot be created. */
int dump_write(const Msg *msgs, int nmsgs, char *out, size_t cap);

#endif
