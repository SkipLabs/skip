#!/usr/bin/env python3
"""Fake Vibe used by launcher tests; records arguments and environment."""

import json
import os
import sys

with open(os.environ["FAKE_VIBE_LOG"], "w") as log:
    json.dump({"argv": sys.argv[1:], "env": dict(os.environ)}, log)
