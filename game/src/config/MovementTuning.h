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

    // ── Jump/Climb playback (semicircle-ish arc, with prep/recovery) ───────
    // Base air time; taller jumps stay airborne a little longer.
    constexpr float kHopDuration = 0.35f;
    constexpr float kHopDurationPerLevel = 0.05f;
    // Peak airborne clearance above the interpolated ground, in height levels.
    constexpr float kJumpArcHeight = 1.0f;
    // Extra peak clearance per level of elevation difference.
    constexpr float kJumpArcHeightPerLevel = 0.15f;
    // Brief pause at the takeoff tile before launching (seconds): the unit
    // plants itself next to the ledge before leaping.
    constexpr float kJumpPrepDuration = 0.06f;
    // Brief pause after landing to recompose (seconds).
    constexpr float kJumpRecoveryDuration = 0.06f;

    // ── Drop playback (quarter circle, with prep/recovery) ─────────────────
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
