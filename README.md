# touch-render

A touch-first PDF and DjVu viewer for Alpine/GTK4 on the Nokia C01 Plus.
It is one frontend with two rendering engines:

- **MuPDF** (`libmupdf`) for PDF;
- **DjVuLibre** (`libdjvulibre`) for `.djvu`/`.djv`.

It is not a fork of either engine; it links the system libraries. The app renders
pages in one background worker, prefetches neighbouring pages into a small cache,
and keeps page, zoom and rotation state per file under
`~/.local/state/touch-render/<sha1>`.

Controls: `◀ ▶ − + ⟳` at the bottom, page-number panel by tapping the counter,
`Page_Down`/`Page_Up` and `+`/`-` keys; the Sxmo app shade has only **Rotate**.
No conversion to PDF is used for DjVu.

## Build

Alpine 3.25 armv7 (or any Alpine with GTK4, MuPDF and DjVuLibre dev packages):

```sh
apk add build-base gtk4.0-dev mupdf-dev djvulibre-dev pkgconf
make
sudo make install
```

## Licence

`touch-render` is AGPL-3.0 (see `LICENSE`). Third-party notices for MuPDF
(AGPL-3.0-or-later) and DjVuLibre (GPL-2.0-or-later; Alpine metadata says
GPL-2.0-only) are in `THIRD-PARTY-NOTICES.md`; GPL-2.0 text is in
`COPYING.GPL-2.0`.
