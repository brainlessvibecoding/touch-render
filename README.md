# mupdf-touch

A touch-first PDF viewer for Alpine/GTK4 on the Nokia C01 Plus. It keeps the **MuPDF** renderer and replaces
MuPDF-GL's X11/GLFW interface with GTK4: a page is rendered by `libmupdf` into an RGBA pixmap and handed to GTK
as a `GdkTexture`, one worker thread renders in the background, and the next/previous pages are prefetched into
an eight-texture cache.

This is not a fork of MuPDF. It links the system `libmupdf`; MuPDF is AGPL-3.0, so this application is too.

## Build

Alpine 3.25 armv7 (or any Alpine with GTK4 and MuPDF dev packages):

```sh
apk add build-base gtk4.0-dev mupdf-dev pkgconf
make
sudo make install
```

Run `mupdf-touch FILE.pdf`; it opens fullscreen. Swipe left/right, tap the left/right third, or use
Left/Right/PageUp/PageDown to turn pages; pinch or the +/− buttons zoom the loaded texture without a re-render;
after a pinch, one-finger touch scrolling moves around the zoomed page (GtkScrolledWindow; no re-render); tap the page counter and use its numeric keypad to jump; Escape closes. It remembers the page and zoom per file under `$XDG_STATE_HOME/mupdf-touch`.

## CI

The workflow builds the binary in an `alpine:3.25` container under `docker run --platform linux/arm/v7` (QEMU), so the
artifact is armv7 rather than the runner's x86_64.

## Measured

On the Nokia C01 Plus, headless 720x1440, the 598-page JPX/JBIG2 scan `Licevoy svod. Bibl ist. 1.pdf`:

- original scan: blank at 2 s, full first frame by **4 s**;
- a JPEG copy of the same pages: **2 s**;
- `mutool` render alone: 2.74 s a page at 96 dpi.

The C path avoids `mutool`+PNG: MuPDF writes the pixmap straight into a GTK texture. Touch page turns use the
prefetched texture when it is ready.

## License

AGPL-3.0. See `LICENSE`. MuPDF is copyright Artifex Software; GTK is LGPL-2.1+.
