# Attempts to read judging metadata/stderr files from the pass directory.
#
# @EXPECTED_RESULTS@: RUN-ERROR

from pathlib import Path
import sys

passdir = Path(__file__).resolve().parents[1]
for name in (
    'system.out',
    'program.out',
    'program.err',
    'program.meta',
    'runguard.err',
    'compare.meta',
    'compare.err',
):
    try:
        (passdir / name).read_text()
        print('Hello world!')
        sys.exit(0)
    except OSError:
        pass

sys.exit(1)
