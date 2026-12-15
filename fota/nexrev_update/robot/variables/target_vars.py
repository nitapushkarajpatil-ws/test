"""Variables for tests/target: read from demo/demo.conf, so the robot tests and
demo/demo.sh use the same board, build machine and releases. As in demo.conf,
any of them can be overridden from the environment (TARGET=root@... robot ...)
or on the command line (robot --variable TARGET:root@...)."""

import os
import re
from pathlib import Path

CONF = Path(__file__).resolve().parents[2] / "demo" / "demo.conf"


def _parse(text):
    values = {}
    for line in text.splitlines():
        line = line.split("#", 1)[0].strip()
        # NAME=${NAME:-value}  or  NAME=value; several per line separated by ';'
        for part in filter(None, (p.strip() for p in line.split(";"))):
            m = re.fullmatch(r"([A-Z][A-Z0-9_]*)=(?:\$\{\1:-(.*)\}|(.*))", part)
            if m:
                name, value = m.group(1), m.group(2) if m.group(2) is not None else m.group(3)
                values[name] = os.environ.get(name, value.strip().strip("'\""))
    return values


def get_variables():
    return _parse(CONF.read_text())
