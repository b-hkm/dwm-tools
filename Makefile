# dwmfm   - a tiny file manager for dwm
# viewer  - PNG/JPEG image viewer (GLFW + GLEW + libpng + libjpeg)

PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
MANDIR ?= $(PREFIX)/share/man/man1
CFLAGS ?= -Wall -Wextra -O2
LDFLAGS ?=

VIEWER_PKGS   = glew glfw3 libpng libjpeg
VIEWER_CFLAGS = $(shell pkg-config --cflags $(VIEWER_PKGS))
VIEWER_LIBS   = $(shell pkg-config --libs $(VIEWER_PKGS)) -lm

all: dwmfm viewer

dwmfm: dwmfm.c
	$(CC) $(CFLAGS) -o $@ dwmfm.c $(LDFLAGS)

viewer: main.c
	$(CC) $(CFLAGS) $(VIEWER_CFLAGS) -o $@ main.c $(VIEWER_LIBS) $(LDFLAGS)

clean:
	rm -f dwmfm viewer

install: dwmfm dwmfm.1 viewer viewer.1
	install -D dwmfm $(DESTDIR)$(BINDIR)/dwmfm
	install -D -m 644 dwmfm.1 $(DESTDIR)$(MANDIR)/dwmfm.1
	install -D viewer $(DESTDIR)$(BINDIR)/viewer
	install -D -m 644 viewer.1 $(DESTDIR)$(MANDIR)/viewer.1

.PHONY: all clean install
