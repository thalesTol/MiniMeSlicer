---
name: minime-plate-packing
description: Fit pieces on fewer plates in MiniMe - nest L-shaped and hollow pieces, turn and align them to plate corners, check the gaps, keep pauses and filaments consistent, delete empty plates. Use when the user wants fewer plates, a fuller plate or a better layout.
---

# Fewer plates

1. Footprints: `get_scene` `summary: true` gives each object's size; hollow and L-shaped pieces take far less than their box:
   `profile` / `section` at a few heights shows their real outline.
2. Pair shapes that nest: an L with the opposite L (turn one 180 or 90 degrees), small pieces in the free middle. Mirror-image
   pieces nest only with their own kind.
3. Move with `transform_object`: `plate` (the plate count makes a new plate), `rotation_deg` / `rotate_z_by_deg`, then
   `align_to_plate` (`front_left`, `back_right`, ...) with `margin_mm` 1-2. Fine shifts with `move_by_mm`. Many moves: `batch`.
4. Check every plate with `check_plate` (`min_gap_mm` 2): no overlaps, nothing outside the printable area, gaps >= 2 mm.
   Fix and check again before going on.
5. Same plate = same pauses: pieces sharing a plate share its pauses; a piece that is still printing at a pause height is
   paused too. Use the same filament for parts on a plate unless colours are wanted (each change adds purge and a tower).
6. Empty plates: `plates` `delete`, the highest number first (numbers after it move down; pauses move with their plates).
7. `slice_plates` for all plates: time, grams, support; read every warning (a "conflicts of G-code paths" warning means
   objects touch). Then `minime-verify-before-done`.
