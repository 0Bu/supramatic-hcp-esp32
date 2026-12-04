#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Bundle the artwork into the firmware's single gzip-compressed UI."""

import base64
import gzip
import sys
from pathlib import Path


def main(output):
    www = Path(__file__).resolve().parents[1] / "main/www"
    page = (www / "ui.html").read_bytes()
    for name in (
        "door-graffiti.jpg",
        "door-graffiti-portrait.jpg",
        "garage-toolbar.png",
        "garage-workshop.jpg",
        "garage-workshop-portrait.jpg",
        "graffiti-wall.jpg",
        "popup-spray.webp",
        "pairing-lettering.png",
        "pairing-spray.png",
        "popup-config.webp",
        "popup-actions.webp",
        "wall-tag.webp",
    ):
        image_ref = f'"/{name}"'.encode()
        if page.count(image_ref) != 1:
            raise ValueError(f"Expected one UI reference to {name}")

        image = base64.b64encode((www / name).read_bytes())
        subtype = {".jpg": b"jpeg", ".png": b"png", ".webp": b"webp"}[Path(name).suffix]
        page = page.replace(image_ref, b'"data:image/' + subtype + b";base64," + image + b'"')
    with output.open("wb") as stream:
        with gzip.GzipFile(
            filename="", fileobj=stream, mode="wb", compresslevel=9, mtime=0
        ) as compressed:
            compressed.write(page)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
