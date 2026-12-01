---
name: minime-scripting
description: The rare case where a MiniMe job needs a Python script (many measurements combined, geometry math) - use the ready helper tools/minime.py in the chat's folder instead of writing a client. Use only when no MiniMe tool or batch call does the job.
---

# Scripts, only when the tools cannot

First check the tools: `batch` (many calls in one request), the `objects` list on per-object tools, `slice_plates`,
`pocket_blockers`, `profile`, `check_plate`, `overhangs`, `get_scene` `summary`. They are faster and cheaper than scripts.

If a script is still needed, use the helper in this chat's folder (the working folder): `tools/minime.py`.

```python
import os, sys
sys.path.insert(0, os.path.join(os.getcwd(), "tools"))
import minime                      # finds MiniMe's address by itself

scene = minime.call("get_scene", {"summary": True})
area = minime.area("Bottom 1", 30.0)            # printed area at a height (holes subtracted)
rows = minime.slice_plates([0, 1])              # waits; one row per plate
try:
    minime.call("boolean", {...})
except minime.ToolError as e:                   # a refusal is text, not JSON
    print("refused:", e)
```

- `minime.call(tool, args)` returns the tool's answer as JSON; a tool error raises `minime.ToolError` with its message.
- Keep scripts short, print only the numbers you need, and run them with `python -I`.
