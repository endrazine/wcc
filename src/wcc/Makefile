#
# This file is part of the Witchcraft Compiler Collection
# Copyright 2016-2026 Jonathan Brossard
#
# Homepage: https://github.com/endrazine/wcc/
#
# This file is licensed under MIT License.
#

# Note:
# You will need to provide your own 32b static library for libbfd if you
# want to cross compile to 32b intel from amd64. Simply installing
# the 32b library on top of a 64b system breaks ubuntu.
#
# Note that the 64bits version of wcc generates 64b ELF files,
# while the 32bits version generates 32b ELF files.
# So there is a point in having both. Cross compiling to
# other architectures (eg ARM) seems pointless : the 32b intel
# version can process 32b ARM, and the 64b version process AARCH64.
#
# Compiling natively on ARM or other architectures should work provided
# capstone and libbfd are installed on the system.
#

# libsframe split out of binutils in 2.40; older binutils (e.g. Debian
# bullseye 2.35, buster 2.31) have none, and libbfd.a there doesn't need it.
# When libbfd.a does need sframe_*, supply libsframe: prefer the static
# archive, then the -dev shared lib, then the versioned runtime .so by path
# (new-binutils hosts without libsframe-dev, e.g. sparc64 on debian-ports).
SFRAME_MA := $(shell $(CC) -print-multiarch 2>/dev/null)
SFRAMELIB := $(shell \
  t=$$(mktemp -d 2>/dev/null || echo /tmp); echo 'int main(void){return 0;}' > $$t/sf.c; \
  if   $(CC) -fpie -pie $$t/sf.c -l:libsframe.a -o $$t/sf 2>/dev/null; then echo -l:libsframe.a; \
  elif $(CC) -fpie -pie $$t/sf.c -lsframe       -o $$t/sf 2>/dev/null; then echo -lsframe; \
  else so=$$(ls /usr/lib/$(SFRAME_MA)/libsframe.so.* /usr/lib/libsframe.so.* 2>/dev/null | head -n1); \
       if [ -n "$$so" ] && $(CC) $$t/sf.c "$$so" -o $$t/sf 2>/dev/null; then echo "$$so"; fi; \
  fi; rm -f $$t/sf.c $$t/sf 2>/dev/null)

# libbfd gained zstd-compressed-section support in binutils 2.40; older
# libbfd.a (e.g. buster 2.31) doesn't reference zstd. Link -lzstd only when
# available, mirroring SFRAMELIB above, so hosts without libzstd still build.
ZSTDLIB := $(shell \
  t=$$(mktemp -d 2>/dev/null || echo /tmp); echo 'int main(void){return 0;}' > $$t/zs.c; \
  if   $(CC) -fpie -pie $$t/zs.c -l:libzstd.a -o $$t/zs 2>/dev/null; then echo -l:libzstd.a; \
  elif $(CC) -fpie -pie $$t/zs.c -lzstd       -o $$t/zs 2>/dev/null; then echo -lzstd; \
  fi; rm -f $$t/zs.c $$t/zs 2>/dev/null)

WCC_PIE :=
ifneq (,$(findstring hppa,$(shell $(CC) -dumpmachine)))
WCC_PIE := -no-pie      # PA-RISC: static libsframe.a's DPREL21L reloc is PIE-hostile;
endif                   # binutils ICEs linking it into a PIE. wcc needn't be a PIE.

CFLAGS := -W -Wall -Wno-discarded-qualifiers -Wno-int-conversion -Wno-unused-parameter -Wno-unused-function -Wno-unused-result -fpie -pie -fPIC -g3 -ggdb -I../../include  -I./include/sflib/ -I./include -I../../include/  -Wno-incompatible-pointer-types  -fstack-protector-all -Wl,-z,relro,-z,now -DPACKAGE -DPACKAGE_VERSION -rdynamic  -O0 -ggdb -g3 -lbfd
#-D_FORTIFY_SOURCE=2 -O2

WCC :=  ./wcc
FILE := file

all::
	$(CC) $(CFLAGS) $(WCC_PIE) wcc.c -o wcc -l:libbfd.a $(SFRAMELIB) -lz -ldl -liberty $(ZSTDLIB) -lelf $(ELF_EXTRA_LIBS) -lcapstone
#	$(CC) $(CFLAGS) -m32 -Wl,-rpath /home/jonathan/solution-exp/unlinking/awareness/self/wcc/src/wcc/lib32/  wcc.c -o wcc32 -lelf $(ELF_EXTRA_LIBS) ./lib32/libbfd-2.24-system.so ./lib32/libcapstone.so.3

	cp wcc ../../bin/  || :
#	cp wcc32 ../../bin/

test::
	$(WCC) /bin/ls -o ./ls.o -c
	$(CC) ./ls.o -o ./ls.so -shared -g3 -ggdb -O0 -lselinux -lc
	$(FILE) ls.so
clean:
	rm -f wcc a.out wcc.o core wcc32 ls.o ls.so

install:
	cp wcc $(DESTDIR)/usr/bin/wcc || :
#	cp wcc32 $(DESTDIR)/usr/bin/wcc32 || :

uninstall:
	rm $(DESTDIR)/usr/bin/wcc -f
#	rm $(DESTDIR)/usr/bin/wcc32 -f
