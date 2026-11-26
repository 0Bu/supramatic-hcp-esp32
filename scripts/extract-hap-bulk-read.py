#!/usr/bin/env python3
"""Extract the pinned SDK callback for host fixtures, preserving its license notice."""
from pathlib import Path
import sys

source = Path(sys.argv[1]).read_text()
start = source.index("static int hap_serv_def_bulk_read_cb(")
brace = source.index("{", start)
end, depth = brace + 1, 1
while depth:
    if source[end] == "{":
        depth += 1
    elif source[end] == "}":
        depth -= 1
    end += 1
Path(sys.argv[2]).write_text(source[: source.index("*/") + 2] + "\n" + source[start:end] + "\n")
