"""Wrap CC/CXX with ccache when installed on PATH for fast incremental & branch builds."""

import os
import shutil

Import("env")

ccache = shutil.which("ccache") or ("/opt/homebrew/bin/ccache" if os.path.isfile("/opt/homebrew/bin/ccache") else None)
if ccache:
    for var in ("CC", "CXX"):
        cur = env.get(var, "")
        if cur and "ccache" not in str(cur):
            env.Replace(**{var: f"{ccache} {cur}"})
