CC      ?= cc
CFLAGS  ?= -O2
CFLAGS  += -Wall -Wextra -std=gnu11
LDLIBS  := $(shell pkg-config --libs libsolv libsolvext libcurl 2>/dev/null || echo -lsolvext -lsolv -lcurl)
CFLAGS  += $(shell pkg-config --cflags libsolv libsolvext libcurl 2>/dev/null)

PREFIX  ?= /usr/local

minipkg: minipkg.c
        $(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

install: minipkg
        install -Dm755 minipkg $(DESTDIR)$(PREFIX)/bin/minipkg

clean:
        rm -f minipkg

.PHONY: install clean
