#include "battle/controllers/MovementAnimationController.h"

#include "engine/math/MathUtils.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <numbers>
#include <utility>

namespace
{
    constexpr float kPi = std::numbers::pi_v<float>;

    // One segment's playback is: a short pause at the takeoff tile, the flight
    // itself, then a short pause on the landing tile. All three phases are
    // expressed as fractions of the segment so the curves below stay in
    // normalized time.
    struct Flight
    {
        bool inFlight = false;
        float p = 0.0f; // 0..1 through the flight phase only
    };

    [[nodiscard]] float flightFraction(float prep, float recovery, float segmentDuration)
    {
        if (segmentDuration <= 0.0f)
            return 1.0f;
        return std::clamp(1.0f - (prep + recovery) / segmentDuration, 0.0f, 1.0f);
    }

    [[nodiscard]] Flight flightAt(float t, float prepFrac, float flightFrac, float recoveryFrac)
    {
        t = std::clamp(t, 0.0f, 1.0f);

        // Degenerate timing (prep/recovery ate the whole segment): treat the
        // whole segment as flight so playback still progresses.
        if (flightFrac <= 0.0f)
            return Flight{true, t};

        if (t < prepFrac)
            return Flight{false, 0.0f}; // waiting to take off
        if (t > 1.0f - recoveryFrac)
            return Flight{false, 1.0f}; // landed, recomposing

        return Flight{true, (t - prepFrac) / flightFrac};
    }

    // ────────────────────────────────────────────────────────────────────────
    // How a jump/climb trajectory is built
    // ────────────────────────────────────────────────────────────────────────
    // A segment is split into three phases of normalized time t in [0,1]:
    //   prep     t < prepFrac                — stand still on the takeoff tile
    //   flight   prepFrac .. 1-recoveryFrac  — p runs 0 → 1 across the flight
    //   recovery t > 1-recoveryFrac          — stand still on the landing tile
    //
    // Flight duration = kJumpWalkTimeFactor × kWalkDuration (MovementTuning.h),
    // i.e. 150% of a flat-tile walk, no matter how high the jump is or how wide
    // the gap. The prep/recovery pauses are added on top of that flight.
    //
    // Rendered height during the flight:
    //   ground(p) = lerp(takeoffHeight, landingHeight, jumpHorizontal(p))
    //   height(p) = ground(p) + jumpHeight * jumpVertical(p, descent)
    // where jumpHeight = kJumpArcHeight + kJumpArcHeightPerLevel * |level diff|
    // (see MovementTuning.h).
    //
    // jumpHorizontal is p^speedShare (Tuning::Movement::kJumpLandingSpeedShare).
    // The exponent distributes the horizontal distance over the flight:
    //   speedShare = 1 → constant speed;
    //   speedShare = 2 → eases out of the takeoff and arrives at 2x the average
    //                     speed, so the unit still moves forward at touchdown
    //                     (a diagonal landing, never a vertical drop);
    //   speedShare is also exactly the horizontal speed at touchdown relative
    //   to the average, which is the knob that flattens the landing.
    //
    // jumpVertical is the airborne hump, 0 → 1 → 0. It rises until the peak at
    // `1 - descent`, then comes down over the remaining `descent` share of the
    // flight. Each half is a quarter sine, so the takeoff and the landing are
    // vertical *relative to the ground*. `descent` is
    // Tuning::Movement::kJumpDescentFraction:
    //   0.5  → symmetric semicircle (sin(π·p));
    //   0.25 → short, steep settle onto the tile (the default).
    // The actual touchdown angle combines both: the vertical speed at landing
    // grows as 1/descent, while the horizontal speed is speedShare × average,
    // so raising either knob makes the landing flatter.
    [[nodiscard]] float jumpHorizontal(float p, float speedShare)
    {
        // 1 = constant speed; large values keep the distance late and dive in.
        const float k = std::clamp(speedShare, 1.0f, 6.0f);
        return std::pow(p, k);
    }

    [[nodiscard]] float jumpVertical(float p, float descentFraction)
    {
        // Clamp the knob so neither phase can vanish (no divide by zero and no
        // instant rise/fall if it is set to 0 or 1).
        const float descent = std::clamp(descentFraction, 0.05f, 0.95f);
        const float apex = 1.0f - descent;

        if (p <= apex)
            return std::sin((kPi * 0.5f) * (p / apex)); // rise: 0 → 1, vertical takeoff

        return std::cos((kPi * 0.5f) * ((p - apex) / descent)); // fall: 1 → 0, vertical landing
    }

    // Drop: a quarter circle. Horizontal travel is sin(π/2·p) (fastest at the
    // ledge, zero at the landing); vertical travel is 1−cos(π/2·p) (starts
    // level, accelerates downward). The unit steps off the edge and settles
    // vertically over the destination tile.
    [[nodiscard]] float dropHorizontal(float p) { return std::sin(p * (kPi * 0.5f)); }
    [[nodiscard]] float dropVertical(float p) { return 1.0f - std::cos(p * (kPi * 0.5f)); }
} // namespace

void MovementAnimationController::begin(
    Unit *unit,
    std::vector<MoveSegment> segments,
    std::vector<int> heights,
    std::function<void()> onComplete)
{
    // Heights holds one entry per tile boundary, so it must be segments + 1.
    // Bad input completes immediately so the caller's turn flow never stalls.
    if (!unit || segments.empty() || heights.size() != segments.size() + 1)
    {
        m_unit = nullptr;

        if (onComplete)
            onComplete();

        return;
    }

    m_unit = unit;
    m_segments = std::move(segments);
    m_heights = std::move(heights);
    m_index = 0;
    m_segmentElapsed = 0.0f;
    m_onComplete = std::move(onComplete);
}

float MovementAnimationController::currentSegmentDuration() const
{
    const MoveSegment &segment = currentSegment();

    switch (segment.kind)
    {
    case MoveSegmentKind::WalkFlat:
        return std::max(0.0001f, Tuning::Movement::kWalkDuration);

    case MoveSegmentKind::Climb:
    case MoveSegmentKind::GapJump:
    {
        // Air time is a fixed share of the time it takes to walk one flat
        // tile. Height and span deliberately do not add time, so a leap onto a
        // higher tile keeps the same snappy pace. Prep/recovery pauses are
        // added on top.
        const float flight =
            Tuning::Movement::kWalkDuration * Tuning::Movement::kJumpWalkTimeFactor;
        const float prep = Tuning::Movement::kJumpPrepDuration;
        const float recovery = Tuning::Movement::kJumpRecoveryDuration;

        return std::max(0.0001f, prep + flight + recovery);
    }

    case MoveSegmentKind::Drop:
    {
        // Drop time grows with vertical distance, plus prep/recovery pauses.
        const float perLevel =
            static_cast<float>(std::abs(toHeight() - fromHeight())) *
            Tuning::Movement::kDropDurationPerLevel;

        const float baseFlight = Tuning::Movement::kDropBaseDuration + perLevel;
        const float prep = Tuning::Movement::kDropPrepDuration;
        const float recovery = Tuning::Movement::kDropRecoveryDuration;

        return std::max(0.0001f, prep + baseFlight + recovery);
    }
    }

    return std::max(0.0001f, Tuning::Movement::kWalkDuration);
}

float MovementAnimationController::segmentProgress() const
{
    // Normalized 0..1 progress through the current segment.
    return std::clamp(
        m_segmentElapsed / currentSegmentDuration(),
        0.0f,
        1.0f);
}

void MovementAnimationController::update(float dt)
{
    if (!isAnimating())
        return;

    m_segmentElapsed += std::max(dt, 0.0f);

    // Carry leftover time into the next segment so a long frame doesn't
    // stretch the path.
    while (m_index < m_segments.size() &&
           m_segmentElapsed >= currentSegmentDuration())
    {
        m_segmentElapsed -= currentSegmentDuration();
        ++m_index;
    }

    if (m_index >= m_segments.size())
        finish();
}

Vec2f MovementAnimationController::getVisualTilePos() const
{
    if (m_segments.empty())
        return Vec2f{0.0f, 0.0f};

    // Idle or finished: rest on the last tile of the path.
    if (!isAnimating() || m_index >= m_segments.size())
    {
        const Vec2i &last = m_segments.back().to;

        return Vec2f{
            static_cast<float>(last.x),
            static_cast<float>(last.y)};
    }

    const MoveSegment &segment = currentSegment();
    const float t = segmentProgress();
    const float segDur = currentSegmentDuration();

    float progress;
    switch (segment.kind)
    {
    case MoveSegmentKind::Drop:
    {
        const Flight f = flightAt(t,
                                  Tuning::Movement::kDropPrepDuration / segDur,
                                  flightFraction(Tuning::Movement::kDropPrepDuration,
                                                 Tuning::Movement::kDropRecoveryDuration, segDur),
                                  Tuning::Movement::kDropRecoveryDuration / segDur);
        progress = f.inFlight ? dropHorizontal(f.p) : f.p;
        break;
    }
    case MoveSegmentKind::Climb:
    case MoveSegmentKind::GapJump:
    {
        const Flight f = flightAt(t,
                                  Tuning::Movement::kJumpPrepDuration / segDur,
                                  flightFraction(Tuning::Movement::kJumpPrepDuration,
                                                 Tuning::Movement::kJumpRecoveryDuration, segDur),
                                  Tuning::Movement::kJumpRecoveryDuration / segDur);
        progress = f.inFlight
                       ? jumpHorizontal(f.p, Tuning::Movement::kJumpLandingSpeedShare)
                       : f.p;
        break;
    }
    default:
        progress = t; // WalkFlat: linear
        break;
    }

    return Vec2f{
        lerp(
            static_cast<float>(segment.from.x),
            static_cast<float>(segment.to.x),
            progress),

        lerp(
            static_cast<float>(segment.from.y),
            static_cast<float>(segment.to.y),
            progress)};
}

Vec2f MovementAnimationController::getCameraFollowTilePos() const
{
    // The camera follows the same continuous ground track as the sprite,
    // including the short prep/recovery pauses, so the hand-off to the turn
    // focus lands on exactly the same point.
    return getVisualTilePos();
}

float MovementAnimationController::getVisualHeight() const
{
    if (m_segments.empty() || m_heights.empty())
        return 0.0f;

    // Idle or finished: rest at the final terrain elevation.
    if (!isAnimating() || m_index >= m_segments.size())
        return static_cast<float>(m_heights.back());

    const MoveSegment &segment = currentSegment();
    const float t = segmentProgress();
    const float segDur = currentSegmentDuration();

    const float y0 = static_cast<float>(fromHeight());
    const float y1 = static_cast<float>(toHeight());

    switch (segment.kind)
    {
    case MoveSegmentKind::WalkFlat:
        return y0;

    case MoveSegmentKind::Drop:
    {
        const Flight f = flightAt(
            t,
            Tuning::Movement::kDropPrepDuration / segDur,
            flightFraction(Tuning::Movement::kDropPrepDuration,
                           Tuning::Movement::kDropRecoveryDuration, segDur),
            Tuning::Movement::kDropRecoveryDuration / segDur);
        return lerp(y0, y1, f.inFlight ? dropVertical(f.p) : f.p);
    }

    case MoveSegmentKind::Climb:
    case MoveSegmentKind::GapJump:
    {
        const Flight f = flightAt(
            t,
            Tuning::Movement::kJumpPrepDuration / segDur,
            flightFraction(Tuning::Movement::kJumpPrepDuration,
                           Tuning::Movement::kJumpRecoveryDuration, segDur),
            Tuning::Movement::kJumpRecoveryDuration / segDur);

        const float rise = std::abs(y1 - y0);
        const float jumpHeight = std::max(
            0.0f,
            Tuning::Movement::kJumpArcHeight +
                Tuning::Movement::kJumpArcHeightPerLevel * rise);

        // On the ground while pausing, airborne during the flight. The arc is
        // added on top of the interpolated ground so the sprite clears the
        // higher tile.
        const float p = f.p;
        const float groundHeight = lerp(
            y0, y1,
            f.inFlight
                ? jumpHorizontal(p, Tuning::Movement::kJumpLandingSpeedShare)
                : p);
        const float arc = f.inFlight ? jumpVertical(p, Tuning::Movement::kJumpDescentFraction) : 0.0f;
        return groundHeight + jumpHeight * arc;
    }
    }

    return y0;
}

float MovementAnimationController::getCameraHeight() const
{
    if (m_segments.empty() || m_heights.empty())
        return 0.0f;

    if (!isAnimating() || m_index >= m_segments.size())
        return static_cast<float>(m_heights.back());

    const float y0 = static_cast<float>(fromHeight());
    const float y1 = static_cast<float>(toHeight());
    const float t = segmentProgress();
    const float segDur = currentSegmentDuration();

    // Follow a drop's fall (including prep/recovery) but never the jump arc,
    // so the leap stays visible on the sprite instead of being cancelled by
    // the view. Walk/Climb follow the same eased ground track as the sprite so
    // the hand-off to the turn focus lands on exactly the same point.
    if (currentSegment().kind == MoveSegmentKind::Drop)
    {
        const Flight f = flightAt(
            t,
            Tuning::Movement::kDropPrepDuration / segDur,
            flightFraction(Tuning::Movement::kDropPrepDuration,
                           Tuning::Movement::kDropRecoveryDuration, segDur),
            Tuning::Movement::kDropRecoveryDuration / segDur);
        return lerp(y0, y1, f.inFlight ? dropVertical(f.p) : f.p);
    }

    if (currentSegment().kind == MoveSegmentKind::Climb ||
        currentSegment().kind == MoveSegmentKind::GapJump)
    {
        const Flight f = flightAt(
            t,
            Tuning::Movement::kJumpPrepDuration / segDur,
            flightFraction(Tuning::Movement::kJumpPrepDuration,
                           Tuning::Movement::kJumpRecoveryDuration, segDur),
            Tuning::Movement::kJumpRecoveryDuration / segDur);
        return lerp(y0, y1,
                    f.inFlight
                        ? jumpHorizontal(f.p, Tuning::Movement::kJumpLandingSpeedShare)
                        : f.p);
    }

    return lerp(y0, y1, t);
}

void MovementAnimationController::finish()
{
    std::function<void()> callback = std::move(m_onComplete);
    m_unit = nullptr;

    // Keep the final segments/heights so getVisual*() still report the
    // landing state after completion (the next begin() replaces them).
    // isAnimating() gates playback, so this does not keep the unit animating.
    m_index = m_segments.size();
    m_segmentElapsed = 0.0f;
    m_onComplete = nullptr;

    // Called last: the callback may start a new animation via begin().
    if (callback)
        callback();
}