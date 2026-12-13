CC ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -Wall -Wextra
CFLAGS += $(shell $(PKG_CONFIG) --cflags gtk4) -I/usr/include/mupdf
LDLIBS += $(shell $(PKG_CONFIG) --libs gtk4) -lmupdf -lm -lpthread

all: c01-pdf-touch

c01-pdf-touch: c01-pdf-touch.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS) $(LDLIBS)

install: c01-pdf-touch
	install -Dm755 c01-pdf-touch $(DESTDIR)/usr/local/bin/c01-pdf-touch

clean:
	rm -f c01-pdf-touch

.PHONY: all install clean
