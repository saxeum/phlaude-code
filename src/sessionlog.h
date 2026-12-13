/* sessionlog.h -- the session's markdown transcript.

   Each assistant response is appended to transcript.md inside the session's
   own folder (see session.h), so a finished session is a readable log next to
   its metadata rather than only a replayable JSONL trace. One file per
   session, grown turn by turn: the first append writes a heading with the id
   and the model, later appends add a section per turn.

   After a turn is appended the file is re-rendered to transcript.pdf with the
   user's md2pdf helper, so the folder keeps a readable PDF too.

   Best effort by contract: a session with no writable directory (no HOME, or
   $CHAT_TRACE_DIR set empty) logs nothing and says so by returning -1, which
   the caller ignores. Nothing here may stop a turn. */
#ifndef CHAT_SESSIONLOG_H
#define CHAT_SESSIONLOG_H

#include "api.h"

/* The transcript file for a session: <dir>/<id>/transcript.md, appended to
   out. Pure. */
void sessionlog_path(char *out, size_t cap, const char *dir, const char *id);

/* Append one completed turn to the session's transcript.md: the user prompt
   (as a markdown heading/quote) and the assistant's response text, plus any
   tool calls it made. `turn` numbers the section. Creates the file (with a
   title block) on the first call. Returns 0 on success, -1 when there is no
   directory to write to. */
int sessionlog_turn(int turn, const char *user, const Msg *assistant);

/* The PDF sibling of a session's transcript: <dir>/<id>/transcript.pdf,
   appended to out. Pure. */
void sessionlog_pdf_path(char *out, size_t cap, const char *dir, const char *id);

/* Re-render the session's transcript.md to transcript.pdf with the user's
   md2pdf helper (md2pdf.sh on PATH, or ~/.local/bin/md2pdf.sh). Called after a
   turn is appended so the session folder keeps a readable PDF beside the
   markdown. Best effort and synchronous: with no helper, no open session, or a
   failed render it returns -1 and nothing about the turn is disturbed. */
int sessionlog_render_pdf(void);

#endif
