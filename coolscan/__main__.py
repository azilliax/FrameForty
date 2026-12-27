"""`python -m coolscan`: the command-line tool (see cli.py)."""
import sys

from .cli import main

sys.exit(main())
