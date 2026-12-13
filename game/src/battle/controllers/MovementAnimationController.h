#pragma once

#include "battle/map/MoveSegment.h"
#include "config/MovementTuning.h"
#include "engine/math/Vec2.h"

#include <cstddef>
#include <functional>
#include <vector>

class Unit;

// Plays back a committed move as typed tile-to-tile segments:
//
//   WalkFlat   — plain glide, no vertical motion.
//   Climb      — a short pause at the takeoff tile, then an asymmetric arc
//                (airborne for `kJumpWalkTimeFactor` × a flat-tile walk,
//                independent of height): the sprite rises until
//                `1 - kJumpDescentFraction` of the flight and comes down over
//                the rest. Horizontal travel eases out of the takeoff but keeps
//                momentum, so the unit touches down while still moving forward
//                instead of dropping vertically. Then a short pause on the
//                destination to recompose. The apex clears the higher tile.
//   GapJump    — the same arc over a two-tile span (one segment, same air time).
//   Drop       — a short pause at the ledge, then a quarter circle: the unit
//                drifts horizontally off the edge while gravity takes over, so
//                it settles vertically onto the destination tile, then pauses.
//                A drop is a fall, not a jump.
//
// Purely visual — the unit's logical position/occupancy is committed by the
// caller BEFORE playback starts. This class only tracks an interpolated tile
// position + elevation for rendering, and fires a completion callback on
// arrival. Elevation is in the same "tile height" units GameTile::height uses.
class MovementAnimationController
{
public:
    // segments must be non-empty and heights must be segments.size() + 1,
    // aligned node-for-node: heights[i] is the height of segments[i].from and
    // heights.back() is the height of the final .to.
    void begin(Unit *unit, std::vector<MoveSegment> segments, std::vector<int> heights,
               std::function<void()> onComplete);

    void update(float dt);

    [[nodiscard]] bool isAnimating() const { return m_unit != nullptr; }
    [[nodiscard]] Unit *animatingUnit() const { return m_unit; }

    // Fractional tile-space position. Project with Camera::tileToScreen
    // (Vec2f overload). Walking is linear; jumps ease out of the takeoff and
    // still move forward at touchdown (no vertical drop); drops step off the
    // ledge first (quarter circle) and then hold their horizontal position
    // while they fall.
    [[nodiscard]] Vec2f getVisualTilePos() const;

    // Fractional tile-space position the camera should follow. Identical to
    // the sprite's ground track.
    [[nodiscard]] Vec2f getCameraFollowTilePos() const;

    // Effective elevation in tile-height units, including the jump arc.
    [[nodiscard]] float getVisualHeight() const;

    // Base elevation with the jump arc removed (drops follow the fall). The
    // camera follows this so the jump arc remains visible instead of being
    // cancelled by the view.
    [[nodiscard]] float getCameraHeight() const;

private:
    [[nodiscard]] const MoveSegment &currentSegment() const { return m_segments[m_index]; }
    [[nodiscard]] int fromHeight() const { return m_heights[m_index]; }
    [[nodiscard]] int toHeight() const { return m_heights[m_index + 1]; }
    [[nodiscard]] float currentSegmentDuration() const;
    [[nodiscard]] float segmentProgress() const;
    void finish();

    Unit *m_unit = nullptr;
    std::vector<MoveSegment> m_segments;
    std::vector<int> m_heights;
    std::size_t m_index = 0;
    float m_segmentElapsed = 0.0f;
    std::function<void()> m_onComplete;
};
