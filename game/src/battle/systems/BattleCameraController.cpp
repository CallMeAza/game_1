#include "battle/systems/BattleCameraController.h"

#include "config/UiTuning.h"
#include "engine/math/MathUtils.h"
#include "engine/renderer/Camera.h"
#include "renderer/BattleWorldProjection.h"
#ifdef _DEBUG
#include "engine/renderer/Renderer.h"
#include "engine/renderer/FontManager.h"
#endif

#include <algorithm>
#include <cmath>

namespace
{
    // Every camera correction eases with this time constant; targets are
    // recomputed from live state each frame, so motion is deterministic and
    // never overshoots.
    constexpr float kEaseTau = Tuning::Camera::kEaseTau;
    // A correction counts as finished once the camera is this close (iso units).
    constexpr float kSettleEpsilon = 0.5f;

    [[nodiscard]] bool isValid(Vec2i tile) { return tile.x >= 0 && tile.y >= 0; }

    [[nodiscard]] float screenScale(const Camera &camera)
    {
        return std::max(camera.getZoom(), 0.0001f) * camera.getRenderScale();
    }

    // Camera offset that puts an iso-space point in the middle of the play field.
    [[nodiscard]] Vec2f offsetCentredOn(const Camera &camera, Vec2f viewSize, Vec2f iso)
    {
        const float z = screenScale(camera);
        return Vec2f{iso.x - viewSize.x * 0.5f / z, iso.y - viewSize.y * 0.5f / z};
    }

    [[nodiscard]] Camera::PanAxes panAxes(const Camera &camera)
    {
        Camera unpadded = camera;
        unpadded.setMapBoundsMargin(Vec2f{0.f, 0.f});
        return unpadded.getPanAxes();
    }

    void setClampedOffset(Camera &camera, Vec2f offset)
    {
        const Camera::PanAxes axes = panAxes(camera);
        camera.setOffset(offset);
        camera.clampToBounds(Camera::SmallMapFit::Frame);
        const Vec2f clamped = camera.getOffset();
        camera.setOffset(Vec2f{axes.x ? clamped.x : offset.x,
                               axes.y ? clamped.y : offset.y});
    }

    // Clamp the destination before easing so a pinned axis does not stop
    // movement on an axis that can still pan. Unconfined focus centres on
    // pannable axes even beyond map edges; fitting axes remain framed.
    // Easing back from an unconfined focus avoids an abrupt return.
    bool easeOffsetTo(Camera &camera, Vec2f target, float dt, float tau = kEaseTau,
                      bool confined = true)
    {
        Camera bounded = camera;
        setClampedOffset(bounded, target);
        if (confined)
            target = bounded.getOffset();
        const float ease = 1.0f - std::exp(-std::max(dt, 0.0f) / tau);
        const Vec2f current = camera.getOffset();
        camera.setOffset(current + (target - current) * ease);

        const Vec2f after = camera.getOffset();
        const bool reached = std::abs(after.x - target.x) < kSettleEpsilon &&
                             std::abs(after.y - target.y) < kSettleEpsilon;
        return reached;
    }

    // Ease X and Y toward a target with independent smoothing. Horizontal uses
    // a time constant; vertical uses an exponential smoothing constant K
    // (ease = 1 - exp(-K * dt)). The heavier vertical smoothing keeps a jump's
    // rise/fall visible on the sprite instead of the camera chasing the arc.
    bool easeOffsetToAxes(Camera &camera, Vec2f target, float dt, float tauX, float smoothingK,
                          bool confined = true)
    {
        Camera bounded = camera;
        setClampedOffset(bounded, target);
        if (confined)
            target = bounded.getOffset();
        const float easeX = 1.0f - std::exp(-std::max(dt, 0.0f) / tauX);
        const float easeY = 1.0f - std::exp(-std::max(dt, 0.0f) * smoothingK);
        const Vec2f current = camera.getOffset();
        camera.setOffset(Vec2f{current.x + (target.x - current.x) * easeX,
                               current.y + (target.y - current.y) * easeY});

        const Vec2f after = camera.getOffset();
        return std::abs(after.x - target.x) < kSettleEpsilon &&
               std::abs(after.y - target.y) < kSettleEpsilon;
    }

    // On-screen rectangle of a tile's WALKABLE FLOOR SURFACE: the diamond
    // BattleRenderer::drawCursorTicks draws for the cursor. Height levels are Y
    // offsets, so an elevated tile's floor renders `height * halfTileHeight`
    // above its grid anchor; this is the surface the cursor picks and units
    // stand on, not the anchor and not the art above it.
    [[nodiscard]] Rectf deadZoneRect(Vec2f viewSize)
    {
        const float width = viewSize.x * Tuning::Camera::kDeadZoneFractionX;
        const float height = viewSize.y * Tuning::Camera::kDeadZoneFractionY;
        const float topMargin = viewSize.y * Tuning::Camera::kDeadZoneTopMarginFraction;
        return Rectf{(viewSize.x - width) * 0.5f + viewSize.x * Tuning::Camera::kDeadZoneOffsetX,
                     (viewSize.y - height) * 0.5f + viewSize.y * Tuning::Camera::kDeadZoneOffsetY + topMargin,
                     width, height - topMargin};
    }

    // Offset that satisfies the dead zone for the cursor, starting from `from`.
    [[nodiscard]] Vec2f deadZoneTarget(const Camera &camera, Vec2f viewSize,
                                       const BattleCameraController::Context &ctx, Vec2f from)
    {
        const float z = screenScale(camera);
        Vec2f point = camera.tileToScreen(ctx.cursorTile) + (camera.getOffset() - from) * z;
        point.y -= static_cast<float>(ctx.cursorTileHeight) * ctx.tileSize.y * 0.5f * z;
        const Rectf zone = deadZoneRect(viewSize);
        const float x = point.x - std::clamp(point.x, zone.x, zone.x + zone.w);
        const float y = point.y - std::clamp(point.y, zone.y, zone.y + zone.h);
        return from + Vec2f{x / z, y / z};
    }

    // Resolution beats frame a UNIT, not a bare grid anchor: the elevation
    // offset must match startTurnFocus()/centerOnIso, otherwise the camera
    // drops by (height + 1) half-tiles for a frame and then climbs back.
    // Uses the same easing as turn focus so beat hand-offs (caster→target→actor)
    // have consistent motion with no velocity kinks.
    void glideTo(Camera &camera, Vec2f viewSize, Vec2f tileSize, Vec2i tile, float height,
                 float dt)
    {
        const Vec2f iso = battleworld::unitCenterIso(tile, tileSize, height);
        easeOffsetTo(camera, offsetCentredOn(camera, viewSize, iso), dt, kEaseTau);
    }

    // The ONLY deliberate hard cut. Everything else eases; call this when the
    // view genuinely must jump (scene entry), never for a beat hand-off.
    void teleportTo(Camera &camera, Vec2f viewSize, Vec2f iso)
    {
        setClampedOffset(camera, offsetCentredOn(camera, viewSize, iso));
    }
} // namespace

void BattleCameraController::update(float dt, Camera &camera, Vec2f viewSize,
                                    const Context &ctx)
{
    if (!ctx.followMovement)
        m_lastMovementIso.reset();
    if (!ctx.centerOnIso || ctx.dialogueActive || ctx.followMovement)
        m_selectionTarget.reset();

    if (ctx.dialogueActive)
    {
        m_lastMovementIso.reset();
        if (isValid(ctx.speakerTile))
            glideTo(camera, viewSize, ctx.tileSize, ctx.speakerTile,
                    static_cast<float>(ctx.speakerHeight), dt);
        return;
    }

    if (ctx.followMovement)
    {
        Vec2f iso = tileToIso(ctx.followTile, static_cast<int>(ctx.tileSize.x),
                              static_cast<int>(ctx.tileSize.y));
        iso.y -= (ctx.followHeight + 1.0f) * ctx.tileSize.y * 0.5f +
                 battleworld::kUnitFloatOffset;
        m_lastMovementIso = iso;
        m_turnFocus.reset();
        easeOffsetToAxes(camera, offsetCentredOn(camera, viewSize, iso), dt,
                         Tuning::Camera::kFollowTauHorizontal,
                         Tuning::Camera::kFollowSmoothingK);
        return;
    }

    if (m_turnFocus && (ctx.phase != Phase::Free || ctx.frameActionMidpoint || ctx.centerOnIso ||
                        ctx.centerCursor ||
                        (m_cancelTurnFocusOnCursorChange && ctx.cursorTile != *m_turnFocus)))
        m_turnFocus.reset();
    if (m_turnFocus)
    {
        const Vec2f iso = battleworld::unitCenterIso(
            *m_turnFocus, ctx.tileSize, static_cast<float>(m_turnFocusHeight));
        easeOffsetTo(camera, offsetCentredOn(camera, viewSize, iso), dt, kEaseTau);
        return;
    }

    if (ctx.centerOnIso)
    {
        m_releaseToCursor = false;
        Camera bounded = camera;
        setClampedOffset(bounded, offsetCentredOn(camera, viewSize, *ctx.centerOnIso));
        const Vec2f target = bounded.getOffset();
        if (!m_selectionTarget || *m_selectionTarget != target)
        {
            // Retargeting while a selection pan is already under way (Q/E
            // cycling, or a quick hit cut) should read as a snap-to next
            // target, not a fresh cross-map pan.
            const bool retarget = m_selectionTarget.has_value();
            m_selectionStart = camera.getOffset();
            m_selectionTarget = target;
            m_selectionElapsed = 0.0f;
            if (ctx.quickCenter || retarget)
            {
                m_selectionDuration = Tuning::Camera::kPanCycleSeconds;
            }
            else
            {
                // Short pans arrive fast; long pans keep a little more weight.
                const Vec2f delta = (target - m_selectionStart) * screenScale(camera);
                const float distance = std::sqrt(delta.x * delta.x + delta.y * delta.y);
                const float span = std::max(0.0001f, Tuning::Camera::kPanLongDistancePixels -
                                                       Tuning::Camera::kPanShortDistancePixels);
                const float t = std::clamp(
                    (distance - Tuning::Camera::kPanShortDistancePixels) / span, 0.0f, 1.0f);
                m_selectionDuration = Tuning::Camera::kPanShortSeconds +
                                      (Tuning::Camera::kPanLongSeconds -
                                       Tuning::Camera::kPanShortSeconds) * t;
            }
        }
        m_selectionElapsed = std::min(m_selectionElapsed + std::max(dt, 0.0f), m_selectionDuration);
        const float progress = m_selectionElapsed / m_selectionDuration;
        camera.setOffset(m_selectionStart + (target - m_selectionStart) * easeInOut(progress));
        return;
    }

    if (ctx.frameActionMidpoint && isValid(ctx.casterTile) && isValid(ctx.focusTile))
    {
        const Vec2f caster = battleworld::tileSurfaceIso(
            ctx.casterTile, ctx.tileSize, static_cast<float>(ctx.casterHeight));
        const Vec2f target = battleworld::tileSurfaceIso(
            ctx.focusTile, ctx.tileSize, static_cast<float>(ctx.focusHeight));
        easeOffsetTo(camera, offsetCentredOn(camera, viewSize, (caster + target) * 0.5f), dt);
        return;
    }

    switch (ctx.phase)
    {
    case Phase::ResolutionCast:
        if (isValid(ctx.casterTile))
            glideTo(camera, viewSize, ctx.tileSize, ctx.casterTile,
                    static_cast<float>(ctx.casterHeight), dt);
        return;

    case Phase::ResolutionTrack:
        updateTrack(camera, viewSize, ctx, dt);
        return;

    case Phase::Free:
        break;
    }

    if (!isValid(ctx.cursorTile))
        return;

    if (ctx.centerCursor)
    {
        const Vec2f iso = battleworld::tileSurfaceIso(
            ctx.cursorTile, ctx.tileSize, static_cast<float>(ctx.cursorTileHeight));
        easeOffsetTo(camera, offsetCentredOn(camera, viewSize, iso), dt, kEaseTau, false);
        return;
    }

    if (easeOffsetTo(camera, deadZoneTarget(camera, viewSize, ctx, camera.getOffset()), dt))
        m_releaseToCursor = false;
}

bool BattleCameraController::isCenteredOn(const Camera &camera, Vec2f viewSize, Vec2f iso) const
{
    Camera bounded = camera;
    setClampedOffset(bounded, offsetCentredOn(camera, viewSize, iso));
    const Vec2f difference =
        (bounded.getOffset() - camera.getOffset()) * screenScale(camera);
    return std::abs(difference.x) <= Tuning::Camera::kFocusSettlePixels &&
           std::abs(difference.y) <= Tuning::Camera::kFocusSettlePixels;
}

void BattleCameraController::startTurnFocus(Vec2i tile, int height, bool cancelOnCursorChange)
{
    resetBeatState();
    m_turnFocus = tile;
    m_turnFocusHeight = height;
    m_cancelTurnFocusOnCursorChange = cancelOnCursorChange;
}

void BattleCameraController::releaseFocusToCursor()
{
    resetBeatState();
    m_releaseToCursor = true;
}

void BattleCameraController::startBattleIntro(Camera &camera, Vec2f viewSize, Vec2f tileSize,
                                              Vec2i tile, int height)
{
    resetBeatState();
    m_battleIntroStart = camera.getOffset();
    m_battleIntroIso = battleworld::unitCenterIso(tile, tileSize, static_cast<float>(height));
    m_battleIntroViewport = viewSize;
    m_battleIntroScale = screenScale(camera);
    Camera bounded = camera;
    setClampedOffset(bounded, offsetCentredOn(camera, viewSize, m_battleIntroIso));
    m_battleIntroTarget = bounded.getOffset();
    m_battleIntroElapsed = 0.0f;
    m_battleIntroPanStart = Tuning::Camera::kBattleIntroPauseSeconds;
    m_battleIntroActive = true;
}

void BattleCameraController::updateBattleIntro(float dt, Camera &camera)
{
    if (!m_battleIntroActive)
        return;
    const float pause = Tuning::Camera::kBattleIntroPauseSeconds;
    const float pan = Tuning::Camera::kBattleIntroPanSeconds;
    const float panEnd = pause + pan;
    const Vec2f viewport = camera.getViewportSize();
    const float scale = screenScale(camera);
    if (viewport != m_battleIntroViewport || scale != m_battleIntroScale)
    {
        m_battleIntroViewport = viewport;
        m_battleIntroScale = scale;
        m_battleIntroStart = camera.getOffset();
        m_battleIntroPanStart = std::clamp(m_battleIntroElapsed, pause, panEnd);
        Camera bounded = camera;
        setClampedOffset(bounded, offsetCentredOn(camera, viewport, m_battleIntroIso));
        m_battleIntroTarget = bounded.getOffset();
    }
    m_battleIntroElapsed = std::min(m_battleIntroElapsed + std::max(dt, 0.0f), 2.0f * pause + pan);
    const float remainingPan = panEnd - m_battleIntroPanStart;
    const float progress = remainingPan > 0.0f
                               ? std::clamp((m_battleIntroElapsed - m_battleIntroPanStart) / remainingPan, 0.0f, 1.0f)
                               : 1.0f;
    camera.setOffset(m_battleIntroStart + (m_battleIntroTarget - m_battleIntroStart) * easeInOut(progress));
    if (m_battleIntroElapsed >= 2.0f * pause + pan)
        m_battleIntroActive = false;
}

bool BattleCameraController::isBattleIntroActive() const
{
    return m_battleIntroActive;
}

bool BattleCameraController::isBattleIntroBannerVisible() const
{
    const float pause = Tuning::Camera::kBattleIntroPauseSeconds;
    return m_battleIntroActive && m_battleIntroElapsed >= pause &&
           m_battleIntroElapsed < pause + Tuning::Camera::kBattleIntroPanSeconds;
}

#ifdef _DEBUG
void BattleCameraController::renderDebug(Renderer &renderer, const battleworld::AnchorContext &ctx,
                                         std::optional<Vec2i> actor, std::optional<Vec2i> target,
                                         const char *mode) const
{
    const Vec2f view = ctx.camera.getViewportSize();
    renderer.setBlendMode(Renderer::BlendMode::Blend);

    // Dead zone: the cursor may roam inside this rectangle without panning.
    const Rectf zone = deadZoneRect(view);
    renderer.setDrawColor(Color{80, 220, 255, 150});
    renderer.drawRect(zone);

    if (const Font *font = FontManager::instance().get(FontRole::Body))
        renderer.renderText(font, mode, Vec2f{zone.x, zone.y - 16.0f},
                            Color{80, 220, 255, 255});

    renderer.setDrawColor(Color{255, 255, 255, 255});
    renderer.fillCircle(Vec2f{view.x * 0.5f, view.y * 0.5f}, 4.0f);
    if (!actor || !target || *actor == *target)
        return;
    const Vec2f a = battleworld::tileFeetAnchor(ctx, *actor);
    const Vec2f b = battleworld::tileFeetAnchor(ctx, *target);
    renderer.setDrawColor(Color{255, 220, 40, 255});
    renderer.drawLine(a, b);
    renderer.fillCircle((a + b) * 0.5f, 4.0f);
    renderer.setDrawColor(Color{80, 220, 255, 255});
    renderer.fillCircle(a, 3.0f);
    renderer.setDrawColor(Color{255, 90, 90, 255});
    renderer.fillCircle(b, 3.0f);
}
#endif

void BattleCameraController::frameCursor(Camera &camera, Vec2f viewSize, const Context &ctx)
{
    resetBeatState();
    if (!isValid(ctx.cursorTile))
        return;

    // Scene entry is the one moment the view may jump: open centered on the
    // cursor's floor surface (lifted by its height), clamped to the map.
    const Vec2f iso = battleworld::tileSurfaceIso(
        ctx.cursorTile, ctx.tileSize, static_cast<float>(ctx.cursorTileHeight));
    teleportTo(camera, viewSize, iso);
}

void BattleCameraController::updateTrack(Camera &camera, Vec2f viewSize, const Context &ctx,
                                         float dt)
{
    // Target-all / single-bloom casts keep the camera on the caster.
    if (ctx.stayOnCaster && isValid(ctx.casterTile))
    {
        glideTo(camera, viewSize, ctx.tileSize, ctx.casterTile,
                static_cast<float>(ctx.casterHeight), dt);
        return;
    }

    // Ease between hit targets instead of cutting: a beat hand-off (including
    // the final return to the actor) must never teleport the view.
    if (isValid(ctx.focusTile))
        glideTo(camera, viewSize, ctx.tileSize, ctx.focusTile,
                static_cast<float>(ctx.focusHeight), dt);
}

void BattleCameraController::resetBeatState()
{
    m_releaseToCursor = false;
    m_turnFocus.reset();
    m_lastMovementIso.reset();
    m_selectionTarget.reset();
}
