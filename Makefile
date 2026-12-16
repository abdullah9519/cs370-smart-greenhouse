# cs370-smart-greenhouse build. All outputs go to build/.
CC      := gcc
# _DEFAULT_SOURCE (not _GNU_SOURCE): exposes SOCK_CLOEXEC, accept4, pipe2,
# signalfd for the hub/supervisor while keeping the POSIX strerror_r.
CPPFLAGS := -Iinclude -D_DEFAULT_SOURCE
CFLAGS  := -std=c17 -Wall -Wextra -Werror -O2 -g
DEPFLAGS = -MMD -MP
LDLIBS  := -lm

# Sanitizer compiler: gcc if its libasan/libubsan runtime links on this machine,
# else clang (the CS lab RHEL image ships gcc without libasan). Override with
# `make asan ASAN_CC=...`. Probed only when the asan goal is requested.
ifneq ($(filter asan,$(MAKECMDGOALS)),)
ASAN_PROBE = printf 'int main(void){return 0;}\n' | $(1) -fsanitize=address,undefined \
             -x c - -o /dev/null >/dev/null 2>&1 && echo $(1)
ifndef ASAN_CC
ASAN_CC := $(firstword $(shell $(call ASAN_PROBE,gcc)) $(shell $(call ASAN_PROBE,clang)) \
                       NO_SANITIZER_CAPABLE_COMPILER)
endif
endif

ASAN_CFLAGS := -std=c17 -Wall -Wextra -Werror -O1 -g -fno-omit-frame-pointer \
               -fsanitize=address,undefined -fno-sanitize-recover=all
ASAN_LDFLAGS := -fsanitize=address,undefined

VALGRIND := valgrind --leak-check=full --error-exitcode=1 --quiet

BUILD   := build
# Product binaries: src/<dir>/main_<name>.c -> build/bin/gh_<name>. They are
# kept out of the library so libgh.a never contains a main().
BIN_SRC := $(wildcard src/*/main_*.c)
BIN_NAMES := $(patsubst main_%.c,gh_%,$(notdir $(BIN_SRC)))
LIB_SRC := $(filter-out $(BIN_SRC),$(wildcard src/*/*.c))
TEST_SRC := $(wildcard tests/test_*.c)
TEST_NAMES := $(patsubst tests/%.c,%,$(TEST_SRC))

# Product library: no test hooks.
OBJ       := $(patsubst %.c,$(BUILD)/obj/%.o,$(LIB_SRC))
LIB       := $(BUILD)/libgh.a

# Test library + test binaries: same sources, compiled with test-only fault
# hooks (-DGH_STORE_TEST_HOOKS). Never linked into product binaries.
TEST_CPPFLAGS := $(CPPFLAGS) -DGH_STORE_TEST_HOOKS
TOBJ      := $(patsubst %.c,$(BUILD)/testobj/%.o,$(LIB_SRC))
TLIB      := $(BUILD)/test/libgh.a
TESTS     := $(addprefix $(BUILD)/tests/,$(TEST_NAMES))

ASAN_OBJ   := $(patsubst %.c,$(BUILD)/asan/obj/%.o,$(LIB_SRC))
ASAN_LIB   := $(BUILD)/asan/libgh.a
ASAN_TESTS := $(addprefix $(BUILD)/asan/tests/,$(TEST_NAMES))

BINS      := $(addprefix $(BUILD)/bin/,$(BIN_NAMES))
ASAN_BINS := $(addprefix $(BUILD)/asan/bin/,$(BIN_NAMES))

.PHONY: all test asan memcheck soakcheck clean FORCE
.DELETE_ON_ERROR:

all: $(LIB) $(BINS) $(BUILD)/greenhousectl $(TESTS)

# Git revision in gh_supervisor's startup line: short hash, "-dirty" with
# uncommitted changes, "unknown" outside a git tree. Only supervisor.c gets
# the -D. The stamp file is rewritten only when the value changes, so a new
# commit rebuilds supervisor.c and nothing else.
GIT_HASH := $(shell h=$$(git rev-parse --short=12 HEAD 2>/dev/null) && \
              { git diff --quiet HEAD -- 2>/dev/null || h=$$h-dirty; echo $$h; } || echo unknown)
GIT_STAMP := $(BUILD)/git_hash.stamp
SUP_GIT_OBJ := $(BUILD)/obj/src/supervisor/supervisor.o \
               $(BUILD)/testobj/src/supervisor/supervisor.o \
               $(BUILD)/asan/obj/src/supervisor/supervisor.o
$(SUP_GIT_OBJ): CFLAGS += -DGH_GIT_HASH='"$(GIT_HASH)"'
$(SUP_GIT_OBJ): ASAN_CFLAGS += -DGH_GIT_HASH='"$(GIT_HASH)"'
$(SUP_GIT_OBJ): $(GIT_STAMP)
$(GIT_STAMP): FORCE
	@mkdir -p $(@D)
	@echo '$(GIT_HASH)' | cmp -s - $@ || echo '$(GIT_HASH)' > $@

# ---- normal build ----
$(BUILD)/obj/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

$(LIB): $(OBJ)
	@mkdir -p $(@D)
	ar rcs $@ $^

# ---- test build (hooks enabled) ----
$(BUILD)/testobj/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(TEST_CPPFLAGS) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

$(TLIB): $(TOBJ)
	@mkdir -p $(@D)
	ar rcs $@ $^

$(BUILD)/tests/%: $(BUILD)/testobj/tests/%.o $(TLIB)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $< $(TLIB) $(LDLIBS) -o $@

# ---- sanitizer build ----
$(BUILD)/asan/obj/%.o: %.c
	@mkdir -p $(@D)
	$(ASAN_CC) $(TEST_CPPFLAGS) $(ASAN_CFLAGS) $(DEPFLAGS) -c $< -o $@

$(ASAN_LIB): $(ASAN_OBJ)
	@mkdir -p $(@D)
	ar rcs $@ $^

$(BUILD)/asan/tests/%: $(BUILD)/asan/obj/tests/%.o $(ASAN_LIB)
	@mkdir -p $(@D)
	$(ASAN_CC) $(ASAN_CFLAGS) $(ASAN_LDFLAGS) $< $(ASAN_LIB) $(LDLIBS) -o $@

# ---- product binaries (normal: product library; asan: asan library) ----
# $(1) = binary name (gh_x), $(2) = its main source file.
define BIN_RULES
$(BUILD)/bin/$(1): $(BUILD)/obj/$(2:.c=.o) $(LIB)
	@mkdir -p $$(@D)
	$(CC) $(CFLAGS) $$< $(LIB) $(LDLIBS) -o $$@

$(BUILD)/asan/bin/$(1): $(BUILD)/asan/obj/$(2:.c=.o) $(ASAN_LIB)
	@mkdir -p $$(@D)
	$$(ASAN_CC) $(ASAN_CFLAGS) $(ASAN_LDFLAGS) $$< $(ASAN_LIB) $(LDLIBS) -o $$@
endef
$(foreach s,$(BIN_SRC),$(eval $(call BIN_RULES,$(patsubst main_%.c,gh_%,$(notdir $(s))),$(s))))

# The operator CLI is also at build/greenhousectl (the name users type; B4).
# Same object and library as build/bin/gh_greenhousectl.
$(BUILD)/greenhousectl: $(BUILD)/obj/src/cli/main_greenhousectl.o $(LIB)
	$(CC) $(CFLAGS) $< $(LIB) $(LDLIBS) -o $@

# Keep test and binary objects (otherwise make treats them as intermediates
# and deletes them).
.SECONDARY: $(patsubst %.c,$(BUILD)/testobj/%.o,$(TEST_SRC)) \
            $(patsubst %.c,$(BUILD)/asan/obj/%.o,$(TEST_SRC)) \
            $(patsubst %.c,$(BUILD)/obj/%.o,$(BIN_SRC)) \
            $(patsubst %.c,$(BUILD)/asan/obj/%.o,$(BIN_SRC))

# ---- run targets ----
# Tests that exec a product binary find it from their own path
# (build/tests -> build/bin, build/asan/tests -> build/asan/bin).
test: $(TESTS) $(BINS)
	@set -e; for t in $(TESTS); do echo "== $$t"; $$t; done; \
	echo "== all $(words $(TESTS)) test binaries passed"

asan: $(ASAN_TESTS) $(ASAN_BINS)
	@echo "== sanitizer compiler: $(ASAN_CC)"
	@set -e; for t in $(ASAN_TESTS); do echo "== $$t (asan+ubsan)"; $$t; done; \
	echo "== all $(words $(ASAN_TESTS)) asan test binaries passed"

memcheck: $(TESTS) $(BINS)
	@set -e; for t in $(TESTS); do echo "== valgrind $$t"; $(VALGRIND) $$t; done; \
	echo "== all $(words $(TESTS)) test binaries clean under valgrind"

# 5-minute miniature soak: the real schedule's simulated timeline at speed 120
# (10 simulated h in 300 s wall), heartbeats every 10 s, then check_soak.py.
# Needs a clean, committed tree (run_soak.sh refuses otherwise). The run dir
# under /tmp is kept as evidence; its path is printed.
SOAK_MINI_COMPRESS := 120
SOAK_MINI_HOURS := 10
soakcheck: $(BINS)
	@set -e; d=$$(mktemp -d /tmp/gh-soak.XXXXXX); \
	echo "== soakcheck: miniature SIMULATED soak in $$d/run (about 5 min)"; \
	SOAK_COMPRESS=$(SOAK_MINI_COMPRESS) SOAK_HB_SEC=10 \
	    scripts/soak/run_soak.sh $$d/run $(SOAK_MINI_HOURS); \
	pid=$$(sed -n 's/^supervisor_pid=//p' $$d/run/soak_meta.txt); \
	limit=$$(( $(SOAK_MINI_HOURS) * 3600 / $(SOAK_MINI_COMPRESS) + 90 )); waited=0; \
	while [ -d /proc/$$pid ] && [ $$waited -lt $$limit ]; do \
	    sleep 10; waited=$$((waited + 10)); \
	    echo "== soakcheck: $$waited s: $$(tail -n 1 $$d/run/injections.log | cut -f 1,4,7)"; \
	done; \
	if [ -d /proc/$$pid ]; then \
	    echo "== soakcheck: supervisor $$pid still running after $$limit s: SIGTERM (check will fail)"; \
	    kill -TERM $$pid || true; sleep 15; \
	fi; \
	sleep 2; rc=0; python3 scripts/soak/check_soak.py $$d/run || rc=$$?; \
	echo "== soakcheck: report $$d/run/soak_report.md (rc=$$rc)"; exit $$rc

clean:
	rm -rf $(BUILD)

-include $(OBJ:.o=.d) $(TOBJ:.o=.d) $(ASAN_OBJ:.o=.d) \
         $(patsubst %.c,$(BUILD)/testobj/%.d,$(TEST_SRC)) \
         $(patsubst %.c,$(BUILD)/asan/obj/%.d,$(TEST_SRC)) \
         $(patsubst %.c,$(BUILD)/obj/%.d,$(BIN_SRC)) \
         $(patsubst %.c,$(BUILD)/asan/obj/%.d,$(BIN_SRC))
