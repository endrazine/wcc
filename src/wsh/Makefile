#
# This file is part of the Witchcraft Compiler Collection
# Copyright 2016-2026 Jonathan Brossard
#
# Homepage: https://github.com/endrazine/wcc/
#
# This file is licensed under MIT License.
#

# librustdemangle fetches rustc-demangle from crates.io at build time. On a
# host that cannot reach crates.io (NAT/offline), set WCC_NO_RUST=1: skip
# cargo and link a stub rust_demangle() instead. The Rust demangler only
# prettifies Rust symbol names and is not needed for the SAL benchmark.
ifeq ($(WCC_NO_RUST),)
RUST_OBJ  := ./librustdemangle/target/release/librust_demangle.a
RUST_PREP := cd librustdemangle && cargo build --release
else
RUST_OBJ  := rust_demangle_stub.o
RUST_PREP := printf '__attribute__((weak)) char *rust_demangle(const char *s){ extern char *strdup(const char*); return s ? strdup(s) : (char*)0; }\n' > rust_demangle_stub.c && $(CC) $(CFLAGS) -c rust_demangle_stub.c -o rust_demangle_stub.o
endif

# libiberty (binutils) provides cplus_demangle() for C++ symbol prettification.
# It ships with binutils-dev on Linux but is absent from *BSD / Solaris base.
# Mirror the WCC_NO_RUST pattern: off-Linux link a weak cplus_demangle() stub
# (demangling is cosmetic; the SAL oracle never needs it) in place of -liberty.
unameS := $(shell uname -s)
# musl Linux (Alpine) has no binutils libiberty and (per install-wcc.sh)
# builds no standalone wld binary, so treat it like *BSD/Solaris for both the
# libiberty link and the wld self-relink below. glibc Linux: IS_MUSL empty ->
# "$(unameS)$(IS_MUSL)" == "Linux" -> behaves exactly as before.
IS_MUSL := $(shell [ "$(unameS)" = Linux ] && { [ -f /etc/alpine-release ] || $(CC) -dumpmachine 2>/dev/null | grep -q musl; } && echo 1)
ifeq ($(unameS)$(IS_MUSL),Linux)
IBERTY      := -liberty
IBERTY_PREP := true
else
IBERTY      := cplus_demangle_stub.o
IBERTY_PREP := printf '__attribute__((weak)) char *cplus_demangle(const char *m,int o){(void)m;(void)o;return (char*)0;}\n' > cplus_demangle_stub.c && $(CC) -c cplus_demangle_stub.c -o cplus_demangle_stub.o
endif

# Math library: prefer the platform libm; fall back to the bundled openlibm
# only if the toolchain genuinely cannot link -lm. Decided by a link test
# (robust to multiarch paths / linker scripts), mirroring wcc's SFRAMELIB probe.
MATHLIB := $(shell printf 'extern double sin(double);int main(void){return (int)sin(0.0);}\n' > .wsh_mathtest.c; if $(CC) .wsh_mathtest.c -lm -o .wsh_mathtest.bin >/dev/null 2>&1; then echo -lm; else echo BUNDLED; fi; rm -f .wsh_mathtest.c .wsh_mathtest.bin)
ifeq ($(MATHLIB),BUNDLED)
MATHLIB := ./openlibm/libopenlibm.a
NEED_OPENLIBM := 1
endif

# libdl: a separate library on Linux (glibc <2.34) and FreeBSD, but folded
# into libc on OpenBSD (which ships no -ldl). Probe for it, like MATHLIB.
DL := $(shell printf 'int main(void){return 0;}\n' > .wsh_dltest.c; if $(CC) .wsh_dltest.c -ldl -o .wsh_dltest.bin >/dev/null 2>&1; then echo -ldl; fi; rm -f .wsh_dltest.c .wsh_dltest.bin)

OBJLIB := ./lua/src/liblua.a $(MATHLIB) $(RUST_OBJ)

ifeq ($(shell uname -s),SunOS)
# Solaris ld rejects GNU -rdynamic / -Wl,-E; -Wl,-z,now gives eager binding and
# the dynamic symbol table is exported by default, so reflection still works.
CFLAGS := -W -Wall -Wextra -O0 -ggdb -g3 -Wno-unused-but-set-variable -Wno-unused-parameter -Wno-incompatible-pointer-types -Wno-int-conversion -I./include -I../../include/ -I./lua/src -Wl,-z,now
else
CFLAGS := -rdynamic -W -Wall -Wextra -O0 -ggdb -g3 -Wno-unused-but-set-variable -Wno-unused-parameter -Wno-incompatible-pointer-types -Wno-int-conversion -I./include -rdynamic -I../../include/ -I./lua/src -Wl,-E -Wl,-z,now
endif
#OBJLIB := ./luajit-2.0/src/libluajit.a ./openlibm/libopenlibm.a

unamem := $(shell uname -m)

ifeq ($(unamem), x86_64)
CFLAGS += -masm=intel
endif

# The custom linker script is Linux-only: DragonFly also reports uname -m
# 'x86_64' (FreeBSD/OpenBSD say 'amd64' and already skip it), but its default
# ld.gold cannot parse script.lds. wsh links fine without it on the BSDs, so
# gate WLINK on Linux x86_64 specifically.
ifeq ($(unamem)-$(unameS), x86_64-Linux)
WLINK	= -Wl,-T -Wl,script.lds
else
WLINK	=
endif

# musl sysroot for header symlinks
MUSL_SYSROOT := /usr/include/x86_64-linux-musl

all::
	$(RUST_PREP)
	$(IBERTY_PREP)
	@if [ -n "$(NEED_OPENLIBM)" ]; then cd openlibm && make CFLAGS="-fpie -fPIC"; else echo "== system libm (-lm): skipping openlibm build"; fi
	cd lua/src && make liblua.a CFLAGS="-fpie -fPIC"
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) wsh.c -o wsh.o -c -fpie -fPIC -ldl -lreadline
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) wshmain.c -o wshmain.o -c -fpie -fPIC -ldl -lreadline
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) helper.c -o helper.o -c -fpie -fPIC
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) linenoise/linenoise.c -o linenoise.o -c -fpie -fPIC
	$(CC) $(CFLAGS) wsh.o helper.o linenoise.o -shared -fPIC -o libwitch.so
	ar cr libwitch.a wsh.o helper.o linenoise.o
	$(CC) $(CFLAGS) elfloader64.c -o elfloader64.o -c
	$(CC) $(CFLAGS) disasm.c -o disasm.o -c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) ../wld/wld.o disasm.o elfloader64.o wsh.o helper.o linenoise.o wshmain.o -o wsh $(WLINK) $(IBERTY) $(OBJLIB) $(DL) -lcapstone
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) ../wld/wld.o disasm.o elfloader64.o wsh.o helper.o linenoise.o wshmain.o -o wsh-`uname -m` $(WLINK) $(IBERTY) -lcapstone $(OBJLIB) $(DL) -Wl,-rpath=/tmp/wsh/`uname -m`/,-rpath=/tmp/wsh/,-rpath=.
	cp wsh libwsh.so
ifeq ($(unameS)$(IS_MUSL),Linux)
	../wld/wld -l libwsh.so
else
	@echo "== $(unameS): skipping wld self-relink of libwsh.so (wld binary not built off-Linux)"
endif
	cp wsh ../../bin/

# ---------------------------------------------------------------
# static-musl: fully static binary linked against musl libc
#
# Requires: musl-tools (apt install musl-tools)
# Run 'make musl-sysroot' once to set up header symlinks.
# ---------------------------------------------------------------

MUSL_OBJLIB := ./lua/src/liblua.a ./openlibm/libopenlibm.a ./librustdemangle/target/release/librust_demangle.a

musl-sysroot::
	@echo "=== Creating musl sysroot symlinks (requires sudo) ==="
	@# Kernel UAPI headers (libc-agnostic)
	sudo ln -sfn /usr/include/linux $(MUSL_SYSROOT)/linux
	sudo ln -sfn /usr/include/x86_64-linux-gnu/asm $(MUSL_SYSROOT)/asm
	sudo ln -sfn /usr/include/asm-generic $(MUSL_SYSROOT)/asm-generic
	@# Library headers (standalone, no glibc dependency)
	sudo ln -sfn /usr/include/libelf.h $(MUSL_SYSROOT)/libelf.h
	sudo ln -sfn /usr/include/gelf.h $(MUSL_SYSROOT)/gelf.h
	sudo ln -sfn /usr/include/elfutils $(MUSL_SYSROOT)/elfutils
	sudo ln -sfn /usr/include/capstone $(MUSL_SYSROOT)/capstone
	@echo "=== musl sysroot ready ==="

static-musl:: musl-sysroot
	@# --- dependencies ---
	cd librustdemangle && cargo build --release
	cd openlibm && make CFLAGS="-fpie -fPIC"
	cd lua && make clean && make -C src all CC=musl-gcc MYCFLAGS="-fpie -fPIC" MYLIBS=""
	@# --- compile all .o with musl-gcc ---
	musl-gcc $(CFLAGS) wsh.c -o wsh.o -c -fpie -fPIC
	musl-gcc $(CFLAGS) wshmain.c -o wshmain.o -c -fpie -fPIC
	musl-gcc $(CFLAGS) helper.c -o helper.o -c -fpie -fPIC
	musl-gcc $(CFLAGS) linenoise/linenoise.c -o linenoise.o -c -fpie -fPIC
	musl-gcc $(CFLAGS) elfloader64.c -o elfloader64.o -c
	musl-gcc $(CFLAGS) disasm.c -o disasm.o -c
	musl-gcc $(CFLAGS) ../wld/wld.c -o wld_musl.o -c -fpie -fPIC
	musl-gcc musl_shims.c -o musl_shims.o -c
	@# --- link ---
	musl-gcc -no-pie $(CFLAGS) \
		wld_musl.o disasm.o elfloader64.o wsh.o helper.o linenoise.o wshmain.o musl_shims.o \
		-o wsh-static-musl-`uname -m` \
		$(WLINK) \
		/usr/lib/x86_64-linux-gnu/libiberty.a \
		$(MUSL_OBJLIB) \
		-static \
		/usr/lib/x86_64-linux-gnu/libcapstone.a
	@echo "=== wsh-static-musl-`uname -m` built ==="
	@file wsh-static-musl-`uname -m`

# Fully static build. Not needed for the SAL benchmark, and glibc static
# linking is fragile per-arch (libdl merge on <2.34; IFUNC hidden symbols
# such as __strcmp_ppc on ppc64le). Build it explicitly with `make static`.
static:: all
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) ../wld/wld.o disasm.o elfloader64.o wsh.o helper.o linenoise.o wshmain.o -o wsh-static-`uname -m` $(WLINK) -liberty $(OBJLIB) -static -lcapstone -ldl

test:
	cd tests && make

clean::
	rm wsh elfloader64.o helper.o wsh.o wshmain.o libwitch.so libwitch.a linenoise.o learnwitch.log libwsh.so wsh-* disasm.o wld_musl.o musl_shims.o -f
	cd openlibm && make clean
	cd lua && make clean
	cd tests && make clean
	cd librustdemangle && rm -rf target && rm -f Cargo.lock
deepclean:
	cd openlibm && make clean
	cd lua && make clean
	make clean

install::
	mkdir -p $(DESTDIR)/usr/share/wcc/
	cp -r ./scripts $(DESTDIR)/usr/share/wcc/
	cp wsh $(DESTDIR)/usr/bin/wsh || :
	cp libwsh.so $(DESTDIR)/lib/x86_64-linux-gnu/  || :
uninstall::
	rm -rf $(DESTDIR)/usr/share/wcc/
	rm -f $(DESTDIR)/usr/bin/wsh
	rm -f $(DESTDIR)/lib/x86_64-linux-gnu/libwsh.so

binfmt:
	sudo update-binfmts --install wsh /usr/bin/wsh --extension wsh

