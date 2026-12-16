CC      ?= cc
CFLAGS  ?= -O2
PREFIX  ?= /usr/local

ALL_CFLAGS  = -std=gnu11 -Wall -Wextra -fstack-protector-strong $(CFLAGS)
ALL_LDFLAGS = -Wl,-z,relro,-z,now -Wl,--as-needed $(LDFLAGS)
LDLIBS     += -lssl -lcrypto

dctick: dctick.c
	$(CC) $(CPPFLAGS) $(ALL_CFLAGS) $(ALL_LDFLAGS) -o $@ $< $(LDLIBS)

debug: CFLAGS = -O1 -g -fsanitize=address,undefined
debug: clean dctick

install: dctick
	install -Dm755 dctick $(DESTDIR)$(PREFIX)/bin/dctick

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/dctick

clean:
	rm -f dctick

.PHONY: debug install uninstall clean
