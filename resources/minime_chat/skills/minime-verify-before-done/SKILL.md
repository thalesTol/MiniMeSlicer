---
name: minime-verify-before-done
description: The checks to run in MiniMe before telling the user a modeling or layout job is finished - scene integrity, hollows and holes, plate gaps, slice warnings, supports, pauses. Use before any "done" after changing objects, parts, plates or settings.
---

# Check before saying it is done

Run these, read the numbers, and only then report. If one fails, fix it or say plainly what is wrong.

1. `get_scene` `summary: true`:
   - no `integrity_warning` (parts sharing an id: ask the user to save and reopen the project);
   - `parts_with_mesh_errors`: `repair_object` those objects;
   - `holes_without_support_blocker` where supports are on: `pocket_blockers`;
   - `variable_layer_height` on objects that must follow the layer height or pauses.
2. Every changed piece: `profile` at the heights that matter (hollow parts show smaller areas and holes). Check ALL pieces of
   a kind, not one sample.
3. Every changed plate: `check_plate` (no overlaps, nothing outside, gaps >= 2 mm).
4. `slice_plates` (all changed plates). Read every warning: conflicts of G-code paths, floating regions, unsupported areas,
   objects too close. Compare grams with what you expect (a piece suddenly heavier = a hole lost, a slab added).
5. Pauses: `layer_gcode` `list` on each plate with magnets or inserts.
6. Colours: `layers` after slicing: the number of filament changes is what you planned.
7. Tell the user what you checked and with which numbers, what you could not check, and ask them to save (Ctrl+S).
