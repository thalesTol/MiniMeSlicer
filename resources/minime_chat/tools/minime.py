# MiniMe Slicer: a small client for MiniMe's tool bridge, for the chat's scripts (see the minime-scripting skill).
# It finds the bridge's address in the chat folder's minime-mcp.json (MiniMe writes it), else uses 127.0.0.1:13700.
import json
import os
import time
import urllib.request


class ToolError(RuntimeError):
    """A MiniMe tool refused or failed; the message says why."""


def _url():
    here = os.path.dirname(os.path.abspath(__file__))
    for path in (os.path.join(here, "..", "minime-mcp.json"), os.path.join(os.getcwd(), "minime-mcp.json")):
        try:
            with open(path, encoding="utf-8") as f:
                return json.load(f)["mcpServers"]["minime"]["url"]
        except (OSError, KeyError, ValueError):
            pass
    return "http://127.0.0.1:13700/mcp"


URL = _url()


def call(tool, args=None, timeout=900):
    """Runs one MiniMe tool and returns its answer (JSON). Raises ToolError when the tool refuses."""
    body = json.dumps({"jsonrpc": "2.0", "id": 1, "method": "tools/call",
                       "params": {"name": tool, "arguments": args or {}}}).encode("utf-8")
    req = urllib.request.Request(URL, data=body, headers={"Content-Type": "application/json",
                                                          "Accept": "application/json, text/event-stream"})
    last = None
    for attempt in range(3):
        try:
            text = urllib.request.urlopen(req, timeout=timeout).read().decode("utf-8")
            break
        except OSError as e:  # MiniMe busy or restarting
            last = e
            time.sleep(2)
    else:
        raise ToolError("MiniMe did not answer: %s" % last)
    if text.startswith("event:") or "data:" in text[:40]:
        text = [line[5:] for line in text.splitlines() if line.startswith("data:")][0]
    msg = json.loads(text)
    if "error" in msg:
        raise ToolError(msg["error"].get("message", "error"))
    result = msg["result"]
    parts = [c.get("text", "") for c in result.get("content", []) if c.get("type") == "text"]
    if result.get("isError"):
        raise ToolError(" ".join(parts))
    try:
        return json.loads(parts[0]) if parts else {}
    except ValueError:
        return {"text": " ".join(parts)}


def area(obj, z):
    """The printed area (mm2) of an object at a height, negative parts subtracted."""
    p = call("profile", {"object": obj, "heights_mm": [z]})
    return p["profile"][0]["area_mm2"]


def slice_plates(plates=None):
    """Slices plates (default all) and returns one row per plate (time, grams, warnings); waits until done."""
    rows, left = [], plates
    while True:
        r = call("slice_plates", {"plates": left} if left is not None else {})
        rows += r.get("plates", [])
        nxt = r.get("not_sliced_yet")
        if not nxt:
            return rows
        left = nxt["plates"]


def objects(plate=None):
    """The scene summary's objects, optionally of one plate."""
    args = {"summary": True}
    if plate is not None:
        args["plate"] = plate
    return call("get_scene", args)["objects"]
