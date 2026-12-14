# Third-party notices

`touch-render` is licensed under the GNU Affero General Public License, version 3
(see `LICENSE`).

It uses these libraries dynamically from the system:

- **MuPDF (fitz)** — Artifex Software, Inc. and contributors.
  License: GNU AGPL v3 or later (`AGPL-3.0-or-later`).
  Source: https://github.com/ArtifexSoftware/mupdf
  The AGPL text is in `LICENSE`.
- **DjVuLibre** — Leon Bottou, Yann Le Cun and contributors.
  License: GNU GPL v2 or later (`GPL-2.0-or-later`; the Alpine package metadata
  says `GPL-2.0-only`, upstream since 3.5.19 allows GPL v2 or any later version).
  Source: https://sourceforge.net/projects/djvulibre/
  The GPL v2 text is in `COPYING.GPL-2.0`.
- **GTK 4, GLib, Cairo** — dynamically linked system libraries; their own
  licenses (LGPL-2.1-or-later and others) apply. They are not bundled here.

The app links `libmupdf` and `libdjvulibre`; no third-party source is modified or
bundled in this repository.
