"""Wrap CC/CXX with ccache when installed on PATH for fast incremental & branch builds."""

import os
import shutil

Import("env")

ccache = shutil.which("ccache") or ("/opt/homebrew/bin/ccache" if os.path.isfile("/opt/homebrew/bin/ccache") else None)
if ccache:
    # Wrap CCCOM/CXXCOM rather than CC/CXX so CMake scripts that invoke
    # `execute_process(COMMAND "${CC}" ...)` (e.g. ESP-IDF linker_script_generator.cmake)
    # still receive a single executable path in CC.
    for var in ("CCCOM", "CXXCOM"):
        cur = env.get(var, "")
        if cur and "ccache" not in str(cur):
            env.Replace(**{var: f"{ccache} {cur}"})
