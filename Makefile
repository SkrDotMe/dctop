CC     ?= cc
CFLAGS ?= -O2
PREFIX ?= /usr/local
MANDIR ?= $(PREFIX)/share/man

ALL_CFLAGS = -std=gnu11 -Wall -Wextra $(CFLAGS)

dctop: dctop.c dckit.h
	$(CC) $(CPPFLAGS) $(ALL_CFLAGS) $(LDFLAGS) -o $@ dctop.c

# One file that runs on any distribution with the same architecture.
static: CFLAGS += -static
static: clean dctop

debug: CFLAGS = -O1 -g -fsanitize=address,undefined
debug: clean dctop

install: dctop
	install -Dm755 dctop $(DESTDIR)$(PREFIX)/bin/dctop
	install -Dm644 dctop.1 $(DESTDIR)$(MANDIR)/man1/dctop.1

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/dctop $(DESTDIR)$(MANDIR)/man1/dctop.1

clean:
	rm -f dctop

.PHONY: static debug install uninstall clean
