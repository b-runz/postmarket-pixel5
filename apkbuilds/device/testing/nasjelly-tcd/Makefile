# SPDX-License-Identifier: MIT
# nasjelly-tcd Makefile.
#
# The APKBUILD build() invokes this inside the pmbootstrap chroot with explicit
# cross-toolchain overrides. WHY not abuild's $CC: for pmb:cross-native,
# pmbootstrap exports CC=<aarch64 triple>-gcc, and NO such cross-gcc exists in
# this frozen-feed chroot (same reason the linux-google-redfin APKBUILD drives
# clang via LLVM=1 directly). We use the pinned clang23 + lld23 with an
# extracted aarch64 musl sysroot instead:
#
#   make CC="clang --target=aarch64-linux-musl --sysroot=$SRC/sysroot" \
#        CFLAGS="-O2 -std=c11 -Wall -Wextra" LDFLAGS="-static" all
#
# Static musl linking is deliberate: hermetic appliance binary, no dependence
# on the rootfs musl loader version (musl statically links cleanly).
# A plain NATIVE host build is also supported for smoke/syntax work only:
#
#   make native
#
PREFIX  ?= /usr
BINDIR  ?= $(PREFIX)/bin
CC      ?= cc
CFLAGS  ?= -O2 -std=c11 -Wall -Wextra
LDFLAGS ?=
LDLIBS  ?=
BIN     := nasjelly-tcd
OBJS    := nj_wire.o nasjelly-tcd.o

all: $(BIN)

$(BIN): $(OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

nj_wire.o: nj_wire.c nj_wire.h
nasjelly-tcd.o: nasjelly-tcd.c nj_wire.h

# Host-side convenience target (development smoke tests ONLY; never shipped):
native:
	$(MAKE) CC=cc CFLAGS="-O1 -std=c11 -Wall -Wextra" LDLIBS="-pthread" all

install: $(BIN)
	install -Dm755 $(BIN) $(DESTDIR)$(BINDIR)/$(BIN)

clean:
	rm -f $(OBJS) $(BIN)

.PHONY: all clean install native
