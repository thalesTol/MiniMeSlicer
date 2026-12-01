---
name: minime-magnets
description: Add sealed magnet pockets to pieces in MiniMe (boards, storage cups, chess pieces, tiles) with the pause to drop the magnets in, support blockers inside the pockets and checks. Use when the user wants magnets in a model.
---

# Magnet pockets

## Sizes
- Pocket = magnet diameter + 0.3 mm, magnet height + 0.2 mm (8 x 3 mm magnet -> 8.3 x 3.2 mm).
- Skin over the pocket: 0.4 mm when the magnet must pull through it (board under tiles), 0.8-1.0 mm when nothing should
  show. Never less than 2 layers.
- Pockets in one plate share ONE pause: give them the same top height.

## Steps
1. Find the spots from data: `section` at the floor height of the cups / squares (cup centres = the centres of the holes in
   the outline), `profile` for floor heights. Never place from pictures.
2. `add_part` `type: negative`, `shape: cylinder`, `size_mm: [d, h]`, `bottom_z_mm` = skin top - skin - h. Many pockets: one
   `add_part` with `parts: [...]`, or `batch`.
3. `pocket_blockers` on the objects (or the plate): one support blocker per sealed pocket, so supports do not fill them.
4. The pause: the first layer that closes the pockets. Layer grid: with layer height h, the pocket top at T is closed by the
   layer that ends at the first multiple of h above T. `layer_gcode` `action: add_pause` with `height_mm` of that layer, on
   every plate with pockets. Pieces that finish below the pause height are not affected.
5. Check: `profile` with `heights_mm` at the pocket middle shows holes (count = pockets); slice the plate and
   `layer_gcode list` shows the pause; `slice_plates` support grams do not rise.

## Tell the user
- Polarity: all board / base magnets the same side up, the pieces' magnets the opposite way. Mark one face before.
- Push each magnet flat at the pause, then resume.
- Pieces with a variable layer height ignore the layer grid: `variable_layer_height` `get` / `reset` first.
