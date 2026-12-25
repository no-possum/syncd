#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Syncd's API needs no library: it is one JSON object per line on a unix socket.
This prints the daemon status, then every event as it happens."""
import json
import socket

sock = socket.socket(socket.AF_UNIX)
sock.connect("/run/syncd/api.sock")
lines = sock.makefile("rw", encoding="utf-8", newline="\n")


def call(method, **params):
    lines.write(json.dumps({"jsonrpc": "2.0", "id": 1, "method": method, "params": params}) + "\n")
    lines.flush()
    while True:
        message = json.loads(lines.readline())
        if "id" in message:  # anything without an id is an event
            if "error" in message:
                raise RuntimeError(message["error"]["data"]["code"] + ": " + message["error"]["message"])
            return message["result"]


print(call("syncd.hello", client="watch.py", api="1"))
print(call("syncd.status"))
call("events.subscribe", topics=["*"])
for line in lines:
    event = json.loads(line)["params"]
    print(event["topic"], event.get("device", ""), event["data"])
