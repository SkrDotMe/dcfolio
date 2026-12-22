CC      ?= cc
CFLAGS  ?= -O2
PREFIX  ?= /usr/local
MANDIR  ?= $(PREFIX)/share/man

ALL_CFLAGS  = -std=gnu11 -Wall -Wextra -fstack-protector-strong $(CFLAGS)
ALL_LDFLAGS = -Wl,-z,relro,-z,now -Wl,--as-needed $(LDFLAGS)
LDLIBS     += -lssl -lcrypto

dcfolio: dcfolio.c dckit.h
	$(CC) $(CPPFLAGS) $(ALL_CFLAGS) $(ALL_LDFLAGS) -o $@ $< $(LDLIBS)

debug: CFLAGS = -O1 -g -fsanitize=address,undefined
debug: clean dcfolio

install: dcfolio
	install -Dm755 dcfolio $(DESTDIR)$(PREFIX)/bin/dcfolio
	install -Dm644 dcfolio.1 $(DESTDIR)$(MANDIR)/man1/dcfolio.1
	install -Dm644 dcfolio.5 $(DESTDIR)$(MANDIR)/man5/dcfolio.5

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/dcfolio
	rm -f $(DESTDIR)$(MANDIR)/man1/dcfolio.1 $(DESTDIR)$(MANDIR)/man5/dcfolio.5

clean:
	rm -f dcfolio

.PHONY: debug install uninstall clean
