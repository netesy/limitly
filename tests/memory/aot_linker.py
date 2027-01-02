#!/usr/bin/env python3
"""Link test executables with the same sanitizer runtime as their AOT archive."""
import os
import shlex
import subprocess
import sys

command = shlex.split(os.environ.get("CXX", "g++"))
sanitizers = os.environ.get("LYMAR_AOT_SANITIZERS", "")
if sanitizers:
    command.append("-fsanitize=" + sanitizers)
if os.name == "nt":
    sys.exit(subprocess.call(command + sys.argv[1:]))
else:
    os.execvp(command[0], command + sys.argv[1:])
