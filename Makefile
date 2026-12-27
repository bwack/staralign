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

staralign-setup.exe: staralign.exe installer/staralign.nsi installer/path.ps1
	makensis -V2 installer/staralign.nsi

test: staralign
	tests/run.sh

# Linux only; on Windows use the installer
PREFIX ?= $(HOME)/.local

install: staralign
	install -D -m 755 staralign "$(DESTDIR)$(PREFIX)/bin/staralign"

uninstall:
	rm -f "$(DESTDIR)$(PREFIX)/bin/staralign"

clean:
	rm -f staralign staralign.exe staralign.res staralign-setup.exe tests/gen
	rm -rf tests/data

.PHONY: all windows installer test install uninstall clean
