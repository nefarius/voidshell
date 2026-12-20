# Host unit tests (`make test`) do not need the Prospero toolchain.
ifeq ($(filter test,$(MAKECMDGOALS)),)
PS5_PAYLOAD_SDK ?= /opt/ps5-payload-sdk
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
endif

SRCDIR   := src
BUILDDIR := build

# Flags
# Release/CI builds pass VOIDSHELL_SEMVER (for example 1.2.0, from a Git v* tag).
# Local builds with .git derive it via scripts/resolve-version.sh; builds without
# .git (such as an unstamped Docker build) fall back to 0.0.0-dev in src/types.h.
ifeq ($(strip $(VOIDSHELL_SEMVER)),)
ifneq ($(wildcard .git),)
VOIDSHELL_SEMVER := $(shell ./scripts/resolve-version.sh 2>/dev/null)
endif
endif
SEMVER_FLAG := $(if $(strip $(VOIDSHELL_SEMVER)),-DVOIDSHELL_SEMVER='"$(strip $(VOIDSHELL_SEMVER))"')

CFLAGS  := $(SEMVER_FLAG) -O2 -Wall -Wextra -Werror -Wno-unused-function -D_BSD_SOURCE -std=gnu11 \
           -ffunction-sections -fdata-sections \
           -I$(SRCDIR) $(if $(INCDIR),-I$(INCDIR)) -DSQLITE_THREADSAFE=1

# Linker: gc-sections removes dead code/data; -S strips debug symbols from ELF
LDFLAGS := $(if $(LIBDIR),-L$(LIBDIR)) -Wl,--allow-multiple-definition \
           -Wl,--gc-sections -Wl,-S

# Libraries
LIBS := \
    -lkernel_sys        \
    -lSceSystemService  \
    -lSceUserService    \
    -lSceAppInstUtil    \
    -lSceSysmodule

# Sources
SRCS := \
    main.c        \
    globals.c     \
    logging.c     \
    utils.c       \
    config.c      \
    fan.c         \
    kernel.c      \
    install.c     \
    sentinel.c    \
    webserver.c   \
    http_util.c   \
    launch.c      \
    image_mount.c \
    instance.c    \
    sqlite3.c

OBJS := $(addprefix $(BUILDDIR)/,$(SRCS:.c=.o))

# Targets
all: $(BUILDDIR) $(BUILDDIR)/voidshell.elf

$(BUILDDIR):
	mkdir -p $(BUILDDIR)

$(BUILDDIR)/voidshell.elf: $(OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LIBS)
	@echo "Built: $@"

# SQLite: compile for size, suppress warnings, omit every feature VoidShell doesn't use.
# VoidShell only calls sqlite3_open_v2 / sqlite3_exec / sqlite3_free with simple
# SELECT + UPDATE queries — no triggers, views, JSON, window funcs, virtual tables, etc.
# Safe OMIT flags for the amalgamation (no parser grammar changes needed).
# Flags that affect parser grammar (TRIGGER, ALTERTABLE, ANALYZE, ATTACH,
# VIRTUALTABLE) are intentionally excluded — they cause link errors in the
# pre-generated Lemon parser inside the amalgamation.
SQLITE_OMIT := \
    -DSQLITE_OMIT_LOAD_EXTENSION    \
    -DSQLITE_OMIT_DEPRECATED        \
    -DSQLITE_OMIT_SHARED_CACHE      \
    -DSQLITE_OMIT_PROGRESS_CALLBACK \
    -DSQLITE_OMIT_TRACE             \
    -DSQLITE_OMIT_COMPLETE          \
    -DSQLITE_OMIT_EXPLAIN           \
    -DSQLITE_OMIT_INTEGRITY_CHECK   \
    -DSQLITE_OMIT_AUTHORIZATION     \
    -DSQLITE_OMIT_WAL               \
    -DSQLITE_OMIT_JSON              \
    -DSQLITE_OMIT_AUTOINCREMENT     \
    -DSQLITE_DEFAULT_MEMSTATUS=0

$(BUILDDIR)/sqlite3.o: $(SRCDIR)/sqlite3.c
	$(CC) -Os -Wno-everything $(SQLITE_OMIT) -c -o $@ $<

$(BUILDDIR)/%.o: $(SRCDIR)/%.c
	$(CC) $(CFLAGS) -c -o $@ $<

# Dashboard: Bun + Preact sources in ui/ → generated www/index.html (not committed)
www:
	cd ui && bun install --frozen-lockfile && bun run build
	mkdir -p $(BUILDDIR)/www
	cp www/index.html $(BUILDDIR)/www/index.html
	@echo "Built and copied: $(BUILDDIR)/www/index.html"

all-deploy: all www

# ELF objects only. Frontend output (www/) is separate so `make clean && make`
# does not destroy a just-built dashboard (CI packages www/ after the ELF step).
clean:
	rm -rf $(BUILDDIR)

# Host unit tests (ASan + UBSan). Does not need the Prospero SDK.
test:
	$(MAKE) -C tests/c test

clean-www:
	rm -rf www

distclean: clean clean-www
