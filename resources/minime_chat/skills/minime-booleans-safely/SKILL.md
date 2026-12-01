---
name: minime-booleans-safely
description: When and how to bake holes or join parts into real meshes in MiniMe (boolean tool) without losing pockets, crashing or cutting nothing. Use before any boolean / bake / union / subtract request, or when a hole "does not show".
---

# Booleans without surprises

- Default: DO NOT bake. A negative part cuts when slicing exactly like a baked hole; `section`, `profile` and
  `check_plate` already subtract negative parts, so checks work without baking. Bake only when the user wants an STL with
  the holes, or a part must really be one mesh.
- Never bake sealed pockets (magnets, nuts): keep them as negative parts. A full `bake_holes` on a piece with pockets can make
  them vanish.
- `boolean` refuses (and changes nothing) when a mesh is open or the result makes no sense (bigger after subtract, nothing
  cut, open result). Then: `repair_object` and try once more; if it refuses again, keep the negative part.
- One piece at a time: boolean, then `profile` on that piece at the cut's heights (the area must drop), then the next piece.
- After a crash recovery: `get_scene` `summary: true` and `profile` on every piece that was being baked; a half-done bake
  shows as a solid area where the hollow should be. Re-add the negative part rather than baking again.
