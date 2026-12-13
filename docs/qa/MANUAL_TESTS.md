# Tests needing feedback

Mark each successful check with `[x]`. If something fails, leave it unchecked
and describe what happened when you send feedback.

## Battle opening

- [ ] Start the tutorial: it fades in on the map center, pans smoothly to the
      first actor, then shows the controls tip without a camera blink.
- [ ] Deploy a unit far from the unit that will act first, then start battle.
      The camera starts from the last deployment view without jumping or flashing.
- [ ] The opening has a short pause, a "Battle!" banner during the camera pan,
      and another short pause after the pan. Controls do not affect the battle
      until the opening finishes.
- [ ] When the first turn begins, the camera stays at the position reached by
      the opening pan, without a blink or sudden correction.
- [ ] Repeat on a small map and near a map edge; the actor centers and the
      opening does not jump.
- [ ] Resize the window during the opening pan; the camera settles correctly on
      the first unit in the new viewport without a jump at the first turn.
- [ ] Focus a unit on a small map and in a map corner: it centers on both axes,
      even when empty space becomes visible.
- [ ] Select an AoE with multiple targets, cycle rapidly with Q/E and cancel:
      the pan redirects immediately, then the cursor returns to the aim tile
      without a jump. Confirm and check caster and individual target beats.
- [ ] Aim a skill at a unit and confirm it: the view keeps the same vertical
      framing between aiming, the cast beat and the hit beats (no lift or drop
      when playback starts).
- [ ] Check both per-target effects and a single area-wide effect: target text
      appears one target at a time; repeated Q/E and Enter do not queue actions.

## Battle movement and action beats

- [ ] Walk up a height step: the unit pauses briefly at the ledge, jumps a
      quick arch (airborne for about 150% of a walk step) that peaks late and
      touches down while still moving forward (the landing is a slope, not a
      vertical drop), then pauses again. It clears the higher tile and lands
      exactly on it.
- [ ] Jump a two-tile gap and climb two height levels: both leaps take the same
      airborne time as a one-tile climb (they cover more ground, not more time)
      and do not drag.
- [ ] Step down a ledge: the unit pauses at the edge, drifts off it along a
      quarter circle, and settles vertically onto the destination tile, then
      pauses to recompose.
- [ ] Walk up or down several steps in a row: each jump/drop plays its pause
      and arc, and the path continues without snapping.
- [ ] Finish a player attack or skill: the camera eases back to the actor with
      no blink, teleport, or extra vertical dip.
- [ ] Let the enemy attack: the caster and target beats ease; nothing cuts.

## Battle unit inspection

- [ ] Inspect an injured unit that has spent MP: its current HP and MP match
      the battle display, rather than appearing full.
- [ ] Inspect a unit with equipment and an active status or temporary stat
      effect: its equipment, status and stats reflect its current battle state.
- [ ] Apply multiple buffs and debuffs: letter bubbles cycle above the unit
      (one second shown, half a second hidden), follow it while moving, and
      disappear during its attack or skill. Status names do not float; damage
      numbers still do. Bubbles disappear when effects expire or are removed.
- [ ] Inspect an enemy as well as an ally; their displayed stats do not receive
      race or gender bonuses twice.
