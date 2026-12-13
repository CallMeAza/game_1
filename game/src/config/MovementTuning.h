#pragma once

// Movement pathfinding + animation knobs.
//
// Values marked CHOSEN had no equivalent in the project and were picked to
// feel consistent with the existing hop/physics tuning; edit here, rebuild,
// look.

namespace Tuning::Movement
{
    // ── Gap jump pathfinding ────────────────────────────────────────────────
    // Minimum unit jump stat needed to clear a two-tile gap.
    constexpr int kGapJumpMinStat = 3;
    // Movement points charged for a gap-jump edge (spans two tiles).
    constexpr int kGapJumpCost = 2; // CHOSEN
    // Highest allowed MID top (tile height) above the origin, in height
    // levels. A wall higher than this cannot be jumped over.
    constexpr int kGapJumpMaxMidRise = 1; // CHOSEN
    // Whether an enemy standing on the MID tile cancels the jump. Allies never
    // block it.
    constexpr bool kEnemyOnMidBlocksJump = true; // CHOSEN

    // ── Walking playback ───────────────────────────────────────────────────
    // Duration of each tile traversed while walking.
    constexpr float kWalkDuration = 0.15f;

    // ── Jump/Climb playback (asymmetric arc, with prep/recovery) ───────────
    // A Climb/GapJump segment plays in three phases (timings below):
    //   1. prep     — the unit stands still on the takeoff tile;
    //   2. flight   — the arc: it leaves the ground, reaches a peak, lands;
    //   3. recovery — the unit stands still on the landing tile.
    //
    // During the flight the rendered height is composed of two terms:
    //     ground(p) = lerp(takeoffHeight, landingHeight, horizontal(p))
    //     height(p) = ground(p) + jumpHeight * arc(p)
    // where p goes 0 → 1 across the flight. `horizontal` is
    // p^kJumpLandingSpeedShare, so the unit eases out of the takeoff but keeps
    // forward momentum and touches down on a slope instead of dropping
    // vertically. `arc` is the airborne hump (0 → 1 → 0); it peaks at
    // `1 - kJumpDescentFraction`.
    //
    // Air time as a multiple of the time it takes to walk one flat tile
    // (kWalkDuration): 1.5 means the leap is airborne for 150% of a walk. Height
    // and span do NOT add air time, so jumping onto a higher tile or across a
    // two-tile gap stays snappy instead of slowing down. The prep/recovery
    // pauses below are added on top of this flight.
    constexpr float kJumpWalkTimeFactor = 1.5f;
    // Peak clearance above the interpolated ground, in height levels
    // (1.0 = one full tile height above the ground line).
    constexpr float kJumpArcHeight = 1.0f;
    // Extra peak clearance per level of elevation difference, so a taller leap
    // clears a taller ledge.
    constexpr float kJumpArcHeightPerLevel = 0.15f;
    // Share of the flight spent coming down from the peak (0..1):
    //   0.50 = symmetric semicircle: rise 50%, fall 50%.
    //   0.25 = the descent covers half the horizontal path it used to: the unit
    //          rides the hump until 75% of the flight, then drops onto the
    //          landing tile. Lower = shorter/steeper fall, higher = longer and
    //          gentler. The peak sits at `1 - this` of the flight time.
    constexpr float kJumpDescentFraction = 0.25f;
    // Horizontal speed at touchdown, as a multiple of the average horizontal
    // speed over the flight. It shapes how the distance is spread along the
    // arc (horizontal = p^this):
    //   1.0 = constant speed (diagonal takeoff and landing);
    //   2.0 = eases out of the takeoff and arrives at 2x average speed, so the
    //         unit touches down while still moving forward instead of dropping
    //         vertically — the default;
    //   >2  = slower float over the gap, faster dive onto the tile.
    // Together with kJumpDescentFraction this sets the landing angle: the
    // vertical speed at touchdown is proportional to 1 / kJumpDescentFraction
    // and the horizontal speed to kJumpLandingSpeedShare, so raise either one
    // to make the landing flatter, or lower both to make it steeper.
    constexpr float kJumpLandingSpeedShare = 2.0f;
    // Brief pause at the takeoff tile before launching (seconds): the unit
    // plants itself next to the ledge before leaping.
    constexpr float kJumpPrepDuration = 0.06f;
    // Brief pause after landing to recompose (seconds).
    constexpr float kJumpRecoveryDuration = 0.06f;

    // ── Drop playback (quarter circle, with prep/recovery) ─────────────────
    // A Drop segment plays as: prep at the ledge → quarter-circle step-off →
    // recovery on the landing tile. During the flight the horizontal travel is
    // sin(90°·p) (fast off the edge, stopped at the tile) and the vertical
    // travel is 1 - cos(90°·p) (level at the ledge, accelerating downward), so
    // the unit steps off the edge and then drops vertically onto the tile.
    // Base duration of a drop. Kept close to walking speed so stepping down
    // never feels like the unit is crawling.
    constexpr float kDropBaseDuration = 0.18f;
    // Additional duration per level fallen.
    constexpr float kDropDurationPerLevel = 0.03f;
    // Brief pause at the ledge before stepping off (seconds).
    constexpr float kDropPrepDuration = 0.05f;
    // Brief pause after landing (seconds).
    constexpr float kDropRecoveryDuration = 0.05f;
}
