#!/usr/bin/env python3
"""Fake Docker used by safe-run tests; never contacts a Docker daemon."""

import json
import os
import sys
import time

with open(os.environ["FAKE_DOCKER_LOG"], "a") as log:
    log.write(json.dumps(sys.argv[1:]) + "\n")
    log.flush()

if sys.argv[1] == "run":
    print("container-started", flush=True)
    time.sleep(60)
elif sys.argv[1] == "ps":
    print("fake-container-id")
