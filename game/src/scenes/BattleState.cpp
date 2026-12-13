#include "config/GameConstants.h"
#include "config/UiTuning.h"
#include "engine/math/Vec2.h"
#include "engine/math/MathUtils.h"
#include "engine/data/TiledJsonLoader.h"
#include "engine/input/Input.h"
#include "engine/input/KeyCode.h"
#include "engine/core/App.h"
#include "engine/core/Log.h"
#include "engine/core/Window.h"
#include "engine/renderer/Aligment.h"
#include "engine/renderer/Camera.h"
#include "engine/renderer/Texture.h"
#include "engine/renderer/Renderer.h"
#include "engine/renderer/DebugRenderer.h"
#include "engine/renderer/FontManager.h"
#include "engine/effects/ScreenTransition.h"
#include "config/BattleCatalog.h"
#include "data/SettingsManager.h"
#include "scenes/BattleState.h"
#include "scenes/BattleLoader.h"
#include "scenes/MainMenuState.h"
#include "battle/unit/Unit.h"
#include "battle/unit/UnitFactory.h"
#include "battle/unit/UnitProgression.h"
#include "battle/controllers/AttackResolutionController.h"
#include "battle/controllers/DeploymentPhaseController.h"
#include "battle/controllers/EnemyTurnController.h"
#include "battle/map/MovementRange.h"
#include "battle/map/AttackRange.h"
#include "battle/map/Pathfinder.h"
#include "battle/combat/CombatSystem.h"
#include "battle/combat/SkillEffects.h"
#include "battle/systems/MovementCommitSystem.h"
#include "renderer/BattleRendererContext.h"
#include "renderer/BattleWorldProjection.h"
#include "ai/EnemyAI.h"
#include "systems/PartyContext.h"
#include "ui/Cursor.h"
#include "ui/UITheme.h"
#include "ui/UIScale.h"
#include "ui/UnitPortrait.h"
#include "ui/windows/ButtonMenuWindow.h"
#include "ui/windows/ConfirmWindow.h"
#include "ui/windows/DialogWindow.h"
#include "data/SkillLoader.h"
#include "data/BattleSaveCodec.h"
#include "data/SaveManager.h"
#include "data/UnitLoader.h"
#include "engine/ui/TextBlock.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Sprite sheet dimensions for 0.5H_IsoTiles.png.
//   Sprite size  : 48 × 36 px
//   Map tile size: 48 × 24 px
// Hardcoded because back-calculating from max-GID is fragile — the
// sheet format is fixed for this asset.

namespace
{
    void addXpToDisplay(std::string &total, int amount)
    {
        std::int64_t carry = amount;
        std::size_t position = total.size();
        while (carry > 0 && position > 0)
        {
            --position;
            carry += total[position] - '0';
            total[position] = static_cast<char>('0' + carry % 10);
            carry /= 10;
        }
        if (carry > 0)
            total.insert(0, std::to_string(carry));
    }

    constexpr float SPRITE_H = 36.0f;

    // Invalid-target feedback: a deliberately faint, quick hint that the press
    // did not work — enough to register, not enough to read as damage.
    constexpr float INVALID_FLASH_DURATION = 0.18f;
    // Peak opacity right at the screen border. Kept low so the flash is a soft
    // edge glow rather than a red wash.
    constexpr float INVALID_FLASH_ALPHA = 0.30f;
    // Border thickness as a fraction of the screen's short edge.
    constexpr float INVALID_FLASH_BAND = 0.05f;
    // Strips per border. SDL only interpolates linearly between vertices, so a
    // squared falloff needs a few levels to bend through rather than one ramp.
    constexpr int INVALID_FLASH_STRIPS = 3;
    constexpr Color INVALID_FLASH_COLOR = {220, 60, 60, 255};

    // Framed-layout backdrop + rail frame (see docs/design/FRAMED_LAYOUT.md).
    //
    // The map's own sky gradient is drawn across the WHOLE window (rails
    // included) so the battlefield reads as an island floating on the backdrop
    // rather than a panel between two bars. The rails are then a vignette +
    // hairline layered over that continuous sky — not an opaque panel — so the
    // frame derives from the theme instead of replacing it.
    //
    // Tier 2 parallax (drifting clouds/embers/snow) drops into renderBackdrop()
    // between the gradient and the world blit; nothing else has to move.
    const FColor kRailVignette = {0.0f, 0.0f, 0.0f, 0.55f};     // screen edge
    const FColor kRailVignetteSoft = {0.0f, 0.0f, 0.0f, 0.30f};  // top/bottom
    const FColor kRailVignetteNone = {0.0f, 0.0f, 0.0f, 0.0f};   // field edge
    constexpr float kRailTopBand = 96.0f;
    constexpr float kRailBottomBand = 120.0f;
    constexpr float kRailAccentW = 2.0f;

    void drawHorizontalGradient(Renderer *r, float x0, float x1, float y0, float y1,
                                const FColor &c0, const FColor &c1)
    {
        const std::vector<Renderer::Vertex> verts = {
            {{x0, y0}, c0}, {{x1, y0}, c1}, {{x1, y1}, c1}, {{x0, y1}, c0}};
        const std::vector<int> indices = {0, 1, 2, 0, 2, 3};
        r->drawGeometry(verts, indices);
    }

    void drawVerticalGradient(Renderer *r, float x0, float x1, float y0, float y1,
                              const FColor &c0, const FColor &c1)
    {
        const std::vector<Renderer::Vertex> verts = {
            {{x0, y0}, c0}, {{x1, y0}, c0}, {{x1, y1}, c1}, {{x0, y1}, c1}};
        const std::vector<int> indices = {0, 1, 2, 0, 2, 3};
        r->drawGeometry(verts, indices);
    }

    FColor mixColor(const FColor &a, const FColor &b, float t)
    {
        return FColor{a.r + (b.r - a.r) * t,
                      a.g + (b.g - a.g) * t,
                      a.b + (b.b - a.b) * t,
                      a.a + (b.a - a.a) * t};
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Constructor
// ─────────────────────────────────────────────────────────────────────────────

BattleState::BattleState(StateMachine<Scene> &sm,
                         Renderer *renderer,
                         BattleRequest request,
                         std::function<void(bool)> onBattleFinished)
    : m_sm(sm),
      m_renderer(renderer),
      m_request(std::move(request)),
      m_onBattleFinished(std::move(onBattleFinished))
{
}

// ─────────────────────────────────────────────────────────────────────────────
// Lifecycle
// ─────────────────────────────────────────────────────────────────────────────

void BattleState::onEnter()
{
    m_selectedSkillId.clear();
    m_reachableTiles.clear();
    m_currentRangeRule = RangeRule{};
    m_session.init({});
    m_floatingText.clear();
    m_statusIndicatorTime = 0.0;
    m_pendingRewardXp.clear();
    m_rewardXpAwarded = false;
    m_rewardGold = 0;
    m_rewardGoldPending = false;
    m_rewardXpEach = "0";
    m_rewardXpPending = false;
    m_rewardDropNames.clear();
    m_rewardDropCounts.clear();
    m_rewardLevelUps.clear();
    m_flowPhase = BattleFlowPhase::Deployment;
    m_hasRenderedCamera = false;
    m_battleCamera = BattleCameraController{};
    m_battleTutorialPending = true;
    m_battleEndPending = false;
    m_battleEndPendingWin = false;
    m_battleEndFading = false;
    m_battleLeaveTutorialRetry = false;
    m_battleLeaveWin = false;
    m_tutorialQuitRequested = false;
    m_tutorialDeployTipShown = false;
    m_tipActionMenuShown = false;
    m_tipMoveShown = false;
    m_tipAttackShown = false;
    m_tipDefendShown = false;
    m_tipWaitShown = false;
    m_tipSkillShown = false;
    m_openActionMenuAfterTip = false;
    m_showDefeatOverlay = false;
    m_showVictoryOverlay = false;
    m_pendingResolution = PendingResolution::None;
    m_pendingActor = nullptr;
    m_pendingTarget = nullptr;
    m_pendingEnemyAttack.reset();
    m_pendingHumanWalk.reset();
    m_pendingActionLabel.clear();
    m_topBattleText.clear();

    m_battleDefinition = &getBattleDefinition(m_request.mapPath);
    m_bgTop = m_battleDefinition->backgroundTop;
    m_bgBottom = m_battleDefinition->backgroundBottom;

    // ── 1. Acquire engine dependencies ──
    m_renderer = App::getRenderer();
    if (!m_renderer)
        return;

    m_battleRenderer = std::make_unique<BattleRenderer>(m_renderer);

    Window *window = App::getWindow();
    if (!window)
        return;

    // ── 2. Configure window and renderer ──
    const bool borderless = SettingsManager::instance().data().windowMode == WindowMode::Borderless;
    window->setResizable(!borderless);
    if (!borderless)
        window->setAspectRatio(16.0f / 9.0f, 16.0f / 9.0f);

    m_renderer->setLogicalPresentation(
        static_cast<int>(GameConstants::VIEW_W),
        static_cast<int>(GameConstants::VIEW_H),
        Renderer::PresentationMode::Letterbox);

    // Framed layout: permanent side rails + a crisp play field. The design
    // canvas above stays 1280x720 for the UI/design transform, but the world
    // renders into a native-sized buffer at an integer art scale, so it stays
    // crisp at any window size. The rails are drawn natively on top of the
    // leftover. See docs/design/FRAMED_LAYOUT.md.
    const Vec2i outputSize = m_renderer->getOutputSize();
    m_layout = computeBattleLayout(outputSize.x, outputSize.y, BattleLayoutMode::Framed);
    m_scale = m_layout.artScale;
    m_renderer->setWorldBufferSize(m_layout.playRect.w, m_layout.playRect.h);
    const Vec2f playSize{static_cast<float>(m_layout.playRect.w),
                         static_cast<float>(m_layout.playRect.h)};

    // ── 3-6. Load map, build grid, load tileset, compute origin ──
    BattleLoadResult loaded = BattleLoader{m_renderer}.load(m_request.mapPath.c_str(), m_scale, SPRITE_H, playSize);
    if (!loaded.ok)
        return;

    m_mapData = std::move(loaded.mapData);
    m_battleMap = std::move(loaded.battleMap);
    m_grid = std::move(loaded.grid);
    m_tileset = loaded.tileset;
    m_texW = loaded.texW;
    m_texH = loaded.texH;
    m_tilesPerRow = loaded.tilesPerRow;
    m_spriteH = loaded.spriteH;

    // Built-in combat VFX (the skull today, and whatever the library grows
    // next). Loaded once here (the animation system only borrows the pointers)
    // and released in onExit(). Skills reference these by id from their
    // `visualOnHit`, so this is the only place combat animations get wired up.
    if (m_renderer)
        m_combatVfx.load(*m_renderer, m_combatAnimations);

    Vec2f origin = loaded.mapOrigin;

    m_camera.setTileSize(m_mapData.tileWidth, m_mapData.tileHeight);
    // The map's art reaches above its top anchor row (raised tiles + each tile's
    // own surface offset), and the height layers are all y-offsets: without this
    // the clamp treats the anchor box as the map and the top rows end up outside
    // the play field, while a fitting map is centred on its anchors instead of on
    // what is drawn.
    m_camera.setMapBoundsTopExtra(computeCameraTopExtra(loaded.mapTopExtra));
    m_camera.setMapSize(m_mapData.width, m_mapData.height);
    m_camera.setViewportSize(playSize);
    m_camera.setRenderScale(static_cast<float>(m_scale));
    m_camera.setOffset(origin);
    m_worldZoom = m_battleDefinition->defaultZoom;
    applyWorldZoom();
    // Sprite overhang above tiles: unit sprites stand ~36px tall at up to
    // ~2.6x effective scale (~94px on screen), plus damage floaters. The
    // margin is screen pixels, so it holds at any zoom.
    m_camera.setMapBoundsMargin(Vec2f{Tuning::Camera::kMapEdgeMarginX, Tuning::Camera::kMapEdgeMarginY});

    // Cast-beat glides read smoother with a touch more follow time than the
    // stock cursor chase; per-target snaps bypass easing entirely.
    m_camera.setFollowDuration(Tuning::Camera::kGlideSeconds);

    // origin is a screen-space placement value, not a valid iso-space camera
    // offset — clamp immediately so the very first rendered frame already
    // sits inside valid bounds, instead of snapping there on the first
    // trackTarget()/clampToBounds() call later (visible as a hard "jump").
    // Frame: a map that fits the play field is centred on its art (so nothing
    // drawn above the top row is cut off); one that does not is clamped with the
    // sprite margin, exactly like the controller's dead-zone pan expects.
    m_camera.clampToBounds(Camera::SmallMapFit::Frame);
    m_previousCamera = m_camera;

    // ── 7. Set up debug renderer ──
    m_debugRenderer = &DebugRenderer::instance();
    m_debugRenderer->setEnabled(true);

    // ── 8. Load skill database ─────────────────────────────────────────────
    // The basic attack is seeded in code first so the "Attack" button always
    // has a real skill to select; a basic_attack.json, if present, overrides it.
    m_skillDB[SkillData::makeBasicAttack().id] = SkillData::makeBasicAttack();
    try
    {
        auto skills = SkillLoader::loadAll("assets/skills");
        for (SkillData &s : skills)
            m_skillDB[s.id] = std::move(s);
        LOG_INFO("Battle", "Loaded %zu skills", m_skillDB.size());
    }
    catch (const std::exception &e)
    {
        LOG_ERROR("Battle", "Failed to load skills: %s", e.what());
        // Skills are optional – the game will fall back to basic attacks.
    }

    m_uiManager.clear();
    m_unitPanelWindow = m_uiManager.push<UnitPanelWindow>(WindowId::BattleUnitPanel);
    m_unitPanelWindow->setFont(FontManager::instance().get(FontRole::Body));

    if (m_request.resumePayload.empty())
    {
        auto *deploymentWindow = m_uiManager.push<DeploymentWindow>(WindowId::BattleDeployment);
        deploymentWindow->setFont(FontManager::instance().get(FontRole::Body));
        m_deploymentPhase.setDeploymentWindow(deploymentWindow);
    }
    else
    {
        m_deploymentPhase.setDeploymentWindow(nullptr);
    }

    m_battleMenu.closeAllMenus();

    if (m_request.resumePayload.empty())
        m_deploymentPhase.initializeDeploymentPhase();

    m_eventSystem.initialize(*m_battleDefinition,
                             BattleEventSystem::Callbacks{
                                 .showDialogue = [this](const std::string &text)
                                 { showDialogueFromEvent(text); },
                                 .spawnUnitByTemplate = [this](const std::string &templatePath)
                                 { spawnEnemyFromEvent(templatePath); },
                                 .giveRewardXp = [this](int xp)
                                 {
                                     if (xp > 0)
                                         m_pendingRewardXp.push_back(xp);
                                     else if (xp < 0)
                                         LOG_ERROR("Battle", "Invalid negative event XP reward: %d", xp);
                                 },
                                 .playAnimation = [this](const std::string &name)
                                 { m_combatAnimations.enqueue(name); },
                                 .startCutscene = [](const std::string & /*id*/) {},
                                 .endBattle = [this](bool win)
                                 { startBattleEnd(win); },
                             });

    // The opening tutorial duel skips deployment: the party is placed for the
    // player and combat starts immediately, so the facing picker (and its
    // repurposed Esc) is never shown before facing has been taught. Real
    // battles still use the full deployment phase.
    if (m_request.tutorial && m_request.resumePayload.empty())
        m_deploymentPhase.autoDeployForTutorial();

    if (!m_request.resumePayload.empty())
    {
        if (!restoreBattleSnapshot(m_request.resumePayload))
        {
            LOG_ERROR("Battle", "Unable to restore the consumed battle save; returning to title");
            m_sm.replace(std::make_unique<MainMenuState>(m_sm, m_renderer, true));
            return;
        }
    }
    else if (m_request.tutorial && m_flowPhase == BattleFlowPhase::Combat)
    {
        applyBattleLayout(computeBattleLayout(outputSize.x, outputSize.y, BattleLayoutMode::Fullscreen));
        const Vec2f view = m_camera.getViewportSize();
        const Vec2f centerTile{(static_cast<float>(m_mapData.width) - 1.0f) * 0.5f,
                               (static_cast<float>(m_mapData.height) - 1.0f) * 0.5f};
        Vec2f center = tileToIso(centerTile, m_mapData.tileWidth, m_mapData.tileHeight);
        center.y -= m_camera.getMapBoundsTopExtra() * 0.5f;
        const float scale = m_camera.getZoom() * m_camera.getRenderScale();
        m_camera.setOffset(center - view * (0.5f / scale));
        m_previousCamera = m_camera;
        if (const Unit *first = m_session.getCurrentUnit())
        {
            const Vec2i tile = first->getPosition();
            const int height = m_battleMap.isValid(tile.x, tile.y)
                                   ? m_battleMap.at(tile.x, tile.y).height : 0;
            m_battleCamera.startBattleIntro(
                m_camera, view,
                Vec2f{static_cast<float>(m_mapData.tileWidth), static_cast<float>(m_mapData.tileHeight)},
                tile, height);
        }
    }
    else
    {
        // Open on the cursor (the spawn tile during deployment). The camera drive
        // lives in update(), which returns early while the transition plays, so this
        // has to happen before the fade-in or the battle would open on the map origin
        // and then visibly pan once control starts.
        m_battleCamera.frameCursor(m_camera, playSize, makeCameraContext());
        m_previousCamera = m_camera;
    }

    // ── 9. Start fade‑in transition ──
    m_transition.start({
        .transition = ScreenTransitions::FadeIn,
        .duration = 0.5f,
        .easing = easeInOut,
    });
}

void BattleState::openBattleMenu(bool canMove, bool canAttack, bool canWait, KeyCode trigger)
{
    Input::instance().consumeKey(trigger);
    if (Unit *active = m_session.getCurrentUnit())
        focusActionUnit(*active);

    // Tutorial duels teach the action menu *before* it appears: the tip is a
    // blocking dialog, so hold the menu back and let processUIEvents() open it
    // once the tip is dismissed. Otherwise the menu would sit visible behind
    // the tip and the player would be reading the two together.
    if (maybeShowTutorialTip(TutorialTip::ActionMenu))
    {
        m_openActionMenuAfterTip = true;
        m_tipMenuCanMove = canMove;
        m_tipMenuCanAttack = canAttack;
        m_tipMenuCanWait = canWait;
        return;
    }

    m_battleMenu.showBattleMenu(canMove, canAttack, canWait);
}

void BattleState::requestHumanWalk(Unit *unit, Vec2i dest, std::function<void()> onComplete)
{
    const std::uint64_t generation = m_session.unitGeneration(unit);
    if (!unit || generation == 0)
    {
        LOG_WARN("Battle", "Cannot start player movement: unit is no longer available");
        if (onComplete)
            onComplete();
        return;
    }
    const Vec2i tile = unit->getPosition();
    const int height = m_battleMap.isValid(tile.x, tile.y)
                           ? m_battleMap.at(tile.x, tile.y).height : 0;
    m_battleCamera.startTurnFocus(tile, height, false);
    m_pendingHumanWalk = PendingHumanWalk{unit, generation, dest, std::move(onComplete)};
}

void BattleState::beginUnitWalk(Unit *unit, Vec2i dest, bool exhaustMovement, std::function<void()> onComplete)
{
    // onComplete is the turn state machine's resume point, not an
    // "animation finished" nicety: both callers park themselves in
    // ProcessingTurn before calling (the enemy path additionally leaves
    // m_pendingResolution at EnemyAction, which pins the camera phase on the
    // acting unit). A refused commit must therefore still resume — the unit
    // just attacks / opens its menu from where it already stands. Dropping the
    // callback here instead deadlocks the battle with the camera glued to that
    // unit, which is exactly what a failed enemy re-path used to do.
    if (!unit)
    {
        if (onComplete)
            onComplete();
        return;
    }

    MovementCommitResult result =
        MovementCommitSystem::commitMovement(m_session, m_grid, m_battleMap, unit, dest);
    if (!result.valid)
    {
        LOG_WARN("Battle", "Cannot move %s to (%d,%d): destination or path is no longer valid",
                 unit->getName().c_str(), dest.x, dest.y);
        if (onComplete)
            onComplete();
        return;
    }

    const Vec2i start = unit->getPosition();

    // Commit the logical move NOW, instantly (grid occupancy, points spent)
    // — only the VISUAL playback is deferred. Undo (Back) reads this same
    // committed state, unaffected.
    m_grid.getTile(start).occupied = false;
    unit->setPosition(dest);
    m_grid.getTile(dest).occupied = true;
    if (exhaustMovement)
        unit->exhaustMovement();
    else
        unit->spendMovePoints(result.cost);
    m_canUndoLastMove = true;
    m_eventSystem.emit(BattleTriggerType::OnTileEnter);

    // Face the direction of travel from the last committed path segment.
    if (!result.segments.empty())
    {
        const MoveSegment &last = result.segments.back();
        unit->setFacing(isoDirectionForTileDelta(last.to - last.from));
    }

    m_humanTurnPhase = HumanTurnPhase::ActionMenu;

    if (result.teleport)
    {
        focusActionUnit(*unit);
        if (onComplete)
            onComplete();
        return;
    }

    std::vector<int> heights;
    heights.reserve(result.segments.size() + 1);
    heights.push_back(m_battleMap.at(result.segments.front().from.x,
                                     result.segments.front().from.y).height);
    for (const MoveSegment &segment : result.segments)
        heights.push_back(m_battleMap.at(segment.to.x, segment.to.y).height);

    const std::uint64_t generation = m_session.unitGeneration(unit);
    m_movementAnimation.begin(unit, std::move(result.segments), std::move(heights),
                              [this, unit, generation, onComplete = std::move(onComplete)]()
                              {
                                  if (generation != 0 && m_session.unitGeneration(unit) == generation)
                                      focusActionUnit(*unit);
                                  if (onComplete)
                                      onComplete();
                              });
}

BattleState::HumanTurnContext BattleState::makeHumanTurnContext()
{
    return HumanTurnContext{
        .controlMode = m_playerControlMode,
        .phase = m_humanTurnPhase,
        .cursor = m_cursor,
        .session = m_session,
        .reachableTiles = m_reachableTiles,
        .reachableCosts = m_reachableCosts,
        .moveStartPos = m_moveStartPos,
        .moveStartPointsLeft = m_moveStartPointsLeft,
        .grid = m_grid,
        .battleMap = m_battleMap,
        .canUndoLastMove = m_canUndoLastMove,
        .eventSystem = m_eventSystem,
        .currentRangeRule = m_currentRangeRule,
        .selectedSkillId = m_selectedSkillId,
        .skillDB = m_skillDB,
        .damagePreview = m_damagePreview,
        .topBattleText = m_topBattleText,
        .pendingAttack = m_attackResolution.pendingAttack(),
        .pendingSkillId = m_attackResolution.pendingSkillId(),
        .uiManager = m_uiManager,
        .turnState = m_turnState,
    };
}

BattleState::AttackResolutionContext BattleState::makeAttackResolutionContext()
{
    return AttackResolutionContext{
        .session = m_session,
        .eventSystem = m_eventSystem,
        .grid = m_grid,
        .battleMap = m_battleMap,
        .damagePreview = m_damagePreview,
        .floatingText = m_floatingText,
        .combatAnimations = m_combatAnimations,
        .cursor = m_cursor,
        .skillDB = m_skillDB,
        .selectedSkillId = m_selectedSkillId,
        .topBattleText = m_topBattleText,
        .hoveredUnit = m_hoveredUnit,
        .humanTurnPhase = m_humanTurnPhase,
        .turnState = m_turnState,
        .pendingResolution = m_pendingResolution,
        .turnTimer = m_turnTimer,
        .canUndoLastMove = m_canUndoLastMove,
        .pendingActor = m_pendingActor,
        .pendingTarget = m_pendingTarget,
        .pendingActionLabel = m_pendingActionLabel,
    };
}

void BattleState::updateCamera(float dt)
{
    // ── Camera phase machine ─────────────────────────────────────────────────
    // Entering a resolution starts the cast beat (glide to the caster); the
    // enemy's applied strike promotes it to the per-target track. Player hits
    // promote it inside the WaitingForAnimation switch below, right as the
    // first consequence's effect plays. Anything else returns to free follow.
    //
    // NOTE: the enemy's `m_pendingResolution = EnemyAction` is set at the start
    // of its turn (processCurrentTurn, turn-start hold) AND again when it
    // commits the strike (resolveEnemyAttack). The latter is the real cast
    // beat: the enemy is actually acting now. The former is just a turn-start
    // cue; the turn-focus pan handles it before the cast/track drive takes over.
    const bool resolving = m_pendingResolution == PendingResolution::ResolvingHits ||
                           (m_pendingResolution == PendingResolution::EnemyAction &&
                            m_enemyActCommitted);
    if (resolving)
    {
        if (m_cameraPhase == BattleCameraController::Phase::Free)
            m_cameraPhase = BattleCameraController::Phase::ResolutionCast;
        if (m_pendingResolution == PendingResolution::EnemyAction && m_enemyActionResolved &&
            m_cameraPhase == BattleCameraController::Phase::ResolutionCast)
            m_cameraPhase = BattleCameraController::Phase::ResolutionTrack;
    }
    else
    {
        m_cameraPhase = BattleCameraController::Phase::Free;
    }

    m_battleCamera.update(
        dt, m_camera,
        m_camera.getViewportSize(),
        makeCameraContext());
}

float BattleState::computeCameraTopExtra(float mapArtTopExtra) const
{
    const float halfTileH = static_cast<float>(m_mapData.tileHeight) * 0.5f;
    float highestMarker = 0.0f;
    for (int row = 0; row < m_battleMap.rows(); ++row)
    {
        for (int col = 0; col < m_battleMap.cols(); ++col)
        {
            const float anchorY =
                tileToIso(Vec2i{col, row}, m_mapData.tileWidth, m_mapData.tileHeight).y;
            const float floorTop =
                anchorY - (static_cast<float>(m_battleMap.at(col, row).height) + 1.0f) * halfTileH;
            highestMarker =
                std::min(highestMarker, floorTop - Tuning::Camera::kMarkerHeadroom);
        }
    }
    return std::max(mapArtTopExtra, -highestMarker);
}

BattleCameraController::Context BattleState::makeCameraContext()
{
    BattleCameraController::Context ctx;

    ctx.phase = m_cameraPhase;
    ctx.dialogueActive = m_dialogueController.isActive();
    if (Unit *speaker = m_dialogueController.currentSpeaker())
    {
        ctx.speakerTile = speaker->getPosition();
        if (m_battleMap.isValid(ctx.speakerTile.x, ctx.speakerTile.y))
            ctx.speakerHeight = m_battleMap.at(ctx.speakerTile.x, ctx.speakerTile.y).height;
    }
    ctx.cursorTile = m_cursor.getPosition();
    if (m_pendingResolution == PendingResolution::EnemyAction && m_pendingActor && !m_enemyActCommitted)
        ctx.cursorTile = m_pendingActor->getPosition();
    const auto pendingSkill = m_skillDB.find(m_attackResolution.pendingSkillId());
    const bool global = pendingSkill != m_skillDB.end() && pendingSkill->second.targetsAll();
    if (m_humanTurnPhase == HumanTurnPhase::AttackConfirm &&
        m_pendingResolution == PendingResolution::None && !global)
        ctx.cursorTile = m_attackResolution.pendingAttack().center();
    ctx.cursorTileHeight = 0;
    if (m_battleMap.isValid(ctx.cursorTile.x, ctx.cursorTile.y))
        ctx.cursorTileHeight = m_battleMap.at(ctx.cursorTile.x, ctx.cursorTile.y).height;
    ctx.tileSize = Vec2f{static_cast<float>(m_mapData.tileWidth),
                         static_cast<float>(m_mapData.tileHeight)};

    // Follow the moving unit so the camera does not sit on the takeoff tile
    // for the whole jump and then snap to the landing tile. Height follows the
    // base interpolation, not the arc, so the jump stays visible on the sprite.
    ctx.followMovement = m_flowPhase == BattleFlowPhase::Combat &&
                         m_movementAnimation.isAnimating();
    if (ctx.followMovement)
    {
        ctx.followTile = m_movementAnimation.getVisualTilePos();
        ctx.followHeight = m_movementAnimation.getCameraHeight();
    }

    const bool confirming = m_playerControlMode == PlayerControlMode::Human &&
                            m_humanTurnPhase == HumanTurnPhase::AttackConfirm &&
                            m_pendingResolution == PendingResolution::None;
    ctx.centerCursor = confirming;
    if (confirming)
        ctx.centerOnIso = m_attackResolution.pendingAttack().cameraTarget(
            m_battleMap, m_mapData.tileWidth, m_mapData.tileHeight);
    else if (m_pendingResolution == PendingResolution::PlayerConfirmedAttack &&
             m_pendingActor && !m_pendingEnemyAttack.has_value())
    {
        // Player action: keep the camera where the player already aimed during
        // confirmation. Panning to the caster and straight back added a visible
        // down-then-up reposition without showing anything new.
        ctx.centerOnIso = m_attackResolution.pendingAttack().cameraTarget(
            m_battleMap, m_mapData.tileWidth, m_mapData.tileHeight);
        if (!ctx.centerOnIso)
            ctx.centerOnIso = battleworld::unitCenterIso(
                m_battleMap, m_pendingActor->getPosition(),
                m_mapData.tileWidth, m_mapData.tileHeight);
    }
    else if ((m_pendingResolution == PendingResolution::PlayerConfirmedAttack ||
              (m_pendingResolution == PendingResolution::ResolvingHits &&
               m_attackResolution.areaEffectActive())) && m_pendingActor)
    {
        // A single-bloom skill lands on the blast area, so keep the camera
        // there; an enemy strike keeps the cast beat on the acting unit.
        if (m_pendingResolution == PendingResolution::ResolvingHits &&
            m_attackResolution.areaEffectActive())
            ctx.centerOnIso = m_attackResolution.pendingAttack().cameraTarget(
                m_battleMap, m_mapData.tileWidth, m_mapData.tileHeight);
        if (!ctx.centerOnIso)
            ctx.centerOnIso = battleworld::unitCenterIso(
                m_battleMap, m_pendingActor->getPosition(),
                m_mapData.tileWidth, m_mapData.tileHeight);
    }
    else if (m_pendingResolution == PendingResolution::ResolvingHits)
    {
        ctx.quickCenter = true;
        ctx.centerOnIso = m_attackResolution.currentHitCenter();
    }
    ctx.frameActionMidpoint = false;
    if (ctx.frameActionMidpoint || ctx.phase != BattleCameraController::Phase::Free)
    {
        if (Unit *caster = m_pendingActor ? m_pendingActor : m_session.getCurrentUnit())
            ctx.casterTile = caster->getPosition();
    }
    if (ctx.frameActionMidpoint)
        ctx.focusTile = m_attackResolution.pendingAttack().center();

    if (ctx.phase == BattleCameraController::Phase::ResolutionCast ||
        ctx.phase == BattleCameraController::Phase::ResolutionTrack)
    {
        if (ctx.phase == BattleCameraController::Phase::ResolutionTrack && !ctx.frameActionMidpoint)
        {
            Vec2i focus = ctx.casterTile;
            if (m_pendingResolution == PendingResolution::ResolvingHits)
            {
                if (Unit *hit = m_attackResolution.currentHitTarget())
                    focus = hit->getPosition();
            }
            else if (m_pendingResolution == PendingResolution::EnemyAction &&
                     m_enemyActionResolved && m_pendingTarget)
            {
                focus = m_pendingTarget->getPosition();
            }
            ctx.focusTile = focus;

            ctx.stayOnCaster = !m_attackResolution.pendingSkillId().empty() &&
                               pendingSkill != m_skillDB.end() &&
                               pendingSkill->second.castOncePerArea;
        }
    }

    // Resolution beats must frame the unit at its real elevation. A bare tile
    // anchor sits half a tile (plus the unit float) lower, which made the
    // camera dip and then climb back when the beat handed over.
    if (m_battleMap.isValid(ctx.casterTile.x, ctx.casterTile.y))
        ctx.casterHeight = m_battleMap.at(ctx.casterTile.x, ctx.casterTile.y).height;
    if (m_battleMap.isValid(ctx.focusTile.x, ctx.focusTile.y))
        ctx.focusHeight = m_battleMap.at(ctx.focusTile.x, ctx.focusTile.y).height;

    return ctx;
}

BattleState::DeploymentContext BattleState::makeDeploymentContext()
{
    return DeploymentContext{
        .session = m_session,
        .eventSystem = m_eventSystem,
        .uiManager = m_uiManager,
        .cursor = m_cursor,
        .grid = m_grid,
        .battleMap = m_battleMap,
        .battleDefinition = m_battleDefinition,
        .hoveredUnit = m_hoveredUnit,
        .inspectTargetUnit = m_inspectTargetUnit,
        .unitPanelWindow = m_unitPanelWindow,
        .flowPhase = m_flowPhase,
        .turnState = m_turnState,
        .pendingResolution = m_pendingResolution,
        .pendingActor = m_pendingActor,
        .pendingTarget = m_pendingTarget,
        .pendingActionLabel = m_pendingActionLabel,
        .topBattleText = m_topBattleText,
        .camera = m_camera,
        .mapData = m_mapData,
    };
}

BattleState::MenuContext BattleState::makeMenuContext()
{
    return MenuContext{
        .session = m_session,
        .grid = m_grid,
        .battleMap = m_battleMap,
        .cursor = m_cursor,
        .reachableTiles = m_reachableTiles,
        .reachableCosts = m_reachableCosts,
        .currentRangeRule = m_currentRangeRule,
        .uiManager = m_uiManager,
        .humanTurnPhase = m_humanTurnPhase,
        .flowPhase = m_flowPhase,
        .turnState = m_turnState,
        .skillDB = m_skillDB,
        .selectedSkillId = m_selectedSkillId,
        .moveStartPos = m_moveStartPos,
        .moveStartPointsLeft = m_moveStartPointsLeft,
        .canUndoLastMove = m_canUndoLastMove,
        .inspectTargetUnit = m_inspectTargetUnit,
        .attackResolution = m_attackResolution,
        .deploymentPhase = m_deploymentPhase,
        .sm = m_sm,
        .renderer = m_renderer,
        .topBattleText = m_topBattleText,
        .tutorial = m_request.tutorial,
    };
}

bool BattleState::canActiveUnitMove() const
{
    const Unit *active = m_session.getCurrentUnit();
    if (!active)
        return false;
    return active->getMoveRangeLeft() > 0 && (!active->hasMoved() || active->hasActed());
}

void BattleState::processUIEvents(Unit *active)
{
    auto events = m_uiManager.drainEvents();
    for (const UIEvent &event : events)
    {
        if (event.windowId == WindowId::BattleDialog && event.type == UIEventType::DialogFinished)
        {
            m_dialogueController.notifyDialogFinished();
            m_uiManager.popById(WindowId::BattleDialog);

            // The Accept/Back press that advanced the dialog past its last beat
            // is still "live" for the rest of this frame. Whatever the dialog
            // was covering can read that same edge — most visibly the Wait
            // tip, which opens on top of ChooseFacing: dismissing the tip would
            // otherwise also confirm the facing the tip just told us to choose.
            // Same reasoning as consuming Accept after a menu item fires.
            Input::instance().consumeKey(KeyCode::Accept);
            Input::instance().consumeKey(KeyCode::Back);

            // The action menu was held back so the tip could explain it first
            // (see openBattleMenu); now that the tip is gone, show it.
            if (m_openActionMenuAfterTip)
            {
                m_openActionMenuAfterTip = false;
                m_battleMenu.showBattleMenu(m_tipMenuCanMove, m_tipMenuCanAttack, m_tipMenuCanWait);
            }
            continue;
        }

        if (event.windowId == WindowId::SaveLoadError && event.type == UIEventType::DialogFinished)
        {
            m_uiManager.popById(WindowId::SaveLoadError);
            continue;
        }

        if (m_deploymentPhase.handleUIEvent(event))
            continue;

        if (m_battleMenu.handleUIEvent(event, active))
            continue;

        if (event.type == UIEventType::ActionCanceled)
        {
            if (event.windowId == WindowId::BattleInspect ||
                event.windowId == WindowId::Equipment ||
                event.windowId == WindowId::PartyDetail)
            {
                m_uiManager.popById(event.windowId);
                continue;
            }
        }
    }
}

void BattleState::preparePendingAttack(Unit *active, Vec2i targetPos, Unit *directTarget, const SkillData *skill)
{
    m_attackResolution.prepare(active, targetPos, directTarget, skill);
}

bool BattleState::isActionCameraReady()
{
    const auto focus = makeCameraContext().centerOnIso;
    return focus && m_battleCamera.isCenteredOn(m_camera, m_camera.getViewportSize(), *focus);
}

void BattleState::focusActionUnit(const Unit &unit)
{
    const Vec2i tile = unit.getPosition();
    const int height = m_battleMap.isValid(tile.x, tile.y)
                           ? m_battleMap.at(tile.x, tile.y).height : 0;
    m_battleCamera.startTurnFocus(tile, height);
}

void BattleState::flashInvalidTarget()
{
    m_invalidFlashTimer = INVALID_FLASH_DURATION;
}

void BattleState::maybeShowBattleControlsTutorial()
{
    PartyContext &ctx = PartyContext::instance();
    if (ctx.battleControlsTutorialShown())
        return;
    if (m_playerControlMode != PlayerControlMode::Human)
        return;

    ctx.markBattleControlsTutorialShown();

    // Tutorial duels don't dump a static block of controls at the player —
    // they teach contextually via maybeShowTutorialTip() as the player acts.
    if (m_request.tutorial)
    {
        maybeShowTutorialTip(TutorialTip::Welcome);
        return;
    }

    std::vector<DialogWindow::Line> lines;
    lines.push_back(DialogWindow::Line{.speaker = "Controls", .text = "Move the cursor: WASD / Arrow keys.  Open the action menu for the active unit: Accept (Enter / Space)."});
    lines.push_back(DialogWindow::Line{.speaker = "Controls", .text = "Menu options: Move, Attack, Skills, Defend, Wait.  Confirm choices: Accept.  Cancel / back out: Esc."});
    lines.push_back(DialogWindow::Line{.speaker = "Controls", .text = "Inspect any unit on the field with Details (Tab).  Defend or Wait ends your turn."});

    auto *dialog = m_uiManager.push<DialogWindow>(WindowId::BattleDialog);
    dialog->setFont(FontManager::instance().get(FontRole::Body));
    dialog->start(std::move(lines));
}

bool BattleState::maybeShowTutorialTip(TutorialTip tip)
{
    if (!m_request.tutorial)
        return false;

    std::vector<DialogWindow::Line> lines;
    const auto addLine = [&lines](const char *text)
    {
        lines.push_back(DialogWindow::Line{.speaker = "Tutorial", .text = text});
    };

    switch (tip)
    {
    case TutorialTip::Deploy:
        if (m_tutorialDeployTipShown)
            return false;
        m_tutorialDeployTipShown = true;
        addLine("Deployment — place your unit on a highlighted tile, then press Esc and choose Start Battle.");
        break;
    case TutorialTip::Welcome:
        // Deliberately does NOT say "press Enter on your unit" — discovering that
        // is the point of the first real turn. The enemy opens the duel, so by
        // the time control arrives the player already knows which unit is theirs.
        // Split over two prompts: the opening tip used to overflow the dialog
        // box and lose its last line.
        addLine("Follow the tips — they appear as you act. The unit acting now is on the left; the Turn Queue on the right shows who moves next.");
        addLine("Move the cursor with the arrow keys, and dismiss each tip with Enter or Space.");
        break;
    case TutorialTip::ActionMenu:
        if (m_tipActionMenuShown)
            return false;
        m_tipActionMenuShown = true;
        addLine("Your unit's turn. Pick one: Move, Attack, Skills, Defend, Wait. Accept confirms, Esc backs out.");
        break;
    case TutorialTip::Move:
        if (m_tipMoveShown)
            return false;
        m_tipMoveShown = true;
        addLine("Move — any highlighted tile is in range. Accept walks there; opening the menu undoes a move.");
        break;
    case TutorialTip::Attack:
        if (m_tipAttackShown)
            return false;
        m_tipAttackShown = true;
        addLine("Attack — the highlighted area is your reach. Advance onto an enemy and confirm the strike.");
        break;
    case TutorialTip::Defend:
        if (m_tipDefendShown)
            return false;
        m_tipDefendShown = true;
        addLine("Defend — your unit hunkers down and takes far less damage until its next turn.");
        break;
    case TutorialTip::Wait:
        if (m_tipWaitShown)
            return false;
        m_tipWaitShown = true;
        addLine("Wait — end your turn. Choose a facing with the arrows, then confirm with Accept.");
        break;
    case TutorialTip::Skill:
        if (m_tipSkillShown)
            return false;
        m_tipSkillShown = true;
        addLine("Skills — special moves that cost MP. Pick one, aim like an attack, and confirm.");
        break;
    }

    if (lines.empty())
        return false;

    m_uiManager.popById(WindowId::BattleDialog);
    auto *dialog = m_uiManager.push<DialogWindow>(WindowId::BattleDialog);
    dialog->setFont(FontManager::instance().get(FontRole::Body));
    // A tutorial tip is the only thing on screen: nothing underneath it renders,
    // so a unit-detail window still open from deployment can't show a portrait
    // behind the text.
    dialog->setBlockRenderBelow(true);
    dialog->start(std::move(lines));
    return true;
}

void BattleState::showDialogueFromEvent(const std::string &text)
{
    m_uiManager.popById(WindowId::BattleDialog);
    auto *dialog = m_uiManager.push<DialogWindow>(WindowId::BattleDialog);
    dialog->setFont(FontManager::instance().get(FontRole::Body));
    dialog->start({DialogWindow::Line{.speaker = "System", .text = text}});
}

void BattleState::spawnEnemyFromEvent(const std::string &templatePath)
{
    Vec2i spawnPos{0, 0};
    bool found = false;
    for (const auto &pair : m_battleMap.enemySpawnsByTeam)
    {
        for (GameTile *tile : pair.second)
        {
            if (!tile)
                continue;
            Vec2i pos{tile->col, tile->row};
            if (!m_grid.isValid(pos) || m_grid.getTile(pos).occupied)
                continue;

            spawnPos = pos;
            found = true;
            break;
        }
        if (found)
            break;
    }

    if (!found)
    {
        LOG_ERROR("Battle", "Cannot spawn reinforcement %s: no free spawn tile", templatePath.c_str());
        return;
    }

    if (m_session.spawnUnit(UnitSpawn{
            .unitFilePath = templatePath,
            .startPos = spawnPos,
            .team = 2,
        }))
        m_grid.getTile(spawnPos).occupied = true;
}

void BattleState::onExit()
{
    m_deploymentPhase.resetOnExit();

    m_uiManager.clear();
    m_unitPanelWindow = nullptr;
    m_inspectTargetUnit = nullptr;
    m_combatAnimations.clear();

    delete m_tileset;
    m_tileset = nullptr;
    m_combatAnimations.clear();
    m_combatVfx.unload();

    m_battleMap.clear();
}

// ─────────────────────────────────────────────────────────────────────────────
// Input Pass
// ─────────────────────────────────────────────────────────────────────────────

void BattleState::handleInput()
{
    const Input &input = Input::instance();

    if (m_pendingHumanWalk || m_battleCamera.isBattleIntroActive() ||
        (!m_request.tutorial && m_flowPhase == BattleFlowPhase::Combat &&
         m_layout.mode == BattleLayoutMode::Framed))
        return;

#ifdef _DEBUG
    if (input.isKeyPressed(KeyCode::Pause, false))
    {
        m_showCameraDebug = !m_showCameraDebug;
        Input::instance().consumeKey(KeyCode::Pause);
    }
#endif

    if (m_showDefeatOverlay || m_showVictoryOverlay)
    {
        // Fading out: input is locked; the onComplete handler swaps the scene.
        if (m_battleEndFading)
            return;

        if (input.isKeyPressed(KeyCode::Accept, false) ||
            input.isKeyPressed(KeyCode::Back, false) ||
            input.isKeyPressed(KeyCode::Advance, false))
        {
            const bool won = m_showVictoryOverlay;
            const bool tutorialRetry = !won && m_request.tutorial && !m_tutorialQuitRequested;
            m_battleLeaveWin = won;
            m_battleLeaveTutorialRetry = tutorialRetry;
            m_battleEndFading = true;

            // Take the panel down first so the fade-out dims the battlefield
            // itself, instead of leaving a bright VICTORY box sitting on top
            // of a darkening screen for the whole transition.
            m_showVictoryOverlay = false;
            m_showDefeatOverlay = false;
            m_transition.start({
                .transition = ScreenTransitions::FadeOut,
                .duration = 0.5f,
                .easing = easeInOut,
                .onComplete = [this]()
                {
                    m_battleEndFading = false;
                    if (m_battleLeaveTutorialRetry)
                    {
                        // Tutorial duels re-run until won so a fresh game can't
                        // strand the player at a loss. Use the system-menu Quit
                        // to skip back to the world map instead.
                        m_battleLeaveTutorialRetry = false;
                        BattleRequest retryRequest = m_request;
                        retryRequest.resumePayload.clear();
                        m_sm.replace(std::make_unique<BattleState>(
                            m_sm, m_renderer, std::move(retryRequest), m_onBattleFinished));
                    }
                    else if (m_onBattleFinished)
                        m_onBattleFinished(m_battleLeaveWin);
                    else
                        m_sm.replace(std::make_unique<MainMenuState>(m_sm, m_renderer, true));
                }});
        }
        return;
    }

    if (m_transition.isActive())
        return;

    if (m_pendingResolution == PendingResolution::PlayerConfirmedAttack ||
        m_pendingResolution == PendingResolution::ResolvingHits)
    {
        Input::instance().consumeKey(KeyCode::Accept);
        Input::instance().consumeKey(KeyCode::Q);
        Input::instance().consumeKey(KeyCode::E);
        return;
    }

    // ── Cast confirmation ────────────────────────────────────────────────
    // The player has locked a tile: the splash is fixed and the preview box is
    // up. Q/E walk the focus through every unit caught in it so each one can
    // be read in turn, Accept casts, Back unlocks the tile again. The preview
    // box IS the confirmation — there is deliberately no confirm window here.
    if (m_flowPhase == BattleFlowPhase::Combat &&
        m_humanTurnPhase == HumanTurnPhase::AttackConfirm &&
        m_turnState == TurnState::ProcessingTurn)
    {
        Unit *actor = m_session.getCurrentUnit();

        if (input.isKeyPressed(KeyCode::Q, false) || input.isKeyPressed(KeyCode::E, false))
        {
            const int dir = input.isKeyPressed(KeyCode::E, false) ? 1 : -1;
            m_attackResolution.cycleFocus(dir);
            m_attackResolution.updatePreview(actor);
            Input::instance().consumeKey(KeyCode::Q);
            Input::instance().consumeKey(KeyCode::E);
            return;
        }

        if (input.isKeyPressed(KeyCode::Back, false))
        {
            // Undo the lock: put the cursor back on the blast centre the player
            // originally chose, so re-targeting starts from that tile instead
            // of wherever the last focused AoE target happened to be.
            const Vec2i center = m_attackResolution.pendingAttack().center();
            const auto skill = m_skillDB.find(m_attackResolution.pendingSkillId());
            const bool global = skill != m_skillDB.end() && skill->second.targetsAll();
            m_attackResolution.cancel();
            m_cursor.setPosition(center);
            if (!global)
                m_battleCamera.releaseFocusToCursor();
            m_damagePreview.hide();
            if (global)
            {
                m_selectedSkillId.clear();
                m_humanTurnPhase = HumanTurnPhase::ActionMenu;
                if (Unit *active = m_session.getCurrentUnit())
                {
                    m_cursor.setPosition(active->getPosition());
                    focusActionUnit(*active);
                }
                m_battleMenu.showSkillMenu();
            }
            else
                m_humanTurnPhase = HumanTurnPhase::AttackTarget;
            Input::instance().consumeKey(KeyCode::Back);
            return;
        }

        if (input.isKeyPressed(KeyCode::Accept, false))
        {
            const SkillData *skill = nullptr;
            if (!m_attackResolution.pendingSkillId().empty())
            {
                auto it = m_skillDB.find(m_attackResolution.pendingSkillId());
                if (it != m_skillDB.end())
                    skill = &it->second;
            }

            // TODO: display skill animation
            m_pendingActionLabel = skill ? skill->name : "Attack";
            m_topBattleText = m_pendingActionLabel;
            m_pendingActor = actor;
            m_pendingTarget = m_attackResolution.pendingAttack().focusedTarget();
            m_pendingResolution = PendingResolution::PlayerConfirmedAttack;
            m_damagePreview.hide();
            m_turnTimer = std::max(Tuning::Camera::kCasterHoldSeconds,
                                   Tuning::Camera::kFocusMinimumDelaySeconds);
            m_turnState = TurnState::WaitingForAnimation;
            Input::instance().consumeKey(KeyCode::Accept);
            return;
        }
    }

    if (input.isKeyPressed(KeyCode::Back, false))
    {
        // Anything open on the UI stack already handles its own Back key and
        // emits its own cancellation event (ActionCanceled / ConfirmResult
        // with confirmed=false / etc.) — processUIEvents() already knows how
        // to react to every one of these. Forwarding generically means Back
        // always does exactly what the topmost window itself defines Back to
        // mean (e.g. DialogWindow advances its text instead of being torn
        // down mid-line), instead of BattleState re-deriving "what's open"
        // by checking window IDs one by one.
        //
        // Checked BEFORE the "grabbed unit" fallback below: if the Inspect
        // window (or any other modal) is open while a unit is also grabbed,
        // the first Back should close that window, not release the grab.
        if (m_uiManager.hasBlockingWindow())
        {
            // nullptr before combat (empty queue) and after every unit is
            // gone — processUIEvents() treats "no active unit" as "no
            // tactical context", which is exactly right for those phases.
            Unit *active = m_session.getCurrentUnit();

            // The action menu specifically should not be cancellable via
            // Back once the active unit has committed to its action and
            // there's no move left to undo — there's nothing meaningful to
            // go ActionId::Back to at that point.
            if (m_uiManager.hasWindow(WindowId::BattleActionMenu) &&
                active && active->hasActed() && !m_canUndoLastMove)
                return;

            m_uiManager.handleInput(input);
            processUIEvents(active);
            return;
        }

        // Not a UI window — deployment's own "unit currently grabbed" state.
        if (m_flowPhase == BattleFlowPhase::Deployment && m_deploymentPhase.hasGrabbedUnit())
        {
            m_deploymentPhase.releaseGrabbedUnit();
            return;
        }

        if (m_flowPhase == BattleFlowPhase::Deployment && m_deploymentPhase.isChoosingFacing())
        {
            // ESC during facing choice undoes the placement — no system menu.
            m_deploymentPhase.undoFacingChoice();
            return;
        }

        if (m_flowPhase == BattleFlowPhase::Deployment)
        {
            m_battleMenu.showSystemMenu();
            return;
        }

        // Mid-action (targeting/moving): ESC cancels the action, not open the menu.
        if (m_humanTurnPhase == HumanTurnPhase::MoveTarget ||
            m_humanTurnPhase == HumanTurnPhase::AttackTarget)
        {
            const bool wasAttackTarget = (m_humanTurnPhase == HumanTurnPhase::AttackTarget);
            m_attackResolution.cancel();
            m_humanTurnPhase = HumanTurnPhase::ActionMenu;

            const Unit *active = m_session.getCurrentUnit();
            if (active)
            {
                m_cursor.setPosition(active->getPosition());
                focusActionUnit(*active);
            }
            const bool canAttack = active && !active->hasActed();

            // "Regret" while aiming a learned skill: drop back to the skill
            // submenu. The basic attack is also aimed through the same phase,
            // but it has no submenu of its own, so it returns to the action
            // menu like it always did.
            if (wasAttackTarget)
                m_selectedSkillId.clear();
            openBattleMenu(canActiveUnitMove(), canAttack, true, KeyCode::Back);
            return;
        }

        // Only in free-cursor mode does ESC open the system menu.
        if (m_humanTurnPhase == HumanTurnPhase::FreeCursor)
            m_battleMenu.showSystemMenu();
        // Wait's facing picker: Esc undoes Wait (back to the action menu)
        // while the unit still has something to do; with a spent turn there
        // is nothing to go back to, so Esc confirms instead. Handled here in
        // the Back block — alongside the Move/AttackTarget cancels — rather
        // than in tactical input, so the edge can't be eaten upstream.
        else if (m_humanTurnPhase == HumanTurnPhase::ChooseFacing)
        {
            Unit *pickerActive = m_session.getCurrentUnit();
            if (pickerActive && pickerActive->getTeam() == 0)
            {
                LOG_INFO("Battle", "ChooseFacing Back pressed (phase ok)");
                if (m_battleMenu.cancelWaitToMenu())
                    return;
                m_damagePreview.hide();
                m_topBattleText.clear();
                m_humanTurnPhase = HumanTurnPhase::ActionMenu;
                Input::instance().consumeKey(KeyCode::Back);
                advanceToNextUnit();
                m_turnState = TurnState::Idle;
            }
        }
        return;
    }

    // 2. Toggle AI / Human control
    if (input.isKeyPressed(KeyCode::DebugToggle))
    {
        if (m_pendingResolution != PendingResolution::None || isActionPlaying())
        {
            LOG_INFO("Battle", "Cannot switch control while an action is playing");
            Input::instance().consumeKey(KeyCode::DebugToggle);
            return;
        }
        if (m_playerControlMode == PlayerControlMode::AI)
        {
            m_playerControlMode = PlayerControlMode::Human;
            LOG_INFO("Battle", "Switched to Human control");
        }
        else
        {
            m_playerControlMode = PlayerControlMode::AI;
            LOG_INFO("Battle", "Switched to AI control (immediate takeover)");
            Unit *active = m_session.getCurrentUnit();
            if (active && active->getTeam() == 0 && !active->isDead() &&
                m_turnState == TurnState::ProcessingTurn)
            {
                m_battleMenu.closeAllMenus();
                m_humanTurnPhase = HumanTurnPhase::ActionMenu;
                beginAutomatedTurn(*active);
            }
        }
    }

    // Resolved before the UI pass: a window event can flip the flow phase
    // (Start Battle) or end the battle (Quit) mid-frame, and the Accept press
    // that caused it must not leak into the tactical input below.
    const bool deploying = m_flowPhase == BattleFlowPhase::Deployment;
    Unit *active = nullptr;
    if (m_flowPhase == BattleFlowPhase::Combat)
        active = m_session.getCurrentUnit();

    m_uiManager.handleInput(input);
    processUIEvents(active);

    if (deploying || m_battleEndPending)
        return;

    if (m_uiManager.hasBlockingWindow())
        return;

    // 4. Tactical input
    m_humanTurn.handleActiveTurn(input);
}

// ─────────────────────────────────────────────────────────────────────────────
// Update
// ─────────────────────────────────────────────────────────────────────────────

void BattleState::update(float dt)
{
    m_statusIndicatorTime += std::max(dt, 0.0f);
    // The window can be resized (or moved between window modes) mid-battle;
    // when the native output size changes, rebuild the framed layout so the
    // rails and the crisp integer world scaling stay correct.
    const Vec2i outputSize = m_renderer->getOutputSize();
    const BattleLayoutMode desiredLayoutMode = m_flowPhase == BattleFlowPhase::Deployment
                                                   ? BattleLayoutMode::Framed
                                                   : BattleLayoutMode::Fullscreen;
    if (outputSize.x != m_layout.output.x || outputSize.y != m_layout.output.y ||
        desiredLayoutMode != m_layout.mode)
        applyBattleLayout(computeBattleLayout(outputSize.x, outputSize.y, desiredLayoutMode));

    // Snapshot old state for precise camera rendering interpolation frames
    m_previousCamera = m_camera;

    if (!m_battleCamera.isBattleIntroActive())
    {
        m_movementAnimation.update(dt);
        m_combatAnimations.update(dt);
        m_floatingText.update(dt);
    }

    // Invalid-target flash decay. Kept here rather than in the confirm path so
    // it plays out even while the cursor is being moved again.
    if (m_invalidFlashTimer > 0.0f)
        m_invalidFlashTimer = std::max(0.0f, m_invalidFlashTimer - dt);

    if (m_transition.isActive())
    {
        m_uiManager.update(dt);
        m_transition.update(dt);
        return;
    }

    if (m_battleCamera.isBattleIntroActive())
    {
        m_battleCamera.updateBattleIntro(dt, m_camera);
        if (!m_battleCamera.isBattleIntroActive())
        {
            if (const Unit *first = m_session.getCurrentUnit())
                focusActionUnit(*first);
        }
        return;
    }

    m_uiManager.update(dt);

    // A won/lost battle only raises its overlay once the last damage number and
    // hit ring have finished. Runs before the overlay early-return so the flip
    // still happens on the frame the VFX drain.
    if (m_battleEndPending)
    {
        updatePendingBattleEnd();
        if (m_showVictoryOverlay || m_showDefeatOverlay)
            return;
    }

    // One-shot per battle (and once per new game via the PartyContext flag):
    // the first time combat really starts, explain the controls. The dialog
    // is a blocking window, so no tactical input runs until the player closes
    // it — see handleInput()'s hasBlockingWindow() guard.
    if (m_battleTutorialPending && m_flowPhase == BattleFlowPhase::Combat)
    {
        // Don't show unit panels before the tutorial dialog appears
        if (m_unitPanelWindow)
            m_unitPanelWindow->clearPanels();
        m_battleTutorialPending = false;
        maybeShowBattleControlsTutorial();
    }

    if (m_flowPhase == BattleFlowPhase::Deployment)
    {
        m_deploymentElapsed += dt;
        if (m_request.tutorial && !m_tutorialDeployTipShown)
            maybeShowTutorialTip(TutorialTip::Deploy);
        m_deploymentPhase.update(dt);
        // Deployment returns early, above the shared camera drive further down,
        // so it has to be driven here as well — otherwise nothing moves the
        // camera during placement and the cursor can walk off screen.
        updateCamera(dt);
        return;
    }

    if (m_showDefeatOverlay || m_showVictoryOverlay)
        return;

    // Still waiting on the finishing blow's VFX: freeze the turn machine and
    // input rather than letting the next unit start behind the pause.
    if (m_battleEndPending)
        return;

    // ── Human control phases ────────────────────────────────────────────
    if (m_playerControlMode == PlayerControlMode::Human &&
        m_turnState == TurnState::ProcessingTurn)
    {
        if (m_humanTurnPhase == HumanTurnPhase::MoveTarget)
        {
            // The player is choosing a destination tile.
            // The cursor is already being updated by the normal cursor call below.
            // We just need to show reachable tiles (optional: draw debug overlay).
            // No additional per-frame logic needed here; Accept is handled in handleActiveTurn.
        }
        else if (m_humanTurnPhase == HumanTurnPhase::AttackTarget)
        {
            // The player is selecting an enemy to attack.
            // Again, cursor movement is handled normally.
        }
    }

    if (m_uiManager.hasBlockingWindow())
    {
        updateCamera(dt);
        return;
    }

    // ── CURSOR UPDATE ────────────────────────────────────────────────────────
    // This internally reads the arrow keys/WASD, handles the Fire Emblem-style
    // hold-to-repeat delays, and clamps itself within the map bounds!
    // While choosing a facing the cursor is frozen (and hidden) so the arrow
    // keys exclusively drive the facing picker instead.
    // While a tile is locked in (cast confirmation) the cursor is frozen: the
    // splash is already built around that tile and Q/E move the preview focus
    // instead, so letting the arrow keys wander would only move a sprite that
    // no longer means anything.
    if (!m_pendingHumanWalk &&
        m_humanTurnPhase != HumanTurnPhase::ChooseFacing &&
        m_humanTurnPhase != HumanTurnPhase::AttackConfirm)
        m_cursor.update(m_battleMap.cols(), m_battleMap.rows(), dt);

    // Track unit under cursor
    Vec2i cursorPos = m_cursor.getPosition();

    // ── Camera ───────────────────────────────────────────────────────────────
    if (m_pendingResolution == PendingResolution::ResolvingHits)
        m_attackResolution.refreshTargetPositions();
    updateCamera(dt);

    if (m_pendingHumanWalk)
    {
        const PendingHumanWalk &pending = *m_pendingHumanWalk;
        if (m_session.unitGeneration(pending.unit) != pending.generation)
        {
            LOG_WARN("Battle", "Canceled player movement: unit is no longer available");
            m_pendingHumanWalk.reset();
        }
        else
        {
            const Vec2f focus = battleworld::unitCenterIso(
                m_battleMap, pending.unit->getPosition(), m_mapData.tileWidth, m_mapData.tileHeight);
            if (m_battleCamera.isCenteredOn(m_camera, m_camera.getViewportSize(), focus))
            {
                PendingHumanWalk ready = std::move(*m_pendingHumanWalk);
                m_pendingHumanWalk.reset();
                beginUnitWalk(ready.unit, ready.destination, false, std::move(ready.onComplete));
            }
        }
    }

    m_hoveredUnit = unitAt(m_session.getUnitPtrs(), cursorPos);

    // The turn-state machine only applies to combat: before startCombatPhase()
    // there is no queue (getCurrentUnit() would return nullptr) and after it
    // the overlays below own the screen.
    if (m_flowPhase != BattleFlowPhase::Combat)
        return;

    // Turn state machine simulation loops
    switch (m_turnState)
    {
    case TurnState::Idle:
        // Reaching this line already implies m_flowPhase == Combat (guarded
        // above) and m_units populated (guaranteed by startCombatPhase()) —
        // no separate "is there anything to process" check needed. This was
        // the exact false "combat is ready" signal that caused the assert.
        m_turnState = TurnState::ProcessingTurn;
        processCurrentTurn();
        break;

    case TurnState::WaitingForAnimation:
        m_turnTimer -= dt;
        if (m_turnTimer <= 0.0f)
        {
            if (m_pendingResolution == PendingResolution::ResolvingHits &&
                m_attackResolution.areaEffectActive())
            {
                m_attackResolution.finishAreaEffect();
                m_turnTimer = std::max(Tuning::Camera::kTargetHoldSeconds,
                                       Tuning::Camera::kFocusMinimumDelaySeconds);
                break;
            }
            if (m_pendingResolution == PendingResolution::ResolvingHits &&
                m_attackResolution.hasPendingAdvance())
            {
                m_attackResolution.advanceFocus();
                m_turnTimer = std::max(Tuning::Camera::kTargetHoldSeconds,
                                       Tuning::Camera::kFocusMinimumDelaySeconds);
                break;
            }
            if ((m_pendingResolution == PendingResolution::PlayerConfirmedAttack ||
                 (m_pendingResolution == PendingResolution::ResolvingHits &&
                  m_attackResolution.currentHitCenter())) &&
                !isActionCameraReady())
                break;
            if (m_pendingResolution == PendingResolution::PlayerConfirmedAttack)
            {
                const SkillData *skill = nullptr;
                if (!m_attackResolution.pendingSkillId().empty())
                {
                    auto it = m_skillDB.find(m_attackResolution.pendingSkillId());
                    if (it != m_skillDB.end())
                        skill = &it->second;
                }

                Unit *active = m_pendingActor ? m_pendingActor : m_session.getCurrentUnit();
                const bool enemyAction = m_pendingEnemyAttack.has_value();
                m_attackResolution.beginResolution(active, skill, enemyAction,
                                                   enemyAction ? &*m_pendingEnemyAttack : nullptr);
                m_pendingEnemyAttack.reset();
                break;
            }

            if (m_pendingResolution == PendingResolution::ResolvingHits)
            {
                // First processNextResult() call = the cast beat is over and
                // the first target's effect begins — from here the camera
                // snaps focus target-to-target.
                if (m_cameraPhase == BattleCameraController::Phase::ResolutionCast)
                    m_cameraPhase = BattleCameraController::Phase::ResolutionTrack;
                m_attackResolution.processNextResult();
                break;
            }

            if (m_pendingResolution == PendingResolution::EnemyAction)
            {
                Unit *active = m_pendingActor ? m_pendingActor : m_session.getCurrentUnit();
                if (!active || active->isDead())
                {
                    finishEnemyAction();
                    break;
                }

                // The rolled attack already played (damage + VFX + pause): now
                // just close the turn out.
                if (m_enemyActionResolved)
                {
                    m_enemyActionResolved = false;
                    finishEnemyAction();
                    break;
                }

                const SkillData basicAttack = basicAttackSkill();
                EnemyAI::EnemyTurnPlan plan = EnemyAI::planTurn(*active, m_grid, m_battleMap,
                                                              m_session.getUnitPtrs(), &basicAttack);

                // Parked here (no-op case in the switch) until the walk (if
                // any) finishes and its onComplete callback below resumes
                // the turn — same pattern as the player's MoveTarget path.
                m_turnState = TurnState::ProcessingTurn;

                if (plan.wantsToMove)
                {
                    beginUnitWalk(active, plan.destination, true,
                                  [this, active, plan]()
                                  {
                                      resolveEnemyAttack(*active, plan);
                                  });
                }
                else
                {
                    resolveEnemyAttack(*active, plan);
                }
                break;
            }

            advanceToNextUnit();
            m_turnState = TurnState::Idle;
        }
        break;

    case TurnState::ProcessingTurn:
        break;
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Turn logic
// ─────────────────────────────────────────────────────────────────────────────

void BattleState::startBattleEnd(bool playerWon)
{
    if (m_transition.isActive() || m_battleEndPending ||
        m_showVictoryOverlay || m_showDefeatOverlay)
        return;

    m_battleMenu.closeAllMenus();
    m_uiManager.popById(WindowId::BattleDialog);
    m_openActionMenuAfterTip = false;

    // Defer the overlay (and its rewards/event emission) until the queued
    // damage numbers and hit rings have played out — otherwise the victory
    // screen lands on top of the finishing blow's VFX and cuts them off.
    m_battleEndPending = true;
    m_battleEndPendingWin = playerWon;
    m_turnState = TurnState::Idle;
}

// Called every frame while a battle end is pending: flips the overlay on once
// no floating text / combat VFX are left in flight.
void BattleState::updatePendingBattleEnd()
{
    if (!m_battleEndPending)
        return;

    if (m_combatAnimations.isActive() || !m_floatingText.getEntries().empty())
        return;

    m_battleEndPending = false;

    if (m_battleEndPendingWin)
    {
        m_playerWon = true;
        m_showVictoryOverlay = true;
        m_eventSystem.emit(BattleTriggerType::OnVictory);
        applyVictoryRewards();
    }
    else
    {
        m_playerWon = false;
        m_showDefeatOverlay = true;
        m_eventSystem.emit(BattleTriggerType::OnDefeat);
    }
}

bool BattleState::checkVictory() const
{
    // Single source of truth: BattleSession::checkResult() is refreshed
    // right after every point where a unit could die (player attacks via
    // finishAttackResolution(), enemy attacks via the EnemyAI call sites in
    // update()/handleInput()) — so the cached result here is always current.
    // This also means victory now respects whatever BattleVictoryRule the
    // BattleDefinition set (KillAll / KillBoss / SurviveTurns), not just a
    // hardcoded "all enemies dead".
    return m_session.getResult() == BattleResult::Victory;
}

bool BattleState::checkDefeat() const
{
    return m_session.getResult() == BattleResult::Defeat;
}

void BattleState::quitFromSystemMenu()
{
    // Marks a tutorial quit so the defeat-overlay dismiss skips the retry
    // loop and hands control back to the world map (see handleInput()).
    m_tutorialQuitRequested = true;
    startBattleEnd(false);
}

bool BattleState::canSaveBattle() const
{
    const Unit *active = m_session.getCurrentUnit();
    return !m_request.resumedFromOneTimeSave &&
           m_flowPhase == BattleFlowPhase::Combat &&
           m_playerControlMode == PlayerControlMode::Human &&
           m_humanTurnPhase == HumanTurnPhase::FreeCursor &&
           m_turnState == TurnState::ProcessingTurn &&
           m_pendingResolution == PendingResolution::None &&
           active && !active->isDead() && active->getTeam() == 0 &&
           !m_uiManager.hasBlockingWindow() &&
           !m_transition.isActive() && !m_battleCamera.isBattleIntroActive() &&
           !m_battleEndPending && !m_battleEndFading &&
           !m_showVictoryOverlay && !m_showDefeatOverlay &&
           !isActionPlaying() && !m_combatAnimations.isActive();
}

void BattleState::saveAndQuitFromSystemMenu()
{
    if (!canSaveBattle())
    {
        LOG_ERROR("Battle", "Battle save requested outside a stable player-control state");
        auto *dialog = m_uiManager.push<DialogWindow>(WindowId::SaveLoadError);
        dialog->setFont(FontManager::instance().get(FontRole::Body));
        dialog->start({DialogWindow::Line{
            .speaker = "Save",
            .text = "Battle saving is only available while waiting for your move."}});
        return;
    }

    PartyContext &party = PartyContext::instance();
    party.ensureInitialized();
    CampaignSave campaign;
    campaign.worldNodeId = m_request.returnWorldNodeId;
    campaign.gold = party.gold();
    campaign.roster = party.roster().units();
    campaign.partyMemberIds = party.party().memberIds();
    campaign.inventoryJson = party.inventory().toJson();
    campaign.questLogJson = party.questLog().toJson();
    campaign.controlsTutorialShown = party.controlsTutorialShown();
    campaign.battleControlsTutorialShown = party.battleControlsTutorialShown();

    BattleSnapshot snapshot;
    snapshot.mapPath = m_request.mapPath;
    snapshot.returnWorldNodeId = m_request.returnWorldNodeId;
    snapshot.tutorial = m_request.tutorial;
    snapshot.session = m_session.snapshot();
    snapshot.map = m_battleMap.snapshot();
    snapshot.events = m_eventSystem.snapshot();
    snapshot.randomState = CombatSystem::randomState();
    snapshot.pendingRewardXp = m_pendingRewardXp;
    snapshot.cursorPosition = m_cursor.getPosition();
    snapshot.cameraOffset = m_camera.getOffset();
    snapshot.worldZoom = m_worldZoom;
    snapshot.cameraRotation = static_cast<int>(m_camera.getRotation());
    snapshot.moveStartPosition = m_moveStartPos;
    snapshot.moveStartPointsLeft = m_moveStartPointsLeft;
    snapshot.canUndoLastMove = m_canUndoLastMove;
    snapshot.selectedSkillId = m_selectedSkillId;
    snapshot.battleTutorialPending = m_battleTutorialPending;
    snapshot.tutorialDeployTipShown = m_tutorialDeployTipShown;
    snapshot.tutorialTips = {m_tipActionMenuShown, m_tipMoveShown, m_tipAttackShown,
                             m_tipDefendShown, m_tipWaitShown, m_tipSkillShown};
    snapshot.topBattleText = m_topBattleText;

    if (!SaveManager::instance().saveBattle(campaign, BattleSaveCodec::encode(snapshot)))
    {
        LOG_ERROR("Battle", "Unable to write the battle save");
        auto *dialog = m_uiManager.push<DialogWindow>(WindowId::SaveLoadError);
        dialog->setFont(FontManager::instance().get(FontRole::Body));
        dialog->start({DialogWindow::Line{
            .speaker = "Save",
            .text = "Unable to save the battle. Check disk access and try again."}});
        return;
    }

    LOG_INFO("Battle", "Saved battle and returned to title");
    m_sm.replace(std::make_unique<MainMenuState>(m_sm, m_renderer, true));
}

bool BattleState::restoreBattleSnapshot(const std::string &payload)
{
    try
    {
        BattleSnapshot snapshot;
        if (!BattleSaveCodec::decode(nlohmann::json::parse(payload), snapshot))
            return false;
        if (snapshot.mapPath != m_request.mapPath ||
            snapshot.returnWorldNodeId != m_request.returnWorldNodeId ||
            snapshot.tutorial != m_request.tutorial ||
            snapshot.session.result != BattleResult::Ongoing ||
            snapshot.session.timeline.empty() ||
            !m_battleMap.isValid(snapshot.cursorPosition.x, snapshot.cursorPosition.y))
            return false;

        if (!m_session.restore(snapshot.session) ||
            !m_battleMap.restore(snapshot.map) ||
            !m_eventSystem.restore(snapshot.events) ||
            !CombatSystem::restoreRandomState(snapshot.randomState))
            return false;

        Unit *active = m_session.getCurrentUnit();
        if (!active || active->isDead() || active->getTeam() != 0)
            return false;
        for (const Unit &unit : m_session.getUnits())
            if (!m_battleMap.isValid(unit.getPosition().x, unit.getPosition().y))
                return false;

        for (int row = 0; row < m_grid.getHeight(); ++row)
            for (int col = 0; col < m_grid.getWidth(); ++col)
                m_grid.getTile(Vec2i{col, row}).occupied = false;
        for (Unit *unit : m_session.getUnitPtrs())
            m_grid.getTile(unit->getPosition()).occupied = true;

        m_pendingRewardXp = std::move(snapshot.pendingRewardXp);
        m_cursor.setPosition(snapshot.cursorPosition);
        m_worldZoom = snapshot.worldZoom;
        applyWorldZoom();
        m_camera.setRotation(static_cast<Camera::Rotation>(snapshot.cameraRotation));
        m_camera.setOffset(snapshot.cameraOffset);
        m_previousCamera = m_camera;
        m_moveStartPos = snapshot.moveStartPosition;
        m_moveStartPointsLeft = snapshot.moveStartPointsLeft;
        m_canUndoLastMove = snapshot.canUndoLastMove;
        m_selectedSkillId = std::move(snapshot.selectedSkillId);
        m_battleTutorialPending = snapshot.battleTutorialPending;
        m_tutorialDeployTipShown = snapshot.tutorialDeployTipShown;
        m_tipActionMenuShown = snapshot.tutorialTips[0];
        m_tipMoveShown = snapshot.tutorialTips[1];
        m_tipAttackShown = snapshot.tutorialTips[2];
        m_tipDefendShown = snapshot.tutorialTips[3];
        m_tipWaitShown = snapshot.tutorialTips[4];
        m_tipSkillShown = snapshot.tutorialTips[5];
        m_topBattleText = std::move(snapshot.topBattleText);
        m_flowPhase = BattleFlowPhase::Combat;
        m_playerControlMode = PlayerControlMode::Human;
        m_humanTurnPhase = HumanTurnPhase::FreeCursor;
        m_turnState = TurnState::ProcessingTurn;
        if (m_unitPanelWindow)
            m_unitPanelWindow->clearPanels();
        return true;
    }
    catch (const nlohmann::json::exception &error)
    {
        LOG_ERROR("Battle", "Malformed battle save payload: %s", error.what());
        return false;
    }
    catch (const std::exception &error)
    {
        LOG_ERROR("Battle", "Unable to reconstruct battle save: %s", error.what());
        return false;
    }
}

void BattleState::applyVictoryRewards()
{
    if (m_rewardXpAwarded)
        return;
    m_rewardXpAwarded = true;

    PartyContext &ctx = PartyContext::instance();
    ctx.ensureInitialized();

    // Currency — one grant per battle, added to the campaign purse.
    const int gold = m_battleDefinition ? m_battleDefinition->rewards.gold : 0;
    if (gold > 0 && !ctx.addGold(gold))
    {
        ctx.questLog().pendingGold().push_back(gold);
        m_rewardGoldPending = true;
    }
    m_rewardGold = gold;

    // Drops — one copy per declared gear key, resolved through the catalog.
    m_rewardDropNames.clear();
    m_rewardDropCounts.clear();
    if (m_battleDefinition)
    {
        for (const std::string &key : m_battleDefinition->rewards.items)
        {
            const Gear *gear = ctx.gearCatalog().findByKey(key);
            const bool known = ctx.receiveReward(key);
            const std::string rewardName = (gear ? gear->displayName : (key.empty() ? "<empty item key>" : key)) +
                                           (known ? "" : " (unavailable)");

            bool counted = false;
            for (std::size_t i = 0; i < m_rewardDropNames.size(); ++i)
            {
                if (m_rewardDropNames[i] == rewardName)
                {
                    ++m_rewardDropCounts[i];
                    counted = true;
                    break;
                }
            }
            if (!counted)
            {
                m_rewardDropNames.push_back(rewardName);
                m_rewardDropCounts.push_back(1);
            }
        }
    }

    // XP + levels — only surviving player-team units.
    std::vector<int> rewards{GameConstants::BATTLE_VICTORY_XP};
    rewards.insert(rewards.end(), m_pendingRewardXp.begin(), m_pendingRewardXp.end());
    if (m_battleDefinition && m_battleDefinition->rewards.xp > 0)
        rewards.push_back(m_battleDefinition->rewards.xp);
    else if (m_battleDefinition && m_battleDefinition->rewards.xp < 0)
        LOG_ERROR("Battle", "Invalid negative victory XP reward: %d", m_battleDefinition->rewards.xp);
    m_rewardXpEach = "0";
    for (int reward : rewards)
        addXpToDisplay(m_rewardXpEach, reward);
    m_rewardXpPending = false;
    m_rewardLevelUps.clear();
    for (const Unit &u : m_session.getUnits())
    {
        if (u.getTeam() != 0 || u.isDead())
            continue;
        const int rosterId = u.getRosterInstanceId();
        if (rosterId < 0)
            continue;
        RosterUnit *rosterUnit = ctx.roster().findById(rosterId);
        const int previousLevel = rosterUnit ? rosterUnit->level : 0;
        for (int reward : rewards)
        {
            if (!ctx.grantExperience(rosterId, reward))
                m_rewardXpPending = true;
        }
        if (rosterUnit)
        {
            for (int level = previousLevel; level < rosterUnit->level; ++level)
                m_rewardLevelUps.push_back(u.getName());
        }
    }
    m_pendingRewardXp.clear();
}

void BattleState::evaluateBattleResult()
{
    m_session.checkResult();
    if (checkDefeat())
        startBattleEnd(false);
    else if (checkVictory())
        startBattleEnd(true);
}

void BattleState::endCurrentUnitTurn(float timeCost)
{
    m_session.advanceTurn(timeCost);
    m_turnState = TurnState::Idle;

    evaluateBattleResult();
}

void BattleState::processCurrentTurn()
{
    // Turn-start evaluation. This is the trigger that resolves turn-based
    // objectives (e.g. SurviveTurns) which can be met without any unit dying.
    // Deaths already evaluated the result inside applyDamage(); re-checking is
    // idempotent and costs nothing.
    evaluateBattleResult();
    if (m_battleEndPending || m_showVictoryOverlay || m_showDefeatOverlay)
        return;

    Unit *active = m_session.getCurrentUnit();
    if (!active || active->isDead())
    {
        endCurrentUnitTurn(TurnQueue::scaledCost(
            TurnQueue::BASE_ACTION_COST,
            active ? active->getSpeed() : TurnQueue::kFallbackSpeed));
        return;
    }

    active->resetTurn();
    m_canUndoLastMove = false; // fresh turn — nothing to undo yet
    m_eventSystem.setTurn(m_session.m_turnsElapsed);
    m_eventSystem.emit(BattleTriggerType::OnTurnStart);

    LOG_INFO("Battle", "Active unit: %s, Team: %d, Position: (%d,%d)",
             active->getName().c_str(),
             active->getTeam(),
             active->getPosition().x,
             active->getPosition().y);

    // Status phase: DoT (poison/burn) ticks and turn locks (stun/sleep)
    // consume the unit's turn BEFORE it can act. A DoT kill or a skip both
    // end the turn through the same tail as a plain dead unit — the next
    // unit gets its turn, or the battle ends if that resolved it.
    const Unit::StatusTickResult statusTick = active->tickStatuses();
    if (statusTick.dotDamage > 0)
    {
        const StatusTickVisual visual = statusTickVisual(statusTick.dotType);
        m_floatingText.enqueue("-" + std::to_string(statusTick.dotDamage),
                               active->getPosition(), visual.floatColor);
        m_combatAnimations.enqueue(statusTick.dotType == StatusType::Burn ? "burn" : "poison",
                                   active->getPosition());
        LOG_INFO("Battle", "%s takes %d DoT damage from statuses",
                 active->getName().c_str(), statusTick.dotDamage);
    }

    if (active->isDead())
    {
        endCurrentUnitTurn(TurnQueue::scaledCost(TurnQueue::BASE_ACTION_COST,
                                                 active->getSpeed()));
        return;
    }

    if (statusTick.skippedTurn)
    {
        const char *label = statusTick.skipType == StatusType::Sleep ? "ASLEEP" : "STUNNED";
        m_combatAnimations.enqueue(statusTick.skipType == StatusType::Sleep ? "sleep" : "stun",
                                   active->getPosition());
        LOG_INFO("Battle", "%s is %s and loses its turn",
                 active->getName().c_str(), label);
        endCurrentUnitTurn(TurnQueue::scaledCost(TurnQueue::BASE_ACTION_COST,
                                                 active->getSpeed()));
        return;
    }

    const Vec2i turnPos = active->getPosition();
    const int turnHeight = m_battleMap.isValid(turnPos.x, turnPos.y)
                               ? m_battleMap.at(turnPos.x, turnPos.y).height : 0;
    m_battleCamera.startTurnFocus(turnPos, turnHeight, active->getTeam() == 0);

    if (active->getTeam() != 0 || m_playerControlMode == PlayerControlMode::AI)
    {
        beginAutomatedTurn(*active);
        return;
    }
    // The unit's menu opens immediately — no need to Enter on it
    // first. Esc from the fresh menu drops to the free cursor for
    // inspecting, Enter on the unit reopens it. Consuming Accept
    // swallows a press held over from the previous turn so it can't
    // instantly fire a menu row.
    m_cursor.setPosition(active->getPosition());
    m_humanTurnPhase = HumanTurnPhase::ActionMenu;
    openBattleMenu(canActiveUnitMove(), !active->hasActed(), true, KeyCode::Accept);
    m_turnState = TurnState::ProcessingTurn;
}

void BattleState::beginAutomatedTurn(Unit &unit)
{
    const EnemyDecision decision = EnemyTurnController::chooseAction(m_session, &unit);
    m_pendingResolution = PendingResolution::EnemyAction;
    m_pendingActor = &unit;
    m_pendingTarget = decision.target;
    m_pendingEnemyAliveBefore = decision.playersAliveBefore;
    m_enemyActionResolved = false;
    m_enemyActCommitted = false;
    m_pendingActionLabel = "Attack";
    m_topBattleText = m_pendingActionLabel;
    m_turnTimer = 0.5f;
    m_turnState = TurnState::WaitingForAnimation;
}

bool BattleState::isHumanTurn() const
{
    // Team 0 is the player's team (see BattleParticipantsBuilder::build).
    // An empty queue (pre-combat / post-battle) has no enemy turn to wait
    // for, so it reads as the player's own state and the cursor stays visible.
    const Unit *current = m_session.getCurrentUnit();
    return !current || current->getTeam() == 0;
}

bool BattleState::isActionPlaying() const
{
    if (m_pendingHumanWalk || m_movementAnimation.isAnimating())
        return true;

    if (m_pendingResolution == PendingResolution::PlayerConfirmedAttack ||
        m_pendingResolution == PendingResolution::ResolvingHits)
        return true;

    if (m_pendingResolution == PendingResolution::EnemyAction && m_enemyActCommitted)
        return true;

    // Keep the battlefield clean until the last hit number fades, so the HUD
    // does not pop back in on top of the tail of the previous action.
    return !m_floatingText.getEntries().empty();
}

void BattleState::advanceToNextUnit()
{
    m_eventSystem.setTurn(m_session.m_turnsElapsed);
    m_eventSystem.emit(BattleTriggerType::OnTurnEnd);

    Unit *active = m_session.getCurrentUnit();
    if (active)
        m_session.advanceTurn(TurnQueue::turnCostFor(*active));

    m_canUndoLastMove = false; // turn is over — nothing left to undo

    if (m_battleEndPending || m_showVictoryOverlay || m_showDefeatOverlay)
        return;
}

void BattleState::resolveEnemyAttack(Unit &unit, const EnemyAI::EnemyTurnPlan &plan)
{
    m_enemyActCommitted = true;
    if (plan.action != EnemyAI::EnemyTurnPlan::Action::BasicAttack || !plan.target)
    {
        finishEnemyAction();
        return;
    }

    const SkillData basicAttack = basicAttackSkill();
    const EnemyAttackResult atk = EnemyAI::resolveAttack(unit, plan.target, m_grid, m_battleMap,
                                                        m_session.getUnitPtrs(), basicAttack);

    m_pendingResolution = PendingResolution::EnemyAction;

    if (atk.attacked)
    {
        m_attackResolution.pendingSkillId() = basicAttack.id;
        m_attackResolution.prepare(&unit, atk.target->getPosition(), atk.target, &basicAttack, false);
        m_pendingTarget = atk.target;
        m_pendingEnemyAttack = atk.result;
        m_pendingResolution = PendingResolution::PlayerConfirmedAttack;
        m_turnTimer = std::max(Tuning::Camera::kCasterHoldSeconds,
                               Tuning::Camera::kFocusMinimumDelaySeconds);
        m_turnState = TurnState::WaitingForAnimation;
        return;
    }

    // No legal target in range (or nothing to attack) — close the turn now.
    finishEnemyAction();
}

void BattleState::finishEnemyAction(bool deathAlreadyReported)
{
    const EnemyTurnResult result = EnemyTurnController::finishAction(m_session, m_pendingEnemyAliveBefore);

    if (result.unitDied && !deathAlreadyReported)
        m_eventSystem.emit(BattleTriggerType::OnUnitDeath);

    m_pendingResolution = PendingResolution::None;
    m_pendingActor = nullptr;
    m_pendingTarget = nullptr;
    m_pendingActionLabel.clear();
    m_topBattleText.clear();

    if (result.outcome == EnemyTurnOutcome::PlayerDefeat)
    {
        startBattleEnd(false);
        m_turnState = TurnState::Idle;
        return;
    }
    if (result.outcome == EnemyTurnOutcome::PlayerVictory)
    {
        startBattleEnd(true);
        m_turnState = TurnState::Idle;
        return;
    }

    advanceToNextUnit();
    m_turnState = TurnState::Idle;
}

// ─────────────────────────────────────────────────────────────────────────────
// Render
// ─────────────────────────────────────────────────────────────────────────────

void BattleState::applyBattleLayout(const BattleLayout &layout)
{
    if (!m_renderer)
        return;

    const BattleLayout previousLayout = m_layout;
    const bool startingBattle = !m_request.tutorial &&
                                m_flowPhase == BattleFlowPhase::Combat &&
                                previousLayout.mode == BattleLayoutMode::Framed &&
                                layout.mode == BattleLayoutMode::Fullscreen;
    const Camera previousCamera = startingBattle && m_hasRenderedCamera
                                      ? m_lastRenderedCamera : m_camera;
    m_layout = layout;
    m_scale = layout.artScale;

    const Vec2f previousOffset = previousCamera.getOffset();

    // World buffer + camera viewport both follow the play field; artScale is
    // the integer world zoom (device px per source texel).
    m_renderer->setWorldBufferSize(m_layout.playRect.w, m_layout.playRect.h);

    const Vec2f playSize{static_cast<float>(m_layout.playRect.w),
                         static_cast<float>(m_layout.playRect.h)};
    m_camera.setViewportSize(playSize);
    m_camera.setRenderScale(static_cast<float>(m_scale));
    applyWorldZoom();
    m_camera.clampToBounds(Camera::SmallMapFit::Frame);

    if (startingBattle && previousLayout.output.x > 0 && previousLayout.output.y > 0 &&
        layout.playRect.w > 0 && layout.playRect.h > 0)
    {
        preserveBattleLayoutView(m_camera, previousCamera, previousLayout, layout);
        if (const Unit *first = m_session.getCurrentUnit())
        {
            const Vec2i tile = first->getPosition();
            const int height = m_battleMap.isValid(tile.x, tile.y)
                                   ? m_battleMap.at(tile.x, tile.y).height : 0;
            m_battleCamera.startBattleIntro(
                m_camera, playSize,
                Vec2f{static_cast<float>(m_mapData.tileWidth), static_cast<float>(m_mapData.tileHeight)},
                tile, height);
        }
    }
    else
        m_camera.setOffset(previousOffset);

    // Fold the change into the render-interpolation snapshot so the resize
    // doesn't lerp across the old framing for one frame.
    m_previousCamera = m_camera;
}

void BattleState::applyWorldZoom()
{
    // artScale is floored to a whole number so the world buffer and the box
    // sizes baked into it stay integral; worldScale is the exact ratio the
    // window height implies. Folding worldScale/artScale into the camera zoom
    // keeps tiles the same size *relative to the window* on resolutions that sit
    // between art-scale steps (a 900p window is 1.25x a 720p one, so it draws
    // each tile 1.25x larger in device pixels instead of showing 25% more map).
    const float art = static_cast<float>(std::max(1, m_layout.artScale));
    m_camera.setZoom(m_worldZoom * m_layout.worldScale / art);
}

Camera BattleState::buildInterpolatedCamera(float alpha) const
{
    Vec2f interpOffset = m_previousCamera.getOffset() +
                         (m_camera.getOffset() - m_previousCamera.getOffset()) * alpha;

    float interpZoom = m_previousCamera.getZoom() +
                       (m_camera.getZoom() - m_previousCamera.getZoom()) * alpha;

    Camera renderCam = m_camera;
    renderCam.setOffset(interpOffset);
    renderCam.setZoom(interpZoom);

    // Pixel-perfect world pass. The battlefield is drawn into the fixed logical
    // canvas and sampled with NEAREST, so a fractional offset puts tile and
    // sprite edges between pixels — visible as seams between iso tiles and
    // jittering sprites as the camera moves. screen = (iso - offset) * z, and
    // iso coordinates are integers for this tile size, so snapping offset * z
    // to an integer makes every anchor land on a whole logical pixel.
    const float z = std::max(interpZoom, 0.0001f) * renderCam.getRenderScale();
    renderCam.setOffset(Vec2f{std::round(interpOffset.x * z) / z,
                              std::round(interpOffset.y * z) / z});
    return renderCam;
}

void BattleState::renderSceneAndOverlays(const Camera &renderCam)
{
    if (!m_tileset || m_mapData.isEmpty())
        return;

    BattleOverlayMode overlayMode = BattleOverlayMode::None;
    const std::unordered_set<Vec2i, Vec2iHash> *overlayTiles = nullptr;
    std::unordered_set<Vec2i, Vec2iHash> visibleSpawnTiles;

    // During a walk / attack / skill the battlefield stays completely clean:
    // no cursor, no range or confirm-tile highlights, no debug overlay. The
    // moving unit, combat VFX and floating numbers are drawn by the world pass.
    const bool actionPlaying = isActionPlaying();
    if (!actionPlaying)
    {
        if (m_flowPhase == BattleFlowPhase::Deployment)
        {
            visibleSpawnTiles = m_deploymentPhase.deployment().visibleSpawnTiles();
            overlayMode = BattleOverlayMode::MoveRange;
            overlayTiles = &visibleSpawnTiles;
        }
        else if (m_humanTurnPhase == HumanTurnPhase::MoveTarget)
        {
            overlayMode = BattleOverlayMode::MoveRange;
            overlayTiles = &m_reachableTiles;
        }
        else if (m_humanTurnPhase == HumanTurnPhase::AttackTarget)
        {
            overlayMode = BattleOverlayMode::AttackRange;
            overlayTiles = &m_attackCenterTiles;
        }
        else if (m_humanTurnPhase == HumanTurnPhase::AttackConfirm)
        {
            overlayMode = BattleOverlayMode::ConfirmTargets;
            overlayTiles = &m_attackResolution.pendingAttack().tiles();
        }
    }

    BattleRendererContext renderCtx{
        .camera = renderCam,
        .mapData = m_mapData,
        .battleMap = m_battleMap,
        .tileset = m_tileset,
        .tilesPerRow = m_tilesPerRow,
        .spriteH = m_spriteH,
        .scale = m_scale,
        .cursor = m_cursor,
        .cursorHoverOffset = m_cursorHoverOffset,
        .cursorTriW = m_cursorTriW,
        .cursorTriH = m_cursorTriH,
        .units = (m_flowPhase == BattleFlowPhase::Deployment) ? m_deploymentPhase.previewUnits() : m_session.getUnitPtrs(),
        .debugRenderer = m_debugRenderer,
        .movementAnimation = &m_movementAnimation,
        .showSpawnOverlays = (m_flowPhase == BattleFlowPhase::Deployment) && !actionPlaying,
        .overlayMode = overlayMode,
        .overlayTiles = overlayTiles,
        .facingChoiceUnit = nullptr,
        .facingChoiceSelection = IsoDirection::SouthWest,
        .hideCursor = actionPlaying || !isHumanTurn() ||
                      (m_humanTurnPhase == HumanTurnPhase::ChooseFacing) ||
                      (m_flowPhase == BattleFlowPhase::Deployment && m_deploymentPhase.isChoosingFacing()),
        .actingUnit = (m_pendingResolution == PendingResolution::PlayerConfirmedAttack ||
                       m_pendingResolution == PendingResolution::ResolvingHits ||
                       (m_pendingResolution == PendingResolution::EnemyAction && m_enemyActCommitted))
                          ? m_pendingActor : nullptr,
        .statusIndicatorTime = m_statusIndicatorTime,
    };

    if (m_flowPhase == BattleFlowPhase::Combat &&
        m_humanTurnPhase == HumanTurnPhase::ChooseFacing)
    {
        if (Unit *active = m_session.getCurrentUnit())
        {
            renderCtx.facingChoiceUnit = active;
            renderCtx.facingChoiceSelection = active->getFacing();
        }
    }
    else if (m_flowPhase == BattleFlowPhase::Deployment && m_deploymentPhase.isChoosingFacing())
    {
        renderCtx.facingChoiceUnit = m_deploymentPhase.facingChoiceUnit();
        renderCtx.facingChoiceSelection = m_deploymentPhase.facingChoiceSelection();
    }

    m_battleRenderer->drawScene(renderCtx);
}

void BattleState::renderDeploymentGrabbedGhost(const Camera &renderCam)
{
    if (m_flowPhase != BattleFlowPhase::Deployment || !m_deploymentPhase.hasGrabbedUnit())
        return;

    const Vec2i cursorPos = m_cursor.getPosition();
    if (!m_battleMap.isValid(cursorPos.x, cursorPos.y))
        return;

    const float s = static_cast<float>(m_scale) * renderCam.getZoom();
    const float halfTW = static_cast<float>(m_mapData.tileWidth) * s * 0.5f;
    const float halfTH = static_cast<float>(m_mapData.tileHeight) * s * 0.5f;
    const Vec2f screenPos = renderCam.tileToScreen(cursorPos);
    const float ax = screenPos.x;
    const float ay = screenPos.y;
    const GameTile &gt = m_battleMap.at(cursorPos.x, cursorPos.y);
    const float elev = static_cast<float>(gt.height) * halfTH;

    const float cx = ax;
    const float cy = ay - elev - halfTH - 6.0f * s;

    const DeploymentEntry *grabbed = m_deploymentPhase.deployment().grabbedEntry();
    std::string letter;
    if (grabbed)
    {
        const std::string name = loadUnitDisplayName(grabbed->templatePath);
        if (!name.empty())
            letter = std::string(1, name[0]);
    }
    const float breathe = 0.5f + 0.5f * std::sin(m_deploymentElapsed * 6.0f);
    const int alpha = 80 + static_cast<int>(breathe * 80.0f);
    UnitPortrait::drawPlaceholderSprite(m_renderer, FontManager::instance().get(FontRole::Body), Vec2f{cx, cy}, halfTW * 1.2f, 0, letter, alpha);
}

void BattleState::syncUnitPanelWindow()
{
    if (!m_unitPanelWindow)
        return;

    m_unitPanelWindow->setCombatHudVisible(false);

    if (m_uiManager.hasWindow(WindowId::BattleDialog))
    {
        m_unitPanelWindow->clearPanels();
        return;
    }

    if (m_flowPhase == BattleFlowPhase::Deployment)
    {
        // The deployment carousel/art is fed by DeploymentPhaseController; the
        // rail renderer owns it, so the floating combat HUD stays off.
        return;
    }

    // Combat has started but the first tutorial/controls dialog hasn't been
    // pushed yet (it goes up in update(), after the first render). Keep panels
    // hidden so no portraits flash for a frame before the message appears.
    if (m_battleTutorialPending && m_flowPhase == BattleFlowPhase::Combat)
    {
        m_unitPanelWindow->clearPanels();
        return;
    }

    Unit *active = m_flowPhase == BattleFlowPhase::Combat ? m_session.getCurrentUnit() : nullptr;
    Unit *actor = m_pendingActor ? m_pendingActor : active;
    const bool freeHover = m_playerControlMode == PlayerControlMode::Human &&
                           m_humanTurnPhase == HumanTurnPhase::FreeCursor &&
                           m_pendingResolution == PendingResolution::None;
    if (freeHover)
    {
        const Unit *hovered = m_hoveredUnit && !m_hoveredUnit->isDead() ? m_hoveredUnit : nullptr;
        if (hovered && hovered->getTeam() != 0)
            m_unitPanelWindow->setDuel(nullptr, hovered, false);
        else
            m_unitPanelWindow->setSingle(hovered);
        m_unitPanelWindow->setUpcomingTurns(m_session.getPreview());
        m_unitPanelWindow->setCombatHudVisible(!isActionPlaying());
        return;
    }
    Unit *target = nullptr;
    std::vector<const Unit *> targets;
    const bool selectingTarget = m_pendingResolution == PendingResolution::None &&
                                 m_playerControlMode == PlayerControlMode::Human &&
                                 m_humanTurnPhase == HumanTurnPhase::AttackTarget;

    if (m_pendingResolution == PendingResolution::EnemyAction)
    {
        // Show the duel only after the strike lands; while the enemy is moving,
        // its actor card remains without a target.
        if (m_enemyActionResolved)
            target = m_pendingTarget;
    }
    else if (m_pendingResolution != PendingResolution::None)
    {
        target = m_pendingTarget;
    }
    else if (m_playerControlMode == PlayerControlMode::Human &&
             m_humanTurnPhase == HumanTurnPhase::AttackConfirm)
    {
        const auto &pending = m_attackResolution.pendingAttack().targets();
        if (!pending.empty())
        {
            targets.assign(pending.begin(), pending.end());
            target = m_attackResolution.pendingAttack().focusedTarget();
        }
    }
    else if (selectingTarget)
    {
        target = m_hoveredUnit;
    }

    const bool modalOverlay = m_battleMenu.hasInspectWindowOpen() ||
                              m_uiManager.hasWindow(WindowId::BattleSystemMenu);
    const bool showCombatHud = m_flowPhase == BattleFlowPhase::Combat &&
                               !isActionPlaying() && !modalOverlay;
    if (!actor || actor->isDead())
    {
        m_unitPanelWindow->setSingle(nullptr);
        m_unitPanelWindow->setUpcomingTurns(m_session.getPreview());
        m_unitPanelWindow->setCombatHudVisible(showCombatHud);
        return;
    }

    std::string actorAction = m_pendingActionLabel;
    if (actorAction.empty() &&
        (m_humanTurnPhase == HumanTurnPhase::AttackTarget ||
         m_humanTurnPhase == HumanTurnPhase::AttackConfirm))
    {
        if (m_selectedSkillId.empty())
            actorAction = "Attack";
        else if (const auto skill = m_skillDB.find(m_selectedSkillId); skill != m_skillDB.end())
            actorAction = skill->second.name;
    }
    if (actorAction.empty() && actor->hasActed())
        actorAction = "Action spent";
    if (actorAction.empty() && actor->getTeam() != 0)
        actorAction = "Enemy turn";
    m_unitPanelWindow->setActorAction(std::move(actorAction));

    if (target && !target->isDead())
    {
        m_unitPanelWindow->setDuel(actor, target, selectingTarget);
        if (!targets.empty())
            m_unitPanelWindow->setTargetList(std::move(targets), target);
    }
    else
    {
        m_unitPanelWindow->setSingle(actor);
    }

    m_unitPanelWindow->setTargetPrediction(!selectingTarget && m_damagePreview.isVisible(),
                                           m_damagePreview.predictedDamage(),
                                           m_damagePreview.hitChance(),
                                           m_damagePreview.dealsDamage());
    m_unitPanelWindow->setUpcomingTurns(m_session.getPreview());
    m_unitPanelWindow->setCombatHudVisible(showCombatHud);
}

void BattleState::renderRails()
{
    const Recti &play = m_layout.playRect;
    const float outW = static_cast<float>(m_layout.output.x);
    const float outH = static_cast<float>(m_layout.output.y);
    const float railW = static_cast<float>(m_layout.railW);
    if (railW <= 0.0f || outH <= 0.0f)
        return;

    const float fieldL = static_cast<float>(play.x);
    const float fieldR = static_cast<float>(play.x + play.w);

    m_renderer->beginNativeOverlay();
    m_renderer->setBlendMode(Renderer::BlendMode::Blend);

    // Outer vignette over the continuous sky: darkest at the screen edge, clear
    // at the field boundary, so the island sits in the light.
    drawHorizontalGradient(m_renderer, 0.0f, fieldL, 0.0f, outH, kRailVignette, kRailVignetteNone);
    drawHorizontalGradient(m_renderer, outW, fieldR, 0.0f, outH, kRailVignette, kRailVignetteNone);
    // Gentle top/bottom falloff so the frame reads all the way around.
    drawVerticalGradient(m_renderer, fieldL, fieldR, 0.0f, kRailTopBand, kRailVignetteSoft, kRailVignetteNone);
    drawVerticalGradient(m_renderer, fieldL, fieldR, outH - kRailBottomBand, outH, kRailVignetteNone, kRailVignetteSoft);

    // Hairline where the rails meet the play field: a tinted version of the
    // theme's lower sky so the framed window reads as deliberate.
    FColor accent = mixColor(m_bgBottom, FColor{1.0f, 1.0f, 1.0f, 1.0f}, 0.5f);
    accent.a = 0.55f;
    m_renderer->setDrawColor(Color{static_cast<uint8_t>(accent.r * 255.0f),
                                   static_cast<uint8_t>(accent.g * 255.0f),
                                   static_cast<uint8_t>(accent.b * 255.0f),
                                   static_cast<uint8_t>(accent.a * 255.0f)});
    m_renderer->fillRect(Rectf{fieldL - kRailAccentW, 0.0f, kRailAccentW, outH});
    m_renderer->fillRect(Rectf{fieldR, 0.0f, kRailAccentW, outH});

    if (m_unitPanelWindow)
    {
        const Rectf leftRail{0.0f, 0.0f, railW, outH};
        const Rectf rightRail{fieldR, 0.0f, outW - fieldR, outH};
        m_unitPanelWindow->renderRails(m_renderer, leftRail, rightRail, m_session.getPreview());
    }

    m_renderer->endNativeOverlay();
}

void BattleState::renderBackdrop()
{
    if (!m_battleRenderer || !m_renderer)
        return;

    const Vec2f window{static_cast<float>(m_layout.output.x),
                       static_cast<float>(m_layout.output.y)};
    if (window.x <= 0.0f || window.y <= 0.0f)
        return;

    // The map's sky spans the whole window, rails included, drawn natively
    // between endWorldPass() and blitWorldBuffer() so the world composites on
    // top of it. Tier 2 parallax layers go here, after the gradient.
    m_renderer->beginNativeOverlay();
    m_renderer->setBlendMode(Renderer::BlendMode::None);
    m_battleRenderer->drawBackground(m_bgTop, m_bgBottom, window);
    m_renderer->endNativeOverlay();
}

void BattleState::renderDeploymentHud()
{
    if (m_flowPhase != BattleFlowPhase::Deployment)
        return;

    const Font *font = FontManager::instance().get(FontRole::Body);
    if (!font)
        return;

    char countBuf[32];
    std::snprintf(countBuf, sizeof(countBuf), "%d/%d", m_deploymentPhase.deployment().placedCount(), m_deploymentPhase.deployment().maxUnits());
    const std::string countLine = countBuf;
    m_renderer->renderTextInRect(font,
                                 countLine,
                                 Rectf{0.0f, 12.0f, GameConstants::VIEW_W, 24.0f},
                                 UITheme::Text,
                                 HorizontalAlign::Center,
                                 VerticalAlign::Middle,
                                 false,
                                 false,
                                 false);
}

void BattleState::renderTopBattleText()
{
    if (m_topBattleText.empty())
        return;

    const Font *font = FontManager::instance().get(FontRole::Body);
    if (!font)
        return;

    // Skill descriptions are long, so the top band wraps instead of running off
    // the screen. Wrapping and growing downward from the same y keeps the single
    // short preview lines (status floater banners) exactly where they were.
    // Sits below the confirm cascade (which is pinned to the top edge) so the
    // two never overlap while a target is being confirmed.
    constexpr float kTop = 72.0f;
    constexpr float kMaxW = static_cast<float>(GameConstants::VIEW_W) - 64.0f;
    constexpr float kLineSpacing = 2.0f;

    const TextBlock::Layout layout =
        TextBlock::measure(*m_renderer, {TextBlock::Line{font, m_topBattleText, UITheme::SelectedText}},
                           kMaxW, kLineSpacing);

    TextBlock::render(*m_renderer,
                      {TextBlock::Line{font, m_topBattleText, UITheme::SelectedText}},
                      Rectf{32.0f, kTop, kMaxW, layout.height()},
                      TextBlock::Anchor::TopLeft,
                      kMaxW,
                      kLineSpacing,
                      HorizontalAlign::Center);
}

void BattleState::renderWorldEffects(const Camera &renderCam)
{
    const battleworld::AnchorContext effectsCtx{
        .camera = renderCam,
        .mapData = m_mapData,
        .battleMap = m_battleMap,
        .scale = m_scale,
    };
    m_combatAnimations.render(m_renderer, effectsCtx);
    m_floatingText.render(m_renderer, FontManager::instance().get(FontRole::Body), effectsCtx);

    if (m_debugRenderer && !isActionPlaying())
        m_debugRenderer->flush(m_renderer, renderCam);

#ifdef _DEBUG
    if (m_showCameraDebug)
    {
        const Unit *actor = m_pendingActor ? m_pendingActor : m_session.getCurrentUnit();
        const Unit *target = nullptr;
        if (m_pendingResolution == PendingResolution::ResolvingHits)
            target = m_attackResolution.currentHitTarget();
        else if (m_humanTurnPhase == HumanTurnPhase::AttackConfirm)
            target = m_attackResolution.pendingAttack().focusedTarget();
        else if (m_humanTurnPhase == HumanTurnPhase::AttackTarget)
            target = unitAt(m_session.getUnitPtrs(), m_cursor.getPosition());
        else if (m_pendingResolution == PendingResolution::EnemyAction)
            target = m_pendingTarget;

        const char *mode = "FREE";
        if (m_dialogueController.isActive())
            mode = "DIALOGUE";
        else if (m_movementAnimation.isAnimating())
            mode = "FOLLOW";
        else if (m_humanTurnPhase == HumanTurnPhase::AttackConfirm)
            mode = "TARGET";
        else if (m_cameraPhase == BattleCameraController::Phase::ResolutionCast)
            mode = "CAST";
        else if (m_cameraPhase == BattleCameraController::Phase::ResolutionTrack)
            mode = "TRACK";

        m_battleCamera.renderDebug(*m_renderer, effectsCtx,
                                   actor ? std::optional<Vec2i>{actor->getPosition()} : std::nullopt,
                                   target ? std::optional<Vec2i>{target->getPosition()} : std::nullopt,
                                   mode);
    }
#endif
}

void BattleState::renderNativeEffects()
{
    m_damagePreview.render(m_renderer, FontManager::instance().get(FontRole::Body));
}

void BattleState::renderUIStack()
{
    // UI is drawn last, on top of the battle scene, animations, and debug
    // overlay — otherwise unit sprites drawn after this point would paint
    // over any open menu (e.g. the Inspect window).
    if (m_battleMenu.hasInspectWindowOpen() || m_uiManager.hasWindow(WindowId::BattleSystemMenu))
    {
        // Dim everything behind the open modal (inspect or system/pause menu)
        // so it reads as a modal overlay.
        m_renderer->setBlendMode(Renderer::BlendMode::Blend);
        m_renderer->setDrawColor(Color{0, 0, 0, 140});
        m_renderer->fillRect(Rectf{0.0f, 0.0f, GameConstants::VIEW_W, GameConstants::VIEW_H});
    }
    m_uiManager.render(m_renderer);
}

void BattleState::renderEndOverlay(bool victory)
{
    const Color bgColor = victory ? Color{22, 92, 40, 228} : Color{92, 22, 28, 228};
    const Color borderColor = victory ? Color{120, 255, 150, 255} : Color{255, 120, 120, 255};
    const Color labelColor = victory ? Color{210, 255, 210, 255} : Color{255, 210, 210, 255};
    const std::string label = victory ? "VICTORY" : "DEFEAT";

    const Font *font = FontManager::instance().get(FontRole::Body);
    if (!font)
        return;

    m_renderer->setBlendMode(Renderer::BlendMode::Blend);

    if (!victory)
    {
        const Rectf box{GameConstants::VIEW_W * 0.5f - 260.0f, GameConstants::VIEW_H * 0.5f - 90.0f, 520.0f, 180.0f};
        m_renderer->setDrawColor(bgColor);
        m_renderer->fillRect(box);
        m_renderer->setDrawColor(borderColor);
        m_renderer->drawRect(box);

        const float labelW = m_renderer->measureText(font, label).x;
        m_renderer->renderText(font,
                               label,
                               Vec2f{(GameConstants::VIEW_W - labelW) * 0.5f, box.y + 34.0f},
                               labelColor,
                               false,
                               false,
                               false);

        const std::string hint = "Press Enter/Space/Esc";
        const float hintW = m_renderer->measureText(font, hint).x;
        m_renderer->renderText(font,
                               hint,
                               Vec2f{(GameConstants::VIEW_W - hintW) * 0.5f, box.y + box.h - 40.0f},
                               UITheme::Text,
                               false,
                               false,
                               false);
        return;
    }

    // Victory: summarize what the battle paid out. Rows are built from the
    // reward snapshot captured in applyVictoryRewards().
    std::vector<std::string> rows;
    rows.push_back("Gold: +" + std::to_string(m_rewardGold) + (m_rewardGoldPending ? " (pending)" : ""));
    rows.push_back("XP: +" + m_rewardXpEach + " each" + (m_rewardXpPending ? " (some pending)" : ""));
    for (const std::string &name : m_rewardLevelUps)
        rows.push_back("Lv up: " + name);
    if (!m_rewardLevelUps.empty())
        rows.push_back("(level-ups grant +1 skill point)");
    for (std::size_t i = 0; i < m_rewardDropNames.size(); ++i)
        rows.push_back("Drop: " + m_rewardDropNames[i] + " x" + std::to_string(m_rewardDropCounts[i]));

    constexpr float kRowH = 30.0f;
    constexpr float kPadV = 16.0f;
    constexpr float kTitleH = 40.0f;
    constexpr float kHintH = 40.0f;
    constexpr float kBoxMinH = 220.0f;
    constexpr float kBoxW = 520.0f;

    const float boxH = std::max(
        kBoxMinH, kPadV + kTitleH + static_cast<float>(rows.size()) * kRowH + kHintH + kPadV);
    const Rectf box{(GameConstants::VIEW_W - kBoxW) * 0.5f,
                    (GameConstants::VIEW_H - boxH) * 0.5f,
                    kBoxW,
                    boxH};

    m_renderer->setDrawColor(bgColor);
    m_renderer->fillRect(box);
    m_renderer->setDrawColor(borderColor);
    m_renderer->drawRect(box);

    const float titleW = m_renderer->measureText(font, label).x;
    m_renderer->renderText(font,
                           label,
                           Vec2f{(GameConstants::VIEW_W - titleW) * 0.5f, box.y + kPadV},
                           labelColor,
                           false,
                           false,
                           false);

    float rowY = box.y + kPadV + kTitleH;
    for (const std::string &row : rows)
    {
        m_renderer->renderText(font, row, Vec2f{box.x + 24.0f, rowY}, UITheme::Text, false, false, false);
        rowY += kRowH;
    }

    const std::string hint = "Press Enter/Space/Esc";
    const float hintW = m_renderer->measureText(font, hint).x;
    m_renderer->renderText(font,
                           hint,
                           Vec2f{(GameConstants::VIEW_W - hintW) * 0.5f, box.y + boxH - kHintH},
                           UITheme::Text,
                           false,
                           false,
                           false);
}

void BattleState::render(float alpha)
{
    if (!m_renderer)
        return;

    // Deployment finishes inside update() (which then returns early), so the
    // layout mode can flip after update()'s resize check but before this frame
    // is drawn. Re-check here so the very first combat frame already renders
    // full-window instead of showing one empty-rail frame.
    const Vec2i outputSize = m_renderer->getOutputSize();
    const BattleLayoutMode desiredLayoutMode = m_flowPhase == BattleFlowPhase::Deployment
                                                   ? BattleLayoutMode::Framed
                                                   : BattleLayoutMode::Fullscreen;
    if (outputSize.x != m_layout.output.x || outputSize.y != m_layout.output.y ||
        desiredLayoutMode != m_layout.mode)
        applyBattleLayout(computeBattleLayout(outputSize.x, outputSize.y, desiredLayoutMode));

    const Camera renderCam = buildInterpolatedCamera(alpha);
    m_lastRenderedCamera = renderCam;
    m_hasRenderedCamera = true;

    m_renderer->beginLogicalPass();
    renderSceneAndOverlays(renderCam);
    renderDeploymentGrabbedGhost(renderCam);
    renderWorldEffects(renderCam);
    m_renderer->endWorldPass();

    // Full-window themed sky behind everything, then the world composited on
    // top of it, then the rail frame — the FFTA "island floating on the
    // backdrop" look (see docs/design/FRAMED_LAYOUT.md).
    renderBackdrop();
    m_renderer->blitWorldBuffer();
    syncUnitPanelWindow();
    renderRails();

    renderDeploymentHud();
    if (!isActionPlaying())
    {
        renderTopBattleText();
        renderNativeEffects();
    }
    if (!m_battleCamera.isBattleIntroActive())
        renderUIStack();
    else if (m_battleCamera.isBattleIntroBannerVisible())
    {
        if (const Font *font = FontManager::instance().get(FontRole::Title))
            m_renderer->renderTextInRect(font, "Battle!",
                                         Rectf{0.0f, GameConstants::VIEW_H * 0.3f,
                                               GameConstants::VIEW_W, 80.0f},
                                         UITheme::SelectedText, HorizontalAlign::Center,
                                         VerticalAlign::Middle, false, false, false);
    }

    if (m_showDefeatOverlay)
        renderEndOverlay(false);
    if (m_showVictoryOverlay)
        renderEndOverlay(true);

    // Fade layer draws last so it covers the whole screen — battlefield, UI
    // stack and the end overlay alike.
    m_transition.render(m_renderer, GameConstants::VIEW_W, GameConstants::VIEW_H);

    // Invalid-target flash sits above the fade: it is input feedback, not part
    // of the battle picture.
    renderInvalidFlashVignette();
}

void BattleState::renderInvalidFlashVignette() const
{
    if (m_invalidFlashTimer <= 0.0f || !m_renderer)
        return;

    const float w = static_cast<float>(GameConstants::VIEW_W);
    const float h = static_cast<float>(GameConstants::VIEW_H);

    // Band thickness tracks the short edge so it reads the same at any aspect
    // ratio; past it the screen is completely untouched.
    const float band = std::min(w, h) * INVALID_FLASH_BAND;

    const float t = m_invalidFlashTimer / INVALID_FLASH_DURATION;
    const float peak = INVALID_FLASH_ALPHA * t;
    const FColor rgb{INVALID_FLASH_COLOR.r / 255.0f,
                     INVALID_FLASH_COLOR.g / 255.0f,
                     INVALID_FLASH_COLOR.b / 255.0f,
                     1.0f};

    // One gradient band per screen border: full red at the edge, transparent
    // `band` inward, with a squared falloff so the colour hugs the frame
    // instead of washing toward the middle. SDL interpolates per-vertex alpha
    // across each triangle, so this needs no texture, shader or mask asset.
    //
    // Each band is origin + direction-along-the-edge + direction-inward. The
    // bands overlap in the corners and their alphas blend there, so corners end
    // up a touch darker — which is what a vignette should look like anyway.
    struct Band
    {
        Vec2f origin, along, inward;
    };
    const Band bands[4] = {
        {{0.0f, 0.0f}, {w, 0.0f}, {0.0f, band}}, // top
        {{w, 0.0f}, {0.0f, h}, {-band, 0.0f}},   // right
        {{w, h}, {-w, 0.0f}, {0.0f, -band}},     // bottom
        {{0.0f, h}, {0.0f, -h}, {band, 0.0f}},   // left
    };

    const int rows = INVALID_FLASH_STRIPS + 1;

    std::vector<Renderer::Vertex> verts;
    std::vector<int> indices;
    verts.reserve(static_cast<std::size_t>(4 * rows * 2));
    indices.reserve(static_cast<std::size_t>(4 * INVALID_FLASH_STRIPS * 6));

    for (const Band &b : bands)
    {
        const int base = static_cast<int>(verts.size());
        for (int s = 0; s < rows; ++s)
        {
            const float f = static_cast<float>(s) / static_cast<float>(INVALID_FLASH_STRIPS);
            const float alpha = peak * (1.0f - f) * (1.0f - f);
            const FColor c{rgb.r, rgb.g, rgb.b, alpha};
            const float ox = b.inward.x * f, oy = b.inward.y * f;
            verts.push_back(Renderer::Vertex{{b.origin.x + ox, b.origin.y + oy}, c});
            verts.push_back(Renderer::Vertex{{b.origin.x + b.along.x + ox,
                                              b.origin.y + b.along.y + oy}, c});
        }
        for (int s = 0; s < INVALID_FLASH_STRIPS; ++s)
        {
            const int a0 = base + s * 2, a1 = a0 + 1;
            const int b0 = a0 + 2, b1 = a0 + 3;
            indices.push_back(a0);
            indices.push_back(b0);
            indices.push_back(b1);
            indices.push_back(a0);
            indices.push_back(b1);
            indices.push_back(a1);
        }
    }

    const Renderer::BlendMode previous = m_renderer->getBlendMode();
    m_renderer->setBlendMode(Renderer::BlendMode::Blend);
    m_renderer->drawGeometry(verts, indices);
    m_renderer->setBlendMode(previous);
}

void BattleState::computeAttackRangeTiles()
{

    m_attackCenterTiles.clear();
    Unit *active = m_session.getCurrentUnit();
    if (!active)
        return;

    Vec2i pos = active->getPosition();

    const auto selectedSkill = m_skillDB.find(m_selectedSkillId);
    if (selectedSkill != m_skillDB.end() && selectedSkill->second.targetsAll())
    {
        for (const Unit *unit : m_session.getUnitPtrs())
            if (unit && !unit->isDead() &&
                (selectedSkill->second.targetAllUnits || unit->getTeam() != active->getTeam()))
                m_attackCenterTiles.insert(unit->getPosition());
        return;
    }

    AttackRange::Result rng = AttackRange::compute(m_grid, m_battleMap, pos, m_currentRangeRule);
    m_attackCenterTiles = std::move(rng.tiles);

    // Supportive skills (heal/buff) may be cast on the caster's own tile, so
    // keep `pos` highlighted for them; every other range keeps it excluded.
    bool supportive = false;
    if (!m_selectedSkillId.empty())
    {
        auto it = m_skillDB.find(m_selectedSkillId);
        if (it != m_skillDB.end())
            supportive = skill_effects::isSupportive(it->second);
    }
    if (!supportive)
        m_attackCenterTiles.erase(pos);
}

bool BattleState::isLearnedSkillSelected() const
{
    if (m_selectedSkillId.empty())
        return false;
    auto it = m_skillDB.find(m_selectedSkillId);
    return it != m_skillDB.end() && !it->second.isBasicAttack;
}

SkillData BattleState::basicAttackSkill() const
{
    auto it = m_skillDB.find(kBasicAttackSkillId);
    return it != m_skillDB.end() ? it->second : SkillData::makeBasicAttack();
}

HitContext BattleState::makeHitContext(Unit *attacker, Unit *target, const SkillData *skill) const
{
    // Every attack — including the basic attack, which is a real skill — goes
    // through the same skill -> HitContext builder the AI uses.
    HitContext ctx = skill ? CombatSystem::hitContextFor(*skill, *attacker, *target)
                           : CombatSystem::basicAttackContext(*attacker, *target);
    // Terrain: attacker's ground (grass_atk/grass_mag) and defender's ground
    // (grass_eva) both feed the fight. Shared by player, AI and preview.
    CombatSystem::applyTileBonuses(ctx, m_battleMap);
    return ctx;
}
