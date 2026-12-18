#!/usr/bin/env python3
"""Call a Kairn MCP tool from the shell (for devs, CI and smoke tests).

  tools/mcp_call.py status
  tools/mcp_call.py run '{"code": "world.list()"}'
  tools/mcp_call.py look '{"width": 512}' --image out.jpg
  tools/mcp_call.py --list
"""
import argparse
import base64
import json
import sys
import urllib.request


def rpc(url, method, params=None, id_=1):
    body = {"jsonrpc": "2.0", "id": id_, "method": method}
    if params is not None:
        body["params"] = params
    req = urllib.request.Request(url, json.dumps(body).encode(), {
        "Content-Type": "application/json",
        "Accept": "application/json, text/event-stream",
    })
    with urllib.request.urlopen(req, timeout=30) as r:
        return json.loads(r.read())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("tool", nargs="?")
    ap.add_argument("args", nargs="?", default="{}")
    ap.add_argument("--url", default=None)
    ap.add_argument("--port", type=int, default=7777, help="the engine's MCP port (a second engine: --port 7778)")
    ap.add_argument("--image", help="write returned image here")
    ap.add_argument("--list", action="store_true")
    a = ap.parse_args()
    if a.url is None:
        a.url = f"http://127.0.0.1:{a.port}/mcp"

    init = rpc(a.url, "initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                     "clientInfo": {"name": "mcp_call", "version": "0"}})
    if "error" in init:
        sys.exit(f"initialize failed: {init['error']}")
    if a.list or not a.tool:
        for t in rpc(a.url, "tools/list")["result"]["tools"]:
            print(f"{t['name']}: {t['description']}")
        return
    res = rpc(a.url, "tools/call", {"name": a.tool, "arguments": json.loads(a.args)})
    if "error" in res:
        sys.exit(f"error: {res['error']['message']}")
    result = res["result"]
    for c in result["content"]:
        if c["type"] == "text":
            print(c["text"])
        elif c["type"] == "image":
            raw = base64.b64decode(c["data"])
            if a.image:
                open(a.image, "wb").write(raw)
                print(f"[image {c['mimeType']} {len(raw)} bytes -> {a.image}]")
            else:
                print(f"[image {c['mimeType']} {len(raw)} bytes; pass --image FILE to save]")
    sys.exit(1 if result.get("isError") else 0)


if __name__ == "__main__":
    main()
