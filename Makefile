# Makefile — feather (`ftr`), the Peacock OS package manager.
#
# Plain make, no autotools, no CMake. Mirrors pacman's
# src/pacman/Makefile.am style at a high level: flat, readable, one
# target per concern. Phases 4 / 6 add dependencies (a TOML parser,
# a signature lib); for the phase 2 skeleton no external libs are
# linked.
#
# Common targets:
#
#   make build     — compile src/*.c into ./ftr (statically linked)
#   make clean     — remove build artifacts
#   make install   — install ftr into $(DESTDIR)$(BINDIR)
#   make test      — run the smoke test in tests/
#
# Override PREFIX / DESTDIR per the usual conventions:
#
#   make install PREFIX=/usr DESTDIR=/tmp/stage

PREFIX  ?= /usr
BINDIR  ?= $(PREFIX)/bin
DESTDIR ?=

CC      ?= cc
CSTD    ?= -std=c99
WARNS   := -Wall -Wextra -Werror -pedantic
CFLAGS  ?= -O2
CFLAGS  += $(CSTD) $(WARNS)
# The release version lives in ./VERSION and is compiled in, so
# `ftr --version` can never drift from the package version again.
VERSION := $(shell cat VERSION 2>/dev/null || echo unknown)
CFLAGS  += -DFTR_VERSION='"$(VERSION)"'
LDFLAGS ?= -static

SRC := \
	src/main.c \
	src/cmd_install.c \
	src/cmd_remove.c \
	src/cmd_sync.c \
	src/cmd_upgrade.c \
	src/cmd_search.c \
	src/cmd_info.c \
	src/cmd_list.c \
	src/cmd_files.c \
	src/cmd_flavor.c \
	src/cmd_index.c \
	src/cmd_key.c \
	src/keyring.c \
	src/manifest.c \
	src/install.c \
	src/resolve.c \
	src/db.c \
	src/util.c \
	src/repo.c \
	src/verify.c \
	src/randombytes.c

OBJ := $(SRC:.c=.o)

# Vendored single-file libraries. Kept byte-identical (or near-so)
# to upstream so resync stays a `cp`. Compiled through dedicated rules
# rather than the generic src/%.o rule so future upstream syncs that
# trip a new warning can be waived here without polluting the global
# CFLAGS for first-party code.
VENDOR_OBJ := \
	src/vendor/toml.o \
	src/vendor/sha256.o \
	src/vendor/tweetnacl.o

# Per-file warning waivers for TweetNaCl's 2014 snapshot. Two
# diagnostics fire under our strict CFLAGS; both are stylistic and
# scoped to the vendored code, never to first-party sources.
# -Wno-unknown-warning-option first so clang/zig ignores the GCC-only
# -Wno-unterminated-string-initialization (and GCC silently accepts the
# unknown -Wno-*), keeping the static zig-cc cross build portable.
TWEETNACL_WAIVERS := \
	-Wno-unknown-warning-option \
	-Wno-sign-compare \
	-Wno-unterminated-string-initialization

BIN := ftr
AGENT_BIN := ftr-agent
CLIENT_BIN := peacock-install

AGENT_OBJ := src/agent.o src/protocol.o src/util.o
CLIENT_OBJ := src/client.o src/protocol.o

.PHONY: all build clean install test

all: build

build: $(BIN) $(AGENT_BIN) $(CLIENT_BIN)

$(BIN): $(OBJ) $(VENDOR_OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJ) $(VENDOR_OBJ)

$(AGENT_BIN): $(AGENT_OBJ) src/vendor/toml.o
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(AGENT_OBJ) src/vendor/toml.o

$(CLIENT_BIN): $(CLIENT_OBJ) src/vendor/toml.o
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(CLIENT_OBJ) src/vendor/toml.o

src/%.o: src/%.c
	$(CC) $(CFLAGS) -Isrc -Isrc/vendor -c -o $@ $<

src/vendor/toml.o: src/vendor/toml.c src/vendor/toml.h
	$(CC) $(CFLAGS) -Isrc/vendor -c -o $@ $<

src/vendor/sha256.o: src/vendor/sha256.c src/vendor/sha256.h
	$(CC) $(CFLAGS) -Isrc/vendor -c -o $@ $<

src/vendor/tweetnacl.o: src/vendor/tweetnacl.c src/vendor/tweetnacl.h
	$(CC) $(CFLAGS) $(TWEETNACL_WAIVERS) -Isrc/vendor -c -o $@ $<

# --- auxiliary build artifacts ---------------------------------------------
# tools/gen-keypair wraps TweetNaCl's crypto_sign_keypair() with a
# deterministic, seed-driven randombytes() so tests can stamp out
# reproducible minisign keypairs without depending on a system
# `minisign` binary. tools/ftr-sign signs an arbitrary file with such
# a keypair. Neither is part of the default build nor installed by
# `make install`; the deterministic randombytes() defined inside each
# tool intentionally shadows the production /dev/urandom-backed one,
# which is why src/randombytes.o is NOT linked here.
TOOL_LINK_OBJ := src/verify.o src/util.o $(VENDOR_OBJ)

tools/gen-keypair: tools/gen-keypair.c $(TOOL_LINK_OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -Isrc -Isrc/vendor -o $@ \
	    tools/gen-keypair.c $(TOOL_LINK_OBJ)

tools/ftr-sign: tools/ftr-sign.c $(TOOL_LINK_OBJ) src/randombytes.o
	$(CC) $(CFLAGS) $(LDFLAGS) -Isrc -Isrc/vendor -o $@ \
	    tools/ftr-sign.c $(TOOL_LINK_OBJ) src/randombytes.o

clean:
	rm -f $(BIN) $(AGENT_BIN) $(CLIENT_BIN) *.o src/*.o src/vendor/*.o \
	    tools/gen-keypair tools/ftr-sign

install: build
	install -d "$(DESTDIR)$(BINDIR)"
	install -m 0755 $(BIN) "$(DESTDIR)$(BINDIR)/$(BIN)"
	install -m 0755 $(AGENT_BIN) "$(DESTDIR)$(BINDIR)/$(AGENT_BIN)"
	install -m 0755 $(CLIENT_BIN) "$(DESTDIR)$(BINDIR)/$(CLIENT_BIN)"

test: build tools/gen-keypair tools/ftr-sign
	./tests/smoke_help.sh
	./tests/phase4_local_install.sh
	./tests/phase4c_symlink_guard.sh
	./tests/phase4b_repo.sh
	./tests/phase6_signed_repo.sh
	./tests/phase7_resolve.sh
	./tests/phase8_gpg.sh
	./tests/phase9_index.sh
	./tests/phase11_name_prefix.sh
	./tests/phase12_root_relative_db.sh
	./tests/phase13_flavor.sh
	./tests/phase14_list_identity.sh
	./tests/phase15_atomic_copy.sh
	./tests/agent_basic.sh
