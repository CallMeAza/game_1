#include "battle/combat/PendingAttackController.h"

#include <algorithm>
#include <cstdlib>

#include "battle/unit/Unit.h"
#include "config/UiTuning.h"
#include "battle/map/Grid.h"
#include "battle/map/BattleMap.h"
#include "battle/map/AttackRange.h"
#include "data/SkillLoader.h" // SkillData
#include "renderer/BattleWorldProjection.h"

void PendingAttackController::begin(Unit *active, Vec2i targetPos, Unit *directTarget,
                                    const SkillData *skill, const RangeRule &rule,
                                    const Grid &grid, const BattleMap &battleMap,
                                    const std::vector<Unit *> &units)
{
    m_targets.clear();
    m_tiles.clear();
    m_center = targetPos;
    m_focus = 0;
    m_global = skill && skill->targetsAll();
    m_showOverview = skill && (skill->area > 0 || m_global);
    m_overviewInCycle = m_global ? Tuning::Camera::kIncludeOverviewStop
                                : Tuning::Camera::kIncludeEmptyAimTile && directTarget == nullptr;

    if (!active)
        return;

    if (skill && skill->targetsAll())
    {
        for (Unit *u : units)
            if (u && !u->isDead() && (skill->targetAllUnits || u->getTeam() != active->getTeam()))
                m_targets.push_back(u);
    }
    else if (skill && skill->area > 0)
    {
        // AoE hits everyone in range regardless of team — including the
        // caster themself if they're standing in the blast. Only
        // single-target (area == 0) is restricted to enemies, and that
        // restriction lives in HumanTurnController's targeting instead.
        const std::unordered_set<Vec2i, Vec2iHash> splashTiles =
            AttackRange::computeSplashTiles(grid, battleMap, targetPos, rule);
        for (Unit *u : units)
        {
            if (!u || u->isDead())
                continue;
            if (splashTiles.count(u->getPosition()))
                m_targets.push_back(u);
        }
    }
    else if (directTarget)
    {
        m_targets.push_back(directTarget);
    }

    if (skill && (skill->area > 0 || skill->targetsAll()))
    {
        const Vec2i origin = active->getPosition();
        std::stable_sort(m_targets.begin(), m_targets.end(), [&](const Unit *a, const Unit *b)
        {
            const Vec2i pa = a->getPosition();
            const Vec2i pb = b->getPosition();
            const int da = std::abs(pa.x - origin.x) + std::abs(pa.y - origin.y);
            const int db = std::abs(pb.x - origin.x) + std::abs(pb.y - origin.y);
            if (Tuning::Camera::kTargetOrder == Tuning::Camera::TargetOrder::NearestCaster && da != db)
                return da < db;
            if (pa.x != pb.x)
                return pa.x < pb.x;
            return pa.y < pb.y;
        });

        // If an AoE aim tile holds a unit and empty-aim cycling is enabled,
        // that unit is the first stop instead of the nearest one.
        if (skill->area > 0 && directTarget == nullptr &&
            Tuning::Camera::kIncludeEmptyAimTile)
        {
            auto onAimTile = std::find_if(
                m_targets.begin(), m_targets.end(),
                [&](const Unit *unit) { return unit->getPosition() == targetPos; });
            if (onAimTile != m_targets.end())
                std::rotate(m_targets.begin(), onAimTile, onAimTile + 1);
        }
    }

    for (Unit *u : m_targets)
        m_tiles.insert(u->getPosition());
}

std::optional<Vec2f> PendingAttackController::cameraTarget(const BattleMap &map, int tileWidth, int tileHeight) const
{
    if (m_targets.empty())
        return std::nullopt;
    if (!m_showOverview)
        return focusedTargetCenter(map, tileWidth, tileHeight);
    if (!m_global)
    {
        // Frame the aim tile exactly like a unit standing on it. The floor
        // surface sits half a tile (plus the unit float) lower, so aiming used
        // to hold the view below the caster/target framing and the whole scene
        // lifted as soon as the cast beat started.
        return battleworld::unitCenterIso(map, m_center, tileWidth, tileHeight);
    }
    // Centre of mass of every valid target: the projected unit anchors
    // averaged together, so a cluster on one side outranks an outlier.
    Vec2f sum{0.0f, 0.0f};
    for (const Unit *unit : m_targets)
        sum += battleworld::unitCenterIso(map, unit->getPosition(), tileWidth, tileHeight);
    return sum / static_cast<float>(m_targets.size());
}

std::optional<Vec2f> PendingAttackController::focusedTargetCenter(const BattleMap &map, int tileWidth, int tileHeight) const
{
    const Unit *unit = focusedTarget();
    if (unit)
        return battleworld::unitCenterIso(map, unit->getPosition(), tileWidth, tileHeight);
    return std::nullopt;
}

void PendingAttackController::cycleFocus(int delta)
{
    if (m_targets.empty())
        return;
    const int count = static_cast<int>(m_targets.size());
    if (m_showOverview && m_overviewInCycle)
    {
        m_showOverview = false;
        m_focus = delta > 0 ? 0 : count - 1;
    }
    else if (m_overviewInCycle && ((delta > 0 && m_focus == count - 1) || (delta < 0 && m_focus == 0)))
        m_showOverview = true;
    else
    {
        m_showOverview = false;
        m_focus = (m_focus + delta + count) % count;
    }
}

void PendingAttackController::clear()
{
    m_targets.clear();
    m_tiles.clear();
    m_center = Vec2i{0, 0};
    m_focus = 0;
    m_showOverview = false;
    m_overviewInCycle = false;
    m_global = false;
}

Unit *PendingAttackController::focusedTarget() const
{
    if (m_targets.empty())
        return nullptr;
    const int idx = std::clamp(m_focus, 0, static_cast<int>(m_targets.size()) - 1);
    return m_targets[idx];
}
