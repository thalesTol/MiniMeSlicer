---
name: minime-split-for-printing
description: Turn a big model (a board, a display, a case) into printable pieces in MiniMe - cut it, hollow the middle, add connectors between pieces and lay the pieces out on few plates. Use when the user asks to separate, split, cut, hollow, or make a large model fit the printer.
---

# Split a model into printable pieces

Work in small steps and check each one with data. Never bake holes on these meshes unless the user asks: negative parts cut
when slicing all the same, and keeping them as cut-outs is what stays reliable after a crash recovery.

## 1. Look first
- `get_scene` with `summary: true` (big projects), then `get_scene` with `objects: [...]` for the pieces you work on.
- `profile` on the model (12 heights) and `section` at the interesting heights: where the core is solid, where the walls,
  cups, ledges are. `section` subtracts negative parts, so it shows what really prints.
- If the user placed cut planes or cubes to show where to cut, use exactly those positions.

## 2. Cut and split
- Flat horizontal cuts: `cut_object` (`keep`, `flip_upper`). Other cuts: the user's cut tool, or negative boxes / `hull`
  wedges as cutters, then `split_object` (`to: objects`) when the mesh has separate pieces.
- Name pieces clearly right away (`transform_object` `name`, e.g. "Bottom front-left").

## 3. Hollow the middle
- One negative box per piece (`add_part` `type: negative`), sized from `section` / `profile` data, not guessed.
- Leave a ledge for an inner board when needed (a second, smaller negative box below it), so it cannot fall through.
- Check: `profile` at 5-6 heights must show the hollow (area drops, `holes` > 0) on EVERY piece, not just one.

## 4. Connections between pieces
- Glue-in pins: square or round negative holes on both sides of each seam (pin size + 0.2-0.3 mm), plus a separate "Pins"
  object of loose pins standing up (no supports). Place holes only where `section` shows solid wall around them (2 mm+).
- Top / bottom pegs: a peg on the lower piece, a pocket 0.2-0.4 mm bigger in the upper one, away from the seams.
- Check every hole with `section` at its middle height: the hole shows as a hole in the outline.

## 5. Magnets, supports
- Magnets: follow the `minime-magnets` skill.
- Supports: `overhangs` on one piece of each kind; `pocket_blockers` for sealed pockets and pin tunnels.
- A model whose base floats on small feet: cut the bottom flat (`cut_object` keep upper, at the lowest full-area height from
  `profile`), never a slab copied from an outline.

## 6. Plates
- Follow the `minime-plate-packing` skill.

## 7. Before saying it is done
- Follow the `minime-verify-before-done` skill, then ask the user to save (Ctrl+S).
