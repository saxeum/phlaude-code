.DEFAULT_GOAL := help

# Self-documenting help: every target with a `## comment` shows up here.
help: ## show this help
	@awk 'BEGIN{FS=":.*##"; print "Usage: make <target>\n\nTargets:"} \
	  /^[a-zA-Z0-9_-]+:.*##/{printf "  %-10s %s\n", $$1, $$2}' $(MAKEFILE_LIST)

CC ?= cc
CFLAGS ?= -O3 -flto -DNDEBUG
CFLAGS += -Wall -Wextra -Wno-unused-parameter
CPPFLAGS += $(shell pkg-config --cflags libcurl 2>/dev/null)
LDLIBS := $(shell pkg-config --libs libcurl 2>/dev/null || echo -lcurl)

# Linux vs Darwin. The differences the build cares about: terminfo lives in
# -ltinfo on Linux but inside libncurses on macOS (there is no -ltinfo there),
# and forkpty is in libSystem on macOS so the pty test must not link -lutil.
UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
  # terminfo (ncurses' database) for terminal capabilities, not full curses:
  # chat owns the transcript, so it must not call initscr().
  TERMLIBS := $(shell pkg-config --libs ncursesw 2>/dev/null || echo -lncurses)
  PTYLIBS :=
else
  TERMLIBS := $(shell pkg-config --libs ncursesw 2>/dev/null || echo -ltinfo)
  PTYLIBS := -lutil
endif
LDLIBS += $(TERMLIBS)

# One-shot builds use a per-CPU flag whose spelling differs by compiler:
# gcc says -march=native, Apple clang says -mcpu=native.
ifeq ($(UNAME_S),Darwin)
  NATIVE_FLAG := -mcpu=native
  # Apple's clang has no LeakSanitizer; asking for detect_leaks=1 aborts the
  # process ("not supported on this platform"), so run ASAN without it.
  ASAN_OPTS :=
else
  NATIVE_FLAG := -march=native
  ASAN_OPTS := ASAN_OPTIONS=detect_leaks=1
endif

SRC := chat.c $(wildcard src/*.c)
OBJ := $(SRC:.c=.o)
DEPS := -MMD -MP

# Incremental: one object per module, so an edit rebuilds only its own file.
phlaude: $(OBJ) ## build the incremental phlaude binary (default build)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

%.o: %.c
	$(CC) $(CFLAGS) $(DEPS) $(CPPFLAGS) -c -o $@ $<

# One-shot builds for the two variants where per-object caching does not matter.
# -march=native: faster, but the binary only runs on this CPU family.
native: $(SRC) ## one-shot native-CPU build (this CPU family only)
	$(CC) $(CFLAGS) $(NATIVE_FLAG) $(CPPFLAGS) -o phlaude $(SRC) $(LDLIBS)

debug: $(SRC) ## one-shot ASAN/UBSAN build (phlaude-debug)
	$(CC) -g -O1 -fsanitize=address,undefined -Wall -Wextra \
	  -Wno-unused-parameter $(CPPFLAGS) -o phlaude-debug $(SRC) $(LDLIBS)

test: tests/test.c $(filter-out chat.o,$(OBJ)) ## build and run the unit suite
	$(CC) -O1 -g -w $(CPPFLAGS) -o tests/test tests/test.c \
	  $(filter-out chat.o,$(OBJ)) $(LDLIBS)
	./tests/test

# Same suite under ASAN/UBSAN: turns a silent leak (e.g. a tool-arg buffer not
# freed on the refusal path) into a test failure. LeakSanitizer is Linux-only,
# so $(ASAN_OPTS) drops detect_leaks on macOS.
test-asan: tests/test.c ## run the unit suite under ASAN/UBSAN
	$(CC) -O1 -g -w -fsanitize=address,undefined $(CPPFLAGS) \
	  -o tests/test-asan tests/test.c \
	  $(filter-out chat.c chat.o,$(SRC)) $(LDLIBS)
	$(ASAN_OPTS) ./tests/test-asan

# End-to-end: drive the real binary on a pty and prove Up/Down recall the
# prompt history in the pane view. Needs forkpty (-lutil on Linux, nothing on
# macOS) and the phlaude binary built; kept out of tests/test.c, which is
# unit-only by contract.
test-pty: phlaude tests/pty_history.c ## end-to-end pty history test
	$(CC) -O1 -g -Wall -Wextra -o tests/pty_history tests/pty_history.c $(PTYLIBS)
	./tests/pty_history

# End-to-end: a real turn (mock OpenRouter) starts $CHAT_SAY, then a lone ESC at
# the prompt must silence the still-playing clip. Proves the ESC wiring, which
# the unit suite (no fork) cannot.
test-say: phlaude tests/pty_say_esc.c ## end-to-end: ESC silences $CHAT_SAY
	$(CC) -O1 -g -Wall -Wextra -o tests/pty_say_esc tests/pty_say_esc.c $(PTYLIBS)
	./tests/pty_say_esc

clean: ## remove build artifacts
	rm -f phlaude phlaude-debug tests/test tests/test-asan tests/pty_history tests/pty_say_esc *.o src/*.o *.d src/*.d tests/*.d

-include $(OBJ:.o=.d)

.PHONY: phlaude help native debug test test-asan test-pty test-say clean
