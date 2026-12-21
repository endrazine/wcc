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
# the 32b library on top of a 64b system using apt-get breaks ubuntu.
#
# Note that the 64b version and 32b versions alike can process
# any ELF (from any architecture/OS/endianness).
#

ifeq ($(shell uname -s),SunOS)
# Solaris libc has no __stack_chk_guard/_fail symbol for -fstack-protector-all
CFLAGS ?= -W -Wall -Wno-discarded-qualifiers -Wno-int-conversion -Wno-unused-parameter -Wno-unused-function -Wno-unused-result -fpie -pie -fPIC -g3 -ggdb -I../../include  -I./include/sflib/ -I./include -I../../include/  -Wno-incompatible-pointer-types  -fno-stack-protector -Wl,-z,relro,-z,now -DPACKAGE -DPACKAGE_VERSION -rdynamic -D_FORTIFY_SOURCE=2 -O2
else
CFLAGS ?= -W -Wall -Wno-discarded-qualifiers -Wno-int-conversion -Wno-unused-parameter -Wno-unused-function -Wno-unused-result -fpie -pie -fPIC -g3 -ggdb -I../../include  -I./include/sflib/ -I./include -I../../include/  -Wno-incompatible-pointer-types  -fstack-protector-all -Wl,-z,relro,-z,now -DPACKAGE -DPACKAGE_VERSION -rdynamic -D_FORTIFY_SOURCE=2 -O2
endif

# wld links libbfd + libiberty (binutils), present via binutils-dev on Linux but
# absent from *BSD / Solaris base. wld.o itself has no bfd/iberty references
# (wsh links it directly), so off-Linux we build the object only and skip the
# standalone wld binary.
unameS := $(shell uname -s)

all::
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) wld.c -o wld.o -c
ifeq ($(unameS),Linux)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) main.c wld.o -o wld -l:libbfd.a -lz -ldl -liberty $(BFD_EXTRA_LIBS)
#	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) main.c wld.o -o wld32 -lbfd -m32

	cp wld ../../bin/
else
	@echo "== $(unameS): built wld.o only (standalone wld needs libbfd/libiberty, not in *BSD/Solaris base); wsh links wld.o directly"
endif
#	cp wld32 ../../bin/
test:

clean:
	rm -f wld wld32 a.out wld.o

install:
	cp wld $(DESTDIR)/usr/bin/wld
#	cp wld32 $(DESTDIR)/usr/bin/wld32

uninstall:
	rm $(DESTDIR)/usr/bin/wld -f
#	rm $(DESTDIR)/usr/bin/wld32 -f
