#!/usr/bin/env python3
"""Attach Warden HTTPS git auth from the current env to every generated step."""

import os
import sys
import yaml

GIT_KEYS = (
    "GIT_CONFIG_COUNT",
    "GIT_CONFIG_KEY_0",
    "GIT_CONFIG_VALUE_0",
    "GIT_CONFIG_KEY_1",
    "GIT_CONFIG_VALUE_1",
    "GIT_CONFIG_KEY_2",
    "GIT_CONFIG_VALUE_2",
)
WARDEN_SECRET = "X_PRIVATE_ACCESS_STAGING"


def inject(doc: dict, warden_env: list[dict[str, str]]) -> dict:
    for step in doc.get("steps") or []:
        if not isinstance(step, dict) or "command" not in step:
            continue

        secrets = step.get("secrets")
        if isinstance(secrets, list):
            if WARDEN_SECRET not in secrets:
                secrets.append(WARDEN_SECRET)
        elif isinstance(secrets, dict):
            secrets.setdefault(WARDEN_SECRET, WARDEN_SECRET)
        else:
            step["secrets"] = {WARDEN_SECRET: WARDEN_SECRET}

        plugins = step.setdefault("plugins", [])
        k8s = next(
            (
                p["kubernetes"]
                for p in plugins
                if isinstance(p, dict) and "kubernetes" in p
            ),
            None,
        )
        if k8s is None:
            k8s = {}
            plugins.append({"kubernetes": k8s})

        containers = k8s.setdefault("podSpecPatch", {}).setdefault("containers", [])
        for cname in ("checkout", "container-0"):
            container = next(
                (
                    c
                    for c in containers
                    if isinstance(c, dict) and c.get("name") == cname
                ),
                None,
            )
            if container is None:
                container = {"name": cname}
                containers.append(container)
            env_list = container.setdefault("env", [])
            existing = {e.get("name") for e in env_list if isinstance(e, dict)}
            env_list.extend(
                dict(item) for item in warden_env if item["name"] not in existing
            )

    return doc


def main() -> None:
    if len(sys.argv) != 2:
        sys.exit(f"usage: {sys.argv[0]} <pipeline.yml>")
    path = sys.argv[1]
    warden_env = [{"name": k, "value": os.environ[k]} for k in GIT_KEYS]
    with open(path, encoding="utf-8") as f:
        doc = yaml.safe_load(f)
    inject(doc, warden_env)
    with open(path, "w", encoding="utf-8") as f:
        yaml.safe_dump(doc, f, sort_keys=False)


if __name__ == "__main__":
    main()
