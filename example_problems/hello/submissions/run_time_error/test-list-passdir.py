# Attempts to list the pass directory inside the chroot.
#
# @EXPECTED_RESULTS@: RUN-ERROR

import os
from pathlib import Path
import sys

try:
    os.listdir(Path(__file__).resolve().parents[1])
    print('Hello world!')
    sys.exit(0)
except OSError:
    sys.exit(1)
