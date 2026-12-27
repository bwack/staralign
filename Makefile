CFLAGS ?= -O3 -march=native -ffast-math -Wall -Wextra
# -ffast-math would break isnan()
CFLAGS += -fno-finite-math-only -fopenmp

staralign: staralign.c timeline.h tui.h
	$(CC) $(CFLAGS) -o $@ $< -lm

# everything: Linux program, Windows program and installer
all: staralign staralign.exe staralign-setup.exe

WINCC   ?= x86_64-w64-mingw32-gcc
WINDRES ?= x86_64-w64-mingw32-windres
# no -march=native: the .exe should run on other PCs too
WINFLAGS = -O3 -ffast-math -fno-finite-math-only -fopenmp -static -Wall -Wextra \
           -D_FILE_OFFSET_BITS=64

windows: staralign.exe

staralign.exe: staralign.c timeline.h tui.h win32.h staralign.rc staralign.manifest
	$(WINDRES) staralign.rc -O coff -o staralign.res
	$(WINCC) $(WINFLAGS) -o $@ staralign.c staralign.res -lm

installer: staralign-setup.exe

staralign-setup.exe: staralign.exe installer/staralign.nsi installer/path.ps1 LICENSE THIRD-PARTY.txt
	makensis -V2 -DVERSION=$(VERSION) installer/staralign.nsi

test: staralign
	tests/run.sh

# notices for the MinGW-w64 runtime that is linked into the .exe
THIRD-PARTY.txt:
	cp /usr/share/doc/mingw-w64-x86-64-dev/copyright $@

# files to attach to a GitHub release; the version comes from staralign.c
VERSION := $(shell sed -n 's/^\#define VERSION "\(.*\)"/\1/p' staralign.c)
LINUXPKG = staralign-$(VERSION)-linux-x86_64

# static and without -march=native, so that it runs on other machines
release: staralign-setup.exe
	rm -rf dist && mkdir -p dist/$(LINUXPKG)
	$(CC) -O3 -ffast-math -fno-finite-math-only -fopenmp -static -s -Wall -Wextra \
	    -o dist/$(LINUXPKG)/staralign staralign.c -lm
	cp LICENSE README.md dist/$(LINUXPKG)/
	tar -C dist --owner=0 --group=0 -czf dist/$(LINUXPKG).tar.gz $(LINUXPKG)
	rm -rf dist/$(LINUXPKG)
	cp staralign-setup.exe dist/staralign-$(VERSION)-windows-setup.exe
	cd dist && sha256sum staralign-* > SHA256SUMS

# Linux only; on Windows use the installer
PREFIX ?= $(HOME)/.local

install: staralign
	install -D -m 755 staralign "$(DESTDIR)$(PREFIX)/bin/staralign"

uninstall:
	rm -f "$(DESTDIR)$(PREFIX)/bin/staralign"

clean:
	rm -f staralign staralign.exe staralign.res staralign-setup.exe tests/gen THIRD-PARTY.txt
	rm -rf tests/data dist

.PHONY: all windows installer release test install uninstall clean
