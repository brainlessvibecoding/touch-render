CC ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -Wall -Wextra
CFLAGS += $(shell $(PKG_CONFIG) --cflags gtk4) -I/usr/include/mupdf -I/usr/include/libdjvu
LDLIBS += $(shell $(PKG_CONFIG) --libs gtk4) -lmupdf -ldjvulibre -lm -lpthread

all: touch-render

touch-render: touch-render.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS) $(LDLIBS)

install: touch-render
	install -Dm755 touch-render $(DESTDIR)/usr/local/bin/touch-render
	install -Dm644 touch-render.desktop $(DESTDIR)/usr/share/applications/touch-render.desktop

clean:
	rm -f touch-render

.PHONY: all install clean
