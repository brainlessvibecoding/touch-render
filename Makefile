CC ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -Wall -Wextra
CFLAGS += $(shell $(PKG_CONFIG) --cflags gtk4) -I/usr/include/mupdf
LDLIBS += $(shell $(PKG_CONFIG) --libs gtk4) -lmupdf -lm -lpthread

all: mupdf-touch

mupdf-touch: mupdf-touch.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS) $(LDLIBS)

install: mupdf-touch
	install -Dm755 mupdf-touch $(DESTDIR)/usr/local/bin/mupdf-touch

clean:
	rm -f mupdf-touch

.PHONY: all install clean
