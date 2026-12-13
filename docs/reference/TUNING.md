# Tuning — where do I change X?

Quick map of the designer-facing knobs. Edit, rebuild (`tools\build_debug.bat`), look.
Most battle knobs live in one file: [`game/src/config/UiTuning.h`](../../game/src/config/UiTuning.h).

## Camera (`Tuning::Camera` in `config/UiTuning.h`)

| I want to…                                   | Change                          | Notes |
|----------------------------------------------|---------------------------------|-------|
| Pan earlier/later horizontally               | `kDeadZoneFractionX` (0.55)     | Margin per side = `(1 - f) / 2` of the play-field width, so it scales with the window. Higher = pans later, lower = more board visible beside the cursor. Tiles visible beside the cursor ≈ `1 + margin / (tileW / 2 × z)`. At 720p / zoom 1.35 (play field 820 px, `z` = 2.7): 0.80 → 2.3, 0.70 → 2.9, 0.55 → 3.9, 0.50 → 4.3. |
| Pan earlier/later vertically                 | `kDeadZoneFractionY` (0.70) | Cursor targeting uses the dead zone on both axes; walking units are followed on both axes. |
| Change top headroom above the cursor tile    | `kMarkerHeadroom` (= `Cursor::kHoverOffset`, 50) | World units reserved above the floor for the floating marker. It is tied to the marker's own reach: reserve less and the marker is clipped the moment the cursor sits on the dead zone's top edge. To shrink the top gap, shrink the marker (`Cursor::kHoverOffset`). Also raises the map's top scroll bound (`BattleState::computeCameraTopExtra`). |
| Change the bottom gap                        | `floorSurfaceAt()` in `battle/systems/BattleCameraController.cpp` | Currently half a tile (the tile art hangs under the diamond). |
| Make panning snappier/floatier               | `kEaseTau` (0.15 s)             | Smaller = snappier. |
| Change target-selection pan duration         | `kTargetSelectionPanSeconds` (0.3 s) | Reference duration for a 192-pixel pan; duration scales with distance and cycling redirects the current pan. |
| Change target ordering                      | `kTargetOrder` | Nearest caster or map order; an occupied aim tile is prioritized. |
| Change playback camera readiness             | `kFocusSettlePixels`, `kFocusMinimumDelaySeconds` | Animation waits for both camera settling and the minimum delay. |
| Change caster and target holds              | `kCasterHoldSeconds`, `kTargetHoldSeconds` | Minimum holds; target text must finish before the next focus. |
| Change battle-opening timing                 | `kBattleIntroPauseSeconds` (0.2 s), `kBattleIntroPanSeconds` (1 s) | The pause applies both before the banner and after the pan. |
| Change cast/dialogue glide speed             | `kGlideSeconds` (0.2 s)         | |
| Change slack at the map border               | `kMapEdgeMarginX` (48 px) / `kMapEdgeMarginY` (112 px) | Keeps edge unit sprites on screen when the map overflows; padding alone does not make an axis pannable. |
| Change a battle's zoom                       | `defaultZoom` in `config/BattleCatalog.cpp` | Per battle. |

Framing height is one convention: aiming, casting, each hit, and the turn focus
all centre the **unit** (tile plus half a tile plus the unit float), so the view
never lifts or drops when a beat hands over. Only free cursor tracking and the
battle-opening frame use the walkable floor surface. Area-effect aiming frames
the aim tile the same way a unit standing on it would.

In Debug builds, P toggles the camera center and actor/target midpoint overlay.

Action beats (caster → each hit target → back to the actor) all ease. The only
hard cut is `BattleCameraController::frameCursor()`, which teleports the view
when the battle opens.

Cursor height: the dead zone already lifts the floor by `tileHeight * halfTileHeight`
(`floorSurfaceAt`), the same offset the renderer uses. Only the *marker* headroom is a knob.

## Battle movement (`Tuning::Movement` in `config/MovementTuning.h`)

| I want to…                                   | Change | Notes |
|----------------------------------------------|--------|-------|
| Change walking speed                         | `kWalkDuration` (0.15 s per tile) | |
| Change jump air time                         | `kJumpWalkTimeFactor` (1.5) | Air time as a multiple of the time it takes to walk one flat tile (`kWalkDuration`), before the prep/recovery pauses. Height climbed and gap width do not add air time. |
| Change how high a jump arcs                  | `kJumpArcHeight`, `kJumpArcHeightPerLevel` | Peak clearance above the interpolated ground. The camera ignores the arc so the leap stays visible on the sprite. |
| Change where a jump peaks / descent length   | `kJumpDescentFraction` (0.25) | Share of the flight spent coming down from the peak; the peak sits at `1 - this`. 0.5 = symmetric semicircle; lower = the drop takes less of the flight and is steeper. |
| Change the touchdown angle                   | `kJumpLandingSpeedShare` (2.0) | Horizontal speed at touchdown as a multiple of the average (horizontal = `p^this`). 1 = constant speed; higher = the unit still moves forward at touchdown, so it lands on a slope instead of dropping vertically. |
| Change the pause before a jump/drop          | `kJumpPrepDuration`, `kDropPrepDuration` (≈0.05–0.06 s) | The unit plants itself on the tile before leaping or stepping off. |
| Change the pause after landing               | `kJumpRecoveryDuration`, `kDropRecoveryDuration` (≈0.05–0.06 s) | A short recompose beat before the next segment. |
| Change drop speed                            | `kDropBaseDuration`, `kDropDurationPerLevel` | Kept near walking speed so stepping down does not crawl. |

A jump up (`Climb`, `GapJump`) traces an asymmetric arch: the peak sits at
`1 - kJumpDescentFraction` of the flight (0.75 by default) and the horizontal
travel follows `p^kJumpLandingSpeedShare`, so the unit is still moving forward
when it touches down — it lands on the slope instead of dropping vertically.
Air time is `kJumpWalkTimeFactor × kWalkDuration` = 0.225 s for both a one-tile
climb and a two-tile gap jump, so a jump never slows down with height; the
prep/recovery pauses are extra. A taller leap or a wider gap therefore covers
more ground in the same time instead of taking longer.
`kJumpDescentFraction = 0.5` restores the symmetric semicircle; raise
`kJumpLandingSpeedShare` or `kJumpDescentFraction` for a flatter landing, lower
them for a steeper one. A drop traces a quarter circle: it drifts off the ledge
horizontally, then falls vertically onto the destination tile.

## Cursor marker (`Tuning::Cursor`)

`kHoverOffset` (distance above the floor), `kTriangleHalfWidth`, `kTriangleHeight`.
Drawn by `BattleRenderer::drawCursorAt` / `drawCursorTriangle`. `kHoverOffset` is
also the camera's top reserve (`Camera::kMarkerHeadroom`), so lowering it tightens
the dead zone's top gap at the same time.

## Framed / full-window layout (`Tuning::Layout`)

`kRailFraction`, `kRailMin`, `kRailMax` (deployment side rails), `kBaselineViewH`
(world scale: `artScale = floor(windowH / 360)`). Computed in
`renderer/BattleLayout.cpp`. `BattleLayoutMode::Framed` is the deployment
layout; `BattleLayoutMode::Fullscreen` is combat (`railW = 0`, `playRect` = the
whole window).

## Deployment rails (`Tuning::Rails`)

Rail width lives in `Tuning::Layout`; the card's internal proportions live in
`Tuning::Rails`, both in [`game/src/config/UiTuning.h`](../../game/src/config/UiTuning.h).

| I want to…                                   | Change | Notes |
|----------------------------------------------|--------|-------|
| Make the deployment rail wider/narrower      | `Layout::kRailFraction` / `kRailMin` / `kRailMax` | Applies to both deployment rails and shrinks/grows the framed play field. Combat has no rails. |
| Make the unit portrait bigger/smaller        | `Rails::kSpriteWidthRatio` (0.88) | Sprite diameter as a share of the card's inner width. The whole card re-flows around it. |
| Change the sprite stage height               | `Rails::kSpriteAreaRatio` (0.95) | Stage height as a share of the card's inner width. The portrait is capped by it. |
| Move the text block up/down                  | `Rails::kNameGap`, `kLevelGap`, `kStatGap`, `kExpGap` | Gaps between the sprite stage, name, level, HP, MP and EXP bar. |
| Change the walk-cycle bob                    | `Rails::kWalkCycleHz`, `kWalkBobPx` | Hops per second and hop height; deployed (darkened) units stand still. |
| Change the index row look (roster neighbours) | `Rails::Deployment::kIndexRowHeight`, `kIndexRowGap`, `kIndexSpriteRatio`, `kIndexPlacedDarken` | Fixed-height rows; the left carousel keeps the selected card in the centre with ±2 neighbours; placed ones stay greyed with a check. |
| Change the deployment card size        | `Rails::Deployment::kCardSpriteAreaRatio`, `kMinCardSpriteRatio` | Sprite stage of the selected unit's carousel card; shrinks to the minimum on short windows. |
| Resize the action/skill popup | `Rails::kActionMenuMinWidth`, `kActionMenuMaxWidth`, `kActionMenuMaxHeight`, `kActionMenuMargin` | Compact battle menu in the play field's bottom-right corner. Row height/padding/hint metrics are local to `ui/windows/ButtonMenuWindow.cpp`. |
| Change the rail headings               | `Rails::Deployment::kTitleTop`, `kTitleHeight`, `kTitleToBodyGap` | "PARTY ROSTER" / "UNIT" position and the gap down to the rail body. |
| Change the briefing spacing            | `Rails::Deployment::kBriefingLineHeight`, `kBriefingIndent`, `kBriefingGap` | Dormant: the current right rail is art-only; the briefing is still built for future rail content. |
| Change the roster hint strip           | `Rails::Deployment::kIndexHintHeight` | Footer strip holding "Q/E cycle · Enter place". |
| Change the deployed-portrait dim             | `Rails::kPlacedPortraitDarken` | Black overlay alpha on an already-deployed unit's sprite on the combat unit card. |
| Change turn-queue look                       | `UnitPanelWindow.cpp`, floating combat HUD | The combat preview's width, row height and row count are local to its render function. The `Rails::kQueue*` settings apply only to the dormant rail version. |
| Change the rail card margins                 | `Rails::kContentInset`, `kCardTop`, `kCardPadding` | Inset from the rail edge, minimum top margin, inner padding. |

Deployment cards are centred vertically in the rail. The roster is a finite
carousel: the selected unit's card always occupies the centre slot, with up to
two previous and two next units as compact rows. The window stops at the
first/last unit (empty slots, no wrap), so stepping Q/E swaps the neighbours
without moving the card. The right rail shows a large selected-unit art
placeholder; enemy hover/list/briefing is deferred. Briefing wording still
lives in `DeploymentPhaseController::buildBriefing`.
Card colours (muted text, surface, bar tracks) are the `k*` constants at the top
of `battle/ui/UnitPanelWindow.cpp`. Battle action and skill menus open as a
compact popup in the play field's bottom-right corner; its width, height and
margin live in `Rails` (`kActionMenu*`), row metrics in
`ui/windows/ButtonMenuWindow.cpp`. The popup shares that corner with the target
panel; the two never appear at once.

## Full-window combat HUD (`Tuning::CombatHud`)

The combat HUD is design-space (1280×720) and floats over the full-window
battlefield. The actor card is bottom-left; the target panel is bottom-right.
The target panel is shown only in `AttackConfirm` (after the player locks a
target) and is hidden, along with the rest of the HUD, during movement/attack/
skill playback.

| I want to…                                   | Change | Notes |
|----------------------------------------------|--------|-------|
| Move the floating cards in/out               | `CombatHud::kMargin` | Distance from the design-canvas edges. |
| Resize the compact actor card                | `CombatHud::kActorWidth`, `kActorHeight` | Bottom-left card; its text/portrait re-flow from the height. |
| Resize the target panel                      | `CombatHud::kTargetWidth`, `kTargetMaxHeight` | Bottom-right panel. |
| Change how many targets are listed           | `CombatHud::kTargetMaxRows` | `Q/E` still cycles every target; the list scrolls the visible window. |
| Change target-panel rhythm                   | `CombatHud::kTargetPad`, `kTargetHeaderHeight`, `kTargetRowHeight`, `kTargetPredictionHeight`, `kTargetFooterHeight` | Header, rows, focused-target prediction and hint strip. |

## Fonts

`engine/src/engine/renderer/FontManager.cpp` — table of `{role, path, size}`
(Body 24, Heading 32, Title 72, Placeholder 40). Requires an engine rebuild.

## UI windows / panels

Per-window sizes and paddings are local constants in the window's own file:
`game/src/battle/ui/` (`UnitPanelWindow`, `DeploymentWindow`, `UnitInspectWindow`),
menus in `battle/controllers/BattleMenuController.cpp`, shared widgets in
`engine/include/engine/ui/` and `game/src/ui/`.

## Other

- Viewport baseline / transition time / turn costs: `config/GameConstants.h`.
- Edge-pan / follow easing defaults: `engine/include/engine/renderer/Camera.h`.
