#include "battle/systems/BattleCameraController.h"
#include "battle/BattleSession.h"
#include "battle/combat/PendingAttackController.h"
#include "battle/combat/SkillEffects.h"
#include "battle/combat/TurnQueue.h"
#include "battle/map/BattleMap.h"
#include "battle/map/Grid.h"
#include "battle/map/Pathfinder.h"
#include "battle/unit/Unit.h"
#include "battle/ui/UnitPanelWindow.h"
#include "data/SkillLoader.h"
#include "data/BattleSaveCodec.h"
#include "data/SaveManager.h"
#include "data/UnitLoader.h"
#include "engine/renderer/Camera.h"
#include "inventory/GearCategory.h"
#include "inventory/Gear.h"
#include "inventory/GearCatalog.h"
#include "renderer/BattleLayout.h"
#include "renderer/BattleRenderer.h"
#include "renderer/BattleWorldProjection.h"
#include "systems/AudioManager.h"
#include "systems/QuestLog.h"
#include "systems/PartyContext.h"
#include "ai/EnemyAI.h"
#include "battle/systems/MovementCommitSystem.h"
#include "battle/controllers/MovementAnimationController.h"
#include "scenes/BattleState.h"
#include "engine/core/App.h"
#include "engine/input/Input.h"
#include "ui/UIKeyRepeat.h"
#include "ui/ConfirmDialogs.h"
#include "ui/UIManager.h"
#include "ui/UITheme.h"
#include "ui/UnitPortrait.h"
#include "ui/windows/SkillProgressionWindow.h"
#include "ui/windows/UnitDetailWindow.h"
#include "ui/windows/LootClaimWindow.h"
#include "engine/renderer/Renderer.h"
#include "world/WorldPathfinding.h"

#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <cmath>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

namespace
{
    void require(bool condition, const char *message)
    {
        if (!condition)
            throw std::runtime_error(message);
    }

    void testRepeat()
    {
        UIKeyRepeat repeat;
        repeat.start(0.35f, 0.09f);
        require(repeat.tick(0.f, true), "first press did not fire");
        for (int i = 0; i < 20; ++i)
            require(!repeat.tick(0.016f, true), "repeat fired before initial delay");
        require(repeat.tick(0.04f, true), "first repeat did not fire after delay");
        for (int i = 0; i < 5; ++i)
            require(!repeat.tick(0.016f, true), "repeat burst after initial delay");
        require(repeat.tick(0.016f, true), "steady repeat did not fire");
        require(!repeat.tick(0.f, false), "release fired");
        require(repeat.tick(0.f, true), "new press did not fire");
    }

    void testStatusIndicatorCycle()
    {
        UnitData data{};
        data.name = "Test";
        data.race = Race::Human;
        data.gender = Gender::Female;
        data.maxHp = 100;
        Unit unit(data, getRaceData(data.race), getGenderData(data.gender), Vec2i{0, 0});
        require(!BattleRenderer::statusIndicator(unit, 0.0, false), "empty unit showed a status");
        unit.applyStatus(StatusType::Burn, 2, 1);
        unit.applyStatus(StatusType::Barrier, 3, 0);
        unit.applyStatMod(StatKind::Defense, -2, 1);
        const auto burn = BattleRenderer::statusIndicator(unit, 0.0, false);
        require(burn && burn->letter == 'B' && burn->harmful, "burn indicator missing");
        require(!BattleRenderer::statusIndicator(unit, 1.1, false), "indicator did not pause");
        const auto barrier = BattleRenderer::statusIndicator(unit, 1.6, false);
        require(barrier && barrier->letter == 'B' && !barrier->harmful, "buff indicator missing");
        const auto defense = BattleRenderer::statusIndicator(unit, 3.1, false);
        require(defense && defense->letter == 'D' && defense->harmful, "stat debuff indicator missing");
        require(!BattleRenderer::statusIndicator(unit, 0.0, true), "acting unit showed an indicator");
        unit.removeStatus(StatusType::Burn);
        const auto remaining = BattleRenderer::statusIndicator(unit, 0.0, false);
        require(remaining && !remaining->harmful, "removed status remained in the cycle");
        unit.resetTurn();
        const auto afterExpiry = BattleRenderer::statusIndicator(unit, 1.6, false);
        require(afterExpiry && !afterExpiry->harmful, "expired stat modifier remained in the cycle");
        unit.kill();
        require(!BattleRenderer::statusIndicator(unit, 0.0, false), "dead unit showed an indicator");
    }

    void testConfirmDialogDefaults()
    {
        App app("Confirmation defaults test", 1280, 720);
        UIManager ui;
        const auto acceptDefault = [&ui](auto pushConfirm)
        {
            ui.clear();
            pushConfirm(ui);
            SDL_Event event{};
            event.type = SDL_EVENT_KEY_UP;
            event.key.scancode = SDL_SCANCODE_RETURN;
            require(SDL_PushEvent(&event) && Input::instance().pollEvents(),
                    "could not reset confirmation input");
            event.type = SDL_EVENT_KEY_DOWN;
            require(SDL_PushEvent(&event) && Input::instance().pollEvents(),
                    "could not press confirmation input");
            ui.handleInput(Input::instance());
            const std::vector<UIEvent> events = ui.drainEvents();
            event.type = SDL_EVENT_KEY_UP;
            require(SDL_PushEvent(&event) && Input::instance().pollEvents(),
                    "could not release confirmation input");
            require(events.size() == 1 && events.front().type == UIEventType::ConfirmResult,
                    "confirmation did not emit exactly one result");
            return events.front().confirmed;
        };

        require(!acceptDefault(pushDeleteSaveConfirm),
                "delete-save confirmation should default to Cancel");
        require(acceptDefault(pushStartBattleConfirm),
                "start-battle confirmation should default to Confirm");
        require(acceptDefault([](UIManager &manager)
                              { pushSettingsExitConfirm(manager, "Save changes?"); }),
                "settings exit should default to saving changes");
    }

    void testQuests()
    {
        QuestLog log;
        log.acceptAuto();
        require(log.isActive("first_watch"), "first watch not active");
        require(log.completeByNode(2, false).empty(), "victory quest completed without victory");
        require(!log.completeByNode(2, true).empty(), "victory did not complete quest");
        require(log.isCompleted("first_watch") && !log.isActive("first_watch"), "quest state incorrect");
        require(log.completeByNode(2, true).empty(), "completed quest rewarded twice");
        log.acceptAuto();
        log.acceptAll();
        require(!log.isActive("first_watch"), "completed quest was reactivated");
        QuestLog restored;
        require(restored.fromJson(log.toJson()), "quest save failed to load");
        require(restored.isCompleted("first_watch") && !restored.isActive("first_watch"), "quest save lost completion");
        auto inconsistent = log.toJson();
        inconsistent["active"].push_back("first_watch");
        require(restored.fromJson(inconsistent), "inconsistent quest save failed to load");
        require(!restored.isActive("first_watch"), "completed quest remained active on load");
    }

    void testBattleEventsResetOnInitialize()
    {
        BattleDefinition battle;
        battle.events = {
            BattleEvent{.trigger = BattleTriggerType::OnTurnStart, .once = true, .actions = {BattleEventAction{.type = BattleActionType::GiveReward, .value = 1}}},
            BattleEvent{.trigger = BattleTriggerType::OnTurnEnd, .minTurn = 3, .actions = {BattleEventAction{.type = BattleActionType::GiveReward, .value = 10}}}};
        int rewards = 0;
        BattleEventSystem events;
        const auto callbacks = BattleEventSystem::Callbacks{.giveRewardXp = [&rewards](int xp)
                                                            { rewards += xp; }};
        events.initialize(battle, callbacks);
        events.setTurn(3);
        events.emit(BattleTriggerType::OnTurnStart);
        events.emit(BattleTriggerType::OnTurnStart);
        require(rewards == 1, "once event fired more than once");
        events.initialize(battle, callbacks);
        events.emit(BattleTriggerType::OnTurnEnd);
        require(rewards == 1, "new battle inherited prior turn count");
        events.emit(BattleTriggerType::OnTurnStart);
        require(rewards == 2, "new battle inherited fired-once events");
    }

    void testLargeBattleKeepsUnitPointersValid()
    {
        std::vector<UnitSpawn> spawns(17);
        for (auto &spawn : spawns)
            spawn.unitFilePath = "assets/units/soldier.json";
        BattleSession session;
        session.init(spawns);
        const auto &units = session.getUnits();
        const auto &pointers = session.getUnitPtrs();
        require(units.size() == spawns.size() && pointers.size() == spawns.size(),
                "large battle lost initial units");
        for (std::size_t i = 0; i < units.size(); ++i)
            require(pointers[i] == &units[i], "large battle retained invalidated unit pointers");
        bool rejected = false;
        for (int attempt = 0; attempt < 1000; ++attempt)
        {
            const std::size_t before = units.size();
            if (!session.spawnUnit(spawns.front()))
            {
                require(units.size() == before && pointers.size() == before,
                        "rejected reinforcement changed battle units");
                rejected = true;
                break;
            }
            for (std::size_t i = 0; i < units.size(); ++i)
                require(pointers[i] == &units[i], "reinforcement invalidated existing unit pointers");
        }
        require(rejected, "reinforcements did not reject exhausted stable storage");
    }

    void testFailedCampaignLoadIsAtomic()
    {
        PartyContext &ctx = PartyContext::instance();
        ctx.ensureInitialized();
        ctx.resetForNewGame();
        ctx.setGold(777);
        const auto beforeUnits = ctx.roster().units();
        const auto beforeParty = ctx.party().memberIds();
        const auto beforeInventory = ctx.inventory().toJson();
        const auto beforeQuests = ctx.questLog().toJson();

        CampaignSave bad;
        bad.gold = 1234;
        RosterUnit incoming;
        incoming.instanceId = 9001;
        incoming.templatePath = "assets/units/aria.json";
        bad.roster.push_back(incoming);
        bad.partyMemberIds = {9001};
        bad.inventoryJson = {
            {"capacity", 65536},
            {"stacks", nlohmann::json::array({nlohmann::json{{"itemId", 65535u}, {"quantity", 1u}}})}};
        require(!ctx.applyCampaign(bad), "invalid inventory unexpectedly loaded");
        require(ctx.gold() == 777, "failed campaign load changed gold");
        require(ctx.roster().units().size() == beforeUnits.size() &&
                    ctx.roster().units().front().instanceId == beforeUnits.front().instanceId,
                "failed campaign load changed roster");
        require(ctx.party().memberIds() == beforeParty, "failed campaign load changed party");
        require(ctx.inventory().toJson() == beforeInventory, "failed campaign load changed inventory");
        require(ctx.questLog().toJson() == beforeQuests, "failed campaign load changed quests");

        bad.inventoryJson = {{"capacity", 1u},
                             {"stacks", nlohmann::json::array({nlohmann::json{{"itemId", 1u}, {"quantity", 2u}}})}};
        require(!ctx.applyCampaign(bad), "campaign accepted over-capacity inventory");
        require(ctx.gold() == 777 && ctx.inventory().toJson() == beforeInventory,
                "over-capacity load changed campaign");
        bad.inventoryJson = beforeInventory;
        bad.roster.push_back(incoming);
        require(!ctx.applyCampaign(bad), "campaign accepted duplicate roster member");
        require(ctx.gold() == 777 && ctx.party().memberIds() == beforeParty,
                "duplicate roster load changed campaign");
        bad.roster.pop_back();
        bad.partyMemberIds = {9001, 9002};
        require(!ctx.applyCampaign(bad), "campaign accepted unknown party member");
        require(ctx.gold() == 777 && ctx.party().memberIds() == beforeParty,
                "invalid party load changed campaign");
        bad.partyMemberIds = {9001, 9001};
        require(!ctx.applyCampaign(bad), "campaign accepted duplicate party member");
        require(ctx.gold() == 777 && ctx.inventory().toJson() == beforeInventory,
                "duplicate party load changed campaign");
        bad.partyMemberIds = {9001};
        bad.roster.front().equippedGear.slots[0] = 65535;
        require(!ctx.applyCampaign(bad), "campaign accepted unknown equipment");
        require(ctx.gold() == 777 && ctx.inventory().toJson() == beforeInventory,
                "unknown equipment load changed campaign");
        bad.roster.front().equippedGear.slots[0].reset();
        bad.worldNodeId = 99;
        require(!ctx.applyCampaign(bad), "campaign accepted an unknown world node");
        require(ctx.gold() == 777 && ctx.party().memberIds() == beforeParty,
                "unknown world node changed campaign");
        bad.worldNodeId = 4;
        bad.questLogJson = {{"active", "invalid"}};
        require(!ctx.applyCampaign(bad), "campaign accepted malformed active quests");
        require(ctx.gold() == 777 && ctx.questLog().toJson() == beforeQuests,
                "malformed quest load changed campaign");
        bad.questLogJson = nlohmann::json::array();
        require(!ctx.applyCampaign(bad), "campaign accepted non-object quest data");
        require(!ctx.completeQuestsForNode(2, true).empty(), "could not set prior quest state");
        require(!ctx.receiveReward("missing_legacy_test_item"), "unknown item unexpectedly delivered");
        bad.questLogJson = nullptr;
        require(ctx.applyCampaign(bad), "valid campaign failed to load");
        require(ctx.gold() == 1234 && ctx.roster().units().size() == 1 &&
                    ctx.party().memberIds() == std::vector<int>{9001},
                "valid campaign was not applied");
        require(ctx.questLog().isActive("first_watch") && !ctx.questLog().isCompleted("first_watch") &&
                    ctx.questLog().pendingRewards().empty(),
                "legacy campaign inherited the previous campaign's quest state");
        ctx.resetForNewGame();
    }

    void testPurchaseIsAtomic()
    {
        PartyContext &ctx = PartyContext::instance();
        ctx.ensureInitialized();
        ctx.inventory() = Inventory(1);
        const ItemDefinition *item = ctx.gearCatalog().findItem(1);
        require(item != nullptr, "missing starter item");
        require(ctx.inventory().add(*item, 1), "could not fill test inventory");
        ctx.setGold(100);
        require(!ctx.purchase(*item, 50), "full inventory accepted purchase");
        require(ctx.gold() == 100 && ctx.inventory().quantity(item->id) == 1,
                "failed purchase changed gold or inventory");
        require(ctx.inventory().remove(item->id, 1), "could not clear test inventory");
        require(!ctx.purchase(*item, 101), "purchase exceeded available gold");
        require(ctx.gold() == 100 && ctx.inventory().quantity(item->id) == 0,
                "unaffordable purchase changed gold or inventory");
        require(ctx.purchase(*item, 50), "affordable purchase failed");
        require(ctx.gold() == 50 && ctx.inventory().quantity(item->id) == 1,
                "purchase did not transfer gold and item exactly once");
        ctx.setGold(std::numeric_limits<int>::max());
        require(!ctx.addGold(1) && ctx.gold() == std::numeric_limits<int>::max(),
                "gold addition overflowed instead of being rejected");
        require(!ctx.sell(item->id, 1) && ctx.inventory().quantity(item->id) == 1 &&
                    ctx.gold() == std::numeric_limits<int>::max(),
                "overflowing sale changed gold or removed item");
        ctx.setGold(std::numeric_limits<int>::max() - 1);
        require(ctx.sell(item->id, 1) && ctx.inventory().quantity(item->id) == 0 &&
                    ctx.gold() == std::numeric_limits<int>::max(),
                "sale at gold capacity did not transfer item and gold");
        ctx.inventory() = Inventory();
        ctx.resetForNewGame();
    }

    void testMalformedCampaignPayloadIsRejected()
    {
        CampaignSave result;
        const nlohmann::json bad = {
            {"roster", nlohmann::json::array({{{"instanceId", "not-an-integer"},
                                               {"templatePath", "assets/units/aria.json"}}})}};
        require(!campaignFromJson(bad, result), "malformed campaign payload was accepted");
        nlohmann::json battle = bad;
        battle["battle"] = nlohmann::json::object();
        nlohmann::json payload;
        require(!battleFromJson(battle, result, payload), "malformed battle payload was accepted");
        const nlohmann::json exhausted = {
            {"roster", nlohmann::json::array({{{"instanceId", std::numeric_limits<int>::max()},
                                               {"templatePath", "assets/units/aria.json"}}})}};
        require(!campaignFromJson(exhausted, result), "campaign accepted exhausted roster ID");
        nlohmann::json oversizedId = {
            {"roster", nlohmann::json::array({{{"instanceId", 4294967297ULL},
                                               {"templatePath", "assets/units/aria.json"}}})}};
        require(!campaignFromJson(oversizedId, result), "campaign truncated oversized roster ID");
        oversizedId["battle"] = nlohmann::json::object();
        require(!battleFromJson(oversizedId, result, payload), "battle save truncated oversized roster ID");
        oversizedId["roster"][0]["instanceId"] = 1;
        oversizedId["gold"] = 4294967297ULL;
        require(!campaignFromJson(oversizedId, result), "campaign truncated oversized gold");
        require(!battleFromJson(oversizedId, result, payload), "battle save truncated oversized gold");
        oversizedId.erase("gold");
        oversizedId["worldNodeId"] = 4294967300ULL;
        require(!campaignFromJson(oversizedId, result), "campaign truncated oversized world node");
        require(!battleFromJson(oversizedId, result, payload), "battle save truncated oversized world node");
        oversizedId.erase("worldNodeId");
        oversizedId["party"] = nlohmann::json::array({4294967297ULL});
        require(!campaignFromJson(oversizedId, result), "campaign truncated oversized party ID");
        require(!battleFromJson(oversizedId, result, payload), "battle save truncated oversized party ID");
        for (const nlohmann::json &invalid : {nlohmann::json(-1), nlohmann::json(1.5)})
        {
            oversizedId.erase("party");
            oversizedId["gold"] = invalid;
            require(!campaignFromJson(oversizedId, result) && !battleFromJson(oversizedId, result, payload),
                    "save accepted invalid gold");
            oversizedId.erase("gold");
            oversizedId["worldNodeId"] = invalid;
            require(!campaignFromJson(oversizedId, result) && !battleFromJson(oversizedId, result, payload),
                    "save accepted invalid world node");
            oversizedId.erase("worldNodeId");
            oversizedId["party"] = nlohmann::json::array({invalid});
            require(!campaignFromJson(oversizedId, result) && !battleFromJson(oversizedId, result, payload),
                    "save accepted invalid party ID");
        }
        const nlohmann::json duplicateSkill = {
            {"roster", nlohmann::json::array({{{"instanceId", 1},
                                               {"templatePath", "assets/units/aria.json"},
                                               {"skills", {{"learned", {{"slash", 1}}}, {"equipped", {{"active", nlohmann::json::array({"slash", "slash"})}}}}}}})}};
        require(!campaignFromJson(duplicateSkill, result), "campaign silently discarded duplicate equipped skill");
        const nlohmann::json missingTemplate = {
            {"roster", nlohmann::json::array({{{"instanceId", 1},
                                               {"templatePath", "assets/units/missing_legacy_unit.json"}}})}};
        require(!campaignFromJson(missingTemplate, result), "legacy save guessed a class for a missing template");
        nlohmann::json invalidClass = {
            {"roster", nlohmann::json::array({{{"instanceId", 1},
                                               {"templatePath", "assets/units/aria.json"},
                                               {"baseClass", 999}}})}};
        require(!campaignFromJson(invalidClass, result), "campaign accepted unknown roster class");
        invalidClass["roster"][0]["baseClass"] = 0;
        invalidClass["roster"][0]["skills"] = {{"baseClass", 999}};
        require(!campaignFromJson(invalidClass, result), "campaign accepted unknown skill class");
        invalidClass["roster"][0]["skills"] = {{"promotion", 999}};
        require(!campaignFromJson(invalidClass, result), "campaign accepted unknown promotion");
        invalidClass["roster"][0]["skills"] = {{"baseClass", static_cast<int>(BaseClass::Soldier)},
                                               {"promotion", static_cast<int>(PromotionClass::Fencer)}};
        require(!campaignFromJson(invalidClass, result), "campaign accepted promotion from a different class");
        invalidClass["roster"][0]["skills"] = {{"promotion", 1.5}};
        require(!campaignFromJson(invalidClass, result), "campaign accepted fractional promotion");
        invalidClass["roster"][0]["skills"] = {{"promotion", std::numeric_limits<std::uint64_t>::max()}};
        invalidClass["battle"] = nlohmann::json::object();
        require(!battleFromJson(invalidClass, result, payload), "battle save accepted oversized promotion");
        invalidClass["roster"][0]["skills"] = {{"learned", {{"slash", 4294967297ULL}}}};
        require(!campaignFromJson(invalidClass, result), "campaign truncated oversized skill level");
        invalidClass["roster"][0]["skills"] = {{"learned", {{"slash", 1.5}}}};
        require(!campaignFromJson(invalidClass, result), "campaign truncated fractional skill level");
        invalidClass["roster"][0].erase("skills");
        invalidClass["roster"][0]["skillPoints"] = 4294967297ULL;
        require(!campaignFromJson(invalidClass, result), "campaign truncated oversized skill points");
        require(!battleFromJson(invalidClass, result, payload), "battle save truncated oversized skill points");
        invalidClass["roster"][0]["skillPoints"] = 1.5;
        require(!campaignFromJson(invalidClass, result), "campaign truncated fractional skill points");
        invalidClass["roster"][0].erase("skillPoints");
        invalidClass["roster"][0]["level"] = 4294967297ULL;
        require(!campaignFromJson(invalidClass, result), "campaign truncated oversized unit level");
        require(!battleFromJson(invalidClass, result, payload), "battle save truncated oversized unit level");
        invalidClass["roster"][0]["level"] = 0;
        require(!campaignFromJson(invalidClass, result), "campaign accepted zero unit level");
        invalidClass["roster"][0].erase("level");
        invalidClass["roster"][0]["exp"] = -1;
        require(!campaignFromJson(invalidClass, result), "campaign accepted negative unit experience");
        invalidClass["roster"][0].erase("exp");
        invalidClass["roster"][0].erase("baseClass");
        require(campaignFromJson(invalidClass, result) && result.roster[0].baseClass == BaseClass::Mage,
                "legacy campaign failed to derive class from existing template");
    }

    void testInvalidProgressionCannotLoad()
    {
        PartyContext &ctx = PartyContext::instance();
        ctx.resetForNewGame();
        ctx.setGold(777);
        CampaignSave save;
        save.worldNodeId = 4;
        save.gold = 12;
        save.inventoryJson = ctx.inventory().toJson();
        save.questLogJson = ctx.questLog().toJson();
        RosterUnit unit;
        unit.instanceId = 9001;
        unit.templatePath = "assets/units/aria.json";
        unit.skills.restore(BaseClass::Soldier, PromotionClass::None, {{"unknown_skill", 1}}, {}, {}, {});
        save.roster.push_back(unit);
        save.partyMemberIds = {9001};
        require(!ctx.applyCampaign(save), "campaign accepted unknown learned skill");
        require(ctx.gold() == 777, "invalid progression changed campaign");
        save.roster.front().skills.restore(BaseClass::Soldier, PromotionClass::None, {{"slash", 4}}, {}, {}, {});
        require(!ctx.applyCampaign(save), "campaign accepted excessive skill level");
        save.roster.front().skills.restore(BaseClass::Soldier, PromotionClass::None, {}, {"slash"}, {}, {});
        require(!ctx.applyCampaign(save), "campaign accepted unlearned equipped skill");
        save.roster.front().skills.restore(BaseClass::Soldier, PromotionClass::None, {{"slash", 1}}, {}, {"slash"}, {});
        require(!ctx.applyCampaign(save), "campaign accepted skill in the wrong slot category");
        save.roster.front().skills.restore(BaseClass::Scout, PromotionClass::None,
                                           {{"slash", 1}, {"fireball", 1}, {"valor", 1}, {"sunder", 1}, {"venom_strike", 1}, {"thunder_jolt", 1}},
                                           {"slash", "fireball", "valor", "sunder", "venom_strike", "thunder_jolt"}, {}, {});
        require(!ctx.applyCampaign(save), "campaign accepted too many equipped skills");
        save.roster.front().skills.restore(BaseClass::Soldier, PromotionClass::None, {{"slash", 2}}, {"slash"}, {}, {});
        require(ctx.applyCampaign(save), "valid progression failed to load");
        require(ctx.roster().units().front().skills.levelOf("slash") == 2 &&
                    ctx.roster().units().front().skills.isEquipped("slash"),
                "valid progression was changed during load");
        ctx.resetForNewGame();
    }

    void testRosterLoadoutReimportKeepsOnlyInnateAndEquippedSkills()
    {
        UnitData data;
        data.skillIds = {"fireball"};
        Unit unit(data, RaceData{}, GenderData{}, Vec2i{0, 0});
        SkillProgression progression(BaseClass::Mage, PromotionClass::None);
        int points = 2;
        require(progression.learnOrUpgrade("fireball", points) && progression.equip("fireball") &&
                    progression.learnOrUpgrade("heal", points) && progression.equip("heal"),
                "could not prepare loadout");
        unit.importRosterProgression(points, progression);
        require(std::count(unit.getSkillIds().begin(), unit.getSkillIds().end(), "fireball") == 1 &&
                    std::count(unit.getSkillIds().begin(), unit.getSkillIds().end(), "heal") == 1,
                "loadout did not deduplicate innate skills");
        require(progression.unequip("heal") && progression.unequip("fireball"), "could not unequip test skills");
        unit.importRosterProgression(points, progression);
        require(unit.getSkillIds() == std::vector<std::string>{"fireball"},
                "loadout reimport retained unequipped skills or removed innate skills");
    }

    void testFailedSavePreservesQueue()
    {
        namespace fs = std::filesystem;
        const auto oldDirectory = fs::current_path();
        const auto name = "trpg-save-test-" +
                          std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        const auto directory = fs::temp_directory_path() / name;
        require(fs::create_directory(directory), "could not create isolated save test directory");
        fs::current_path(directory);
        SaveManager &saves = SaveManager::instance();
        saves.loadIndex();
        fs::create_directory(directory / "user.dat");
        const auto oldSize = saves.slots().size();
        RosterSystem roster;
        PartySystem party;
        Inventory inventory;
        const bool ok = saves.saveCampaign(roster, party, inventory, 4, 100, false, false);
        const auto newSize = saves.slots().size();

        fs::remove(directory / "user.dat");
        require(saves.saveCampaign(roster, party, inventory, 4, 100, false, false),
                "isolated valid save failed");
        const int slot = saves.latestCampaignSlot();
#if defined(_WIN32)
        const auto savePath = directory / "user.dat";
        require(SetFileAttributesW(savePath.c_str(), FILE_ATTRIBUTE_READONLY) != 0,
                "could not protect isolated save");
        saves.deleteSave(slot);
        const bool deletePreserved = saves.latestCampaignSlot() == slot;
        require(SetFileAttributesW(savePath.c_str(), FILE_ATTRIBUTE_NORMAL) != 0,
                "could not unprotect isolated save");
#endif
        CampaignSave loaded;
        const bool persisted = saves.loadCampaign(slot, loaded) && loaded.gold == 100;
        const bool deleted = saves.deleteSave(slot);
        fs::current_path(oldDirectory);
        fs::remove(directory / "user.dat");
        fs::remove(directory);
        require(!ok, "save into directory unexpectedly succeeded");
        require(newSize == oldSize, "failed save changed the in-memory save queue");
        require(persisted && deleted, "isolated save could not be loaded or deleted");
#if defined(_WIN32)
        require(deletePreserved, "failed save deletion changed the queue");
#endif
    }

    void testDeferredRewardRoundTrip()
    {
        PartyContext &ctx = PartyContext::instance();
        ctx.resetForNewGame();
        ctx.inventory() = Inventory(2);
        const ItemDefinition *sword = ctx.gearCatalog().findItem(1);
        const ItemDefinition *shield = ctx.gearCatalog().findItem(2);
        require(sword && shield && ctx.inventory().add(*sword, 1),
                "could not prepare reward inventory");
        require(ctx.receiveReward("starter_shield"),
                "known loot was not accepted into the offer queue");
        require(ctx.questLog().pendingRewards() == std::vector<std::string>{"starter_shield"} &&
                    ctx.inventory().quantity(shield->id) == 0,
                "loot was not kept in the offer queue");
        const auto saved = ctx.questLog().toJson();
        QuestLog restored;
        require(restored.fromJson(saved) && restored.pendingRewards().size() == 1,
                "pending reward did not survive serialization");
        auto malformed = saved;
        malformed["pendingRewards"] = nlohmann::json::array({1});
        require(!restored.fromJson(malformed), "malformed pending reward was accepted");
        require(restored.pendingRewards().size() == 1, "invalid pending reward replaced prior state");
        require(ctx.claimPendingRewards() == 0 && ctx.inventory().quantity(shield->id) == 0,
                "automatic pending-reward processing claimed interactive loot");
        ctx.inventory() = Inventory();
        ctx.resetForNewGame();
    }

    void testInteractiveLootClaimTransactions()
    {
        PartyContext &ctx = PartyContext::instance();
        ctx.resetForNewGame();
        const ItemDefinition *sword = ctx.gearCatalog().findItem(1);
        const ItemDefinition *shield = ctx.gearCatalog().findItem(2);
        require(sword && shield, "loot test gear was unavailable");

        ctx.inventory() = Inventory(1);
        require(ctx.inventory().add(*sword, 1), "could not fill loot test inventory");
        for (const RosterUnit &unit : ctx.roster().units())
        {
            RosterUnit *mutableUnit = ctx.roster().findById(unit.instanceId);
            require(mutableUnit != nullptr, "could not find loot test party member");
            mutableUnit->equippedGear.slots.fill(std::nullopt);
            mutableUnit->equippedGear.accessories.fill(std::nullopt);
        }
        require(ctx.receiveReward("starter_shield"), "known loot was not queued");
        require(!ctx.claimPendingLoot(0), "loot was claimed without inventory space");
        require(ctx.claimPendingLoot(0, sword->id) &&
                    ctx.inventory().quantity(sword->id) == 0 &&
                    ctx.inventory().quantity(shield->id) == 1 &&
                    ctx.questLog().pendingRewards().empty(),
                "inventory replacement did not atomically claim the offered loot");

        ctx.inventory() = Inventory(1);
        require(ctx.inventory().add(*shield, 1), "could not set equipped loot item");
        const int equippedUnitId = ctx.roster().units().front().instanceId;
        RosterUnit *equippedUnit = ctx.roster().findById(equippedUnitId);
        require(equippedUnit != nullptr, "could not find equipped loot test unit");
        equippedUnit->equippedGear.slots[0] = shield->id;
        require(ctx.receiveReward("starter_sword"), "second loot offer was not queued");
        require(!ctx.claimPendingLoot(0, shield->id) &&
                    ctx.inventory().quantity(shield->id) == 1 &&
                    ctx.questLog().pendingRewards().size() == 1,
                "equipped gear was removed to claim loot");
        require(ctx.discardPendingLoot(0) && ctx.questLog().pendingRewards().empty(),
                "offered loot could not be discarded");

        require(!ctx.receiveReward("missing_test_reward") &&
                    !ctx.claimPendingLoot(0) && ctx.discardPendingLoot(0),
                "unavailable loot could not be discarded without changing inventory");
        ctx.resetForNewGame();
    }

    void testLootWindowAllowsReplacingAnUnequippedDuplicate()
    {
        GearCatalog catalog;
        ItemDefinition spare{.id = 1, .key = "spare_sword", .displayName = "Spare Sword", .stackable = false, .maxStackSize = 1};
        ItemDefinition offered{.id = 2, .key = "offered_shield", .displayName = "Offered Shield", .stackable = false, .maxStackSize = 1};
        require(catalog.add(std::make_unique<Sword>(spare)) &&
                    catalog.add(std::make_unique<Shield>(offered)),
                "could not create loot-window test gear");

        Inventory inventory(2);
        require(inventory.add(*catalog.findItem(spare.id), 1) &&
                    inventory.add(*catalog.findItem(spare.id), 1),
                "could not create duplicate non-stackable inventory items");
        const std::vector<std::string> pending{"offered_shield"};
        LootClaimWindow window(WindowId::LootClaim, pending, inventory, catalog,
                               [itemId = spare.id](ItemId queried)
                               { return queried == itemId ? 1u : 0u; });
        std::vector<UIEvent> events;
        window.setEventEmitter([&events](const UIEvent &event)
                               { events.push_back(event); });

        require(SDL_Init(SDL_INIT_EVENTS), "could not initialize SDL events for loot-window test");
        SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
        Input &input = Input::instance();
        const auto sendEnter = [&input](Uint32 eventType)
        {
            SDL_Event event{};
            event.type = eventType;
            event.key.scancode = SDL_SCANCODE_RETURN;
            return SDL_PushEvent(&event) && input.pollEvents();
        };
        require(sendEnter(SDL_EVENT_KEY_DOWN), "could not select loot replacement");
        window.handleInput(input);
        require(sendEnter(SDL_EVENT_KEY_UP), "could not release loot-window input");
        require(sendEnter(SDL_EVENT_KEY_DOWN), "could not confirm loot replacement");
        window.handleInput(input);
        SDL_Quit();

        require(events.size() == 1 && events.front().actionId == ActionId::ReplaceLoot &&
                    events.front().index == 0,
                "loot window hid the unequipped duplicate from replacement selection");
    }

    void testDeferredGoldRoundTrip()
    {
        PartyContext &ctx = PartyContext::instance();
        ctx.resetForNewGame();
        ctx.setGold(std::numeric_limits<int>::max() - 1);
        require(ctx.questLog().fromJson({{"pendingGold", {2}}}),
                "pending gold without item field could not be loaded");
        require(ctx.claimPendingRewards() == 0 && ctx.gold() == std::numeric_limits<int>::max() - 1,
                "undeliverable gold changed the purse");
        const auto saved = ctx.questLog().toJson();
        for (const auto &bad : nlohmann::json::array({0, -1, 1.5, "1", 4294967296ULL}))
        {
            auto malformed = saved;
            malformed["pendingGold"] = nlohmann::json::array({bad});
            require(!ctx.questLog().fromJson(malformed) && ctx.questLog().toJson() == saved,
                    "invalid pending gold was accepted or replaced existing rewards");
        }
        ctx.resetForNewGame();
        require(ctx.questLog().pendingGold().empty(), "new game inherited pending gold");
        require(ctx.questLog().fromJson(saved), "pending gold did not survive serialization");
        ctx.setGold(std::numeric_limits<int>::max() - 2);
        require(ctx.claimPendingRewards() == 1 && ctx.gold() == std::numeric_limits<int>::max(),
                "pending gold was not delivered at capacity boundary");
        require(ctx.claimPendingRewards() == 0 && ctx.questLog().pendingGold().empty(),
                "pending gold was delivered twice");
        ctx.resetForNewGame();
    }

    void testDeferredExperienceRoundTrip()
    {
        PartyContext &ctx = PartyContext::instance();
        ctx.resetForNewGame();
        const int id = ctx.roster().units().front().instanceId;
        RosterUnit *unit = ctx.roster().findById(id);
        require(unit != nullptr, "missing unit for deferred experience");
        unit->level = 1;
        unit->exp = 80;
        unit->skillPoints = std::numeric_limits<int>::max();
        require(ctx.questLog().fromJson({{"pendingXp", {{{"rosterId", id}, {"amount", 30}}, {{"rosterId", id}, {"amount", 1}}}}}),
                "pending experience could not be loaded");
        require(ctx.claimPendingRewards() == 0 && unit->level == 1 && unit->exp == 80,
                "unclaimable experience changed progression");
        const auto saved = ctx.questLog().toJson();
        for (const auto &bad : nlohmann::json::array({nlohmann::json{{"rosterId", id}, {"amount", 0}},
                                                      nlohmann::json{{"rosterId", id}, {"amount", 1.5}},
                                                      nlohmann::json{{"rosterId", -1}, {"amount", 1}},
                                                      nlohmann::json{{"rosterId", id}, {"amount", 4294967296ULL}},
                                                      nlohmann::json{{"rosterId", id}}}))
        {
            auto malformed = saved;
            malformed["pendingXp"] = nlohmann::json::array({bad});
            require(!ctx.questLog().fromJson(malformed) && ctx.questLog().toJson() == saved,
                    "invalid pending experience was accepted or replaced existing rewards");
        }
        require(ctx.questLog().fromJson(nlohmann::json::object()), "could not clear pending experience");
        require(ctx.questLog().fromJson(saved), "pending experience could not be restored");
        unit = ctx.roster().findById(id);
        require(unit != nullptr, "missing restored unit for deferred experience");
        unit->level = 1;
        unit->exp = 80;
        unit->skillPoints = 0;
        require(ctx.claimPendingRewards() == 2 && unit->level == 2 && unit->exp == 11 &&
                    unit->skillPoints == 1 && ctx.claimPendingRewards() == 0,
                "pending experience was lost or applied more than once");
        unit->level = 40;
        unit->exp = std::numeric_limits<int>::max();
        unit->skillPoints = 0;
        require(!ctx.grantExperience(id, 1) && unit->exp == std::numeric_limits<int>::max(),
                "experience overflow was not deferred");
        unit->skills.setClass(unit->baseClass, PromotionClass::Templar);
        require(ctx.claimPendingRewards() == 1 && unit->level == 50 && unit->exp == 2147439148 &&
                    unit->skillPoints == 10 && ctx.claimPendingRewards() == 0,
                "promotion did not free capacity for deferred experience");
        ctx.resetForNewGame();
    }

    void testInterruptedSavePreservesFile()
    {
        namespace fs = std::filesystem;
        const auto directory = fs::temp_directory_path() /
                               ("trpg-save-atomic-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        require(fs::create_directory(directory), "could not create isolated atomic save directory");
        const auto path = directory / "user.dat";
        {
            std::ofstream original(path, std::ios::binary);
            original << "old-save";
        }
        const bool ok = writeAtomically(path, "new-save",
                                        [](const fs::path &output, const std::string &)
                                        {
                                            std::ofstream partial(output, std::ios::binary | std::ios::trunc);
                                            partial << "partial";
                                            return false;
                                        });
        const bool incompleteOk = writeAtomically(path, "new-save",
                                                  [](const fs::path &output, const std::string &)
                                                  {
                                                      std::ofstream partial(output, std::ios::binary | std::ios::trunc);
                                                      partial << "partial";
                                                      return true;
                                                  });
        std::ifstream saved(path, std::ios::binary);
        const std::string contents((std::istreambuf_iterator<char>(saved)), std::istreambuf_iterator<char>());
        saved.close();
        fs::remove(path);
        fs::remove(directory);
        require(!ok && !incompleteOk && contents == "old-save",
                "interrupted or incomplete save damaged the previous file");
    }

    void testCorruptSaveIsNotOverwritten()
    {
        namespace fs = std::filesystem;
        const auto oldDirectory = fs::current_path();
        const auto directory = fs::temp_directory_path() /
                               ("trpg-save-corrupt-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        require(fs::create_directory(directory), "could not create isolated corrupt save directory");
        fs::current_path(directory);
        {
            std::ofstream file("user.dat", std::ios::binary);
            file << "corrupt-save";
        }
        SaveManager &saves = SaveManager::instance();
        saves.loadIndex();
        const bool ok = saves.saveCampaign(RosterSystem{}, PartySystem{}, Inventory{}, 4, 100, false, false);
        std::ifstream file("user.dat", std::ios::binary);
        const std::string contents((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        file.close();
        fs::current_path(oldDirectory);
#if defined(_DEBUG)
        if (std::FILE *log = engine_log::latestRunFile())
            std::fclose(log);
        fs::remove(directory / "latest_debug_run.txt");
#endif
        fs::remove(directory / "user.dat");
        fs::remove(directory);
        require(!ok && contents == "corrupt-save", "corrupt save was overwritten");
    }

    void testCampaignRewardSaveLoad()
    {
        namespace fs = std::filesystem;
        const auto oldDirectory = fs::current_path();
        const auto directory = fs::temp_directory_path() /
                               ("trpg-campaign-loop-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        require(fs::create_directory(directory), "could not create isolated campaign directory");
        fs::create_directories(directory / "assets" / "quests");
        fs::create_directories(directory / "assets" / "units");
        fs::copy_file(oldDirectory / "assets" / "units" / "aria.json",
                      directory / "assets" / "units" / "aria.json");
        fs::copy_file(oldDirectory / "assets" / "units" / "soldier.json",
                      directory / "assets" / "units" / "soldier.json");
        const auto questFile = directory / "assets" / "quests" / "reward.json";
        {
            std::ofstream fixture(questFile);
            fixture << R"({"id":"reward_test","title":"Reward test","objective":{"type":"victory","nodeId":2},"reward":{"gold":80,"xp":20,"items":["starter_sword","starter_shield","unknown_item"]},"unlocks":[7]})";
        }
        const auto reachQuestFile = directory / "assets" / "quests" / "reach.json";
        {
            std::ofstream fixture(reachQuestFile);
            fixture << R"({"id":"reach_test","title":"Reach test","objective":{"type":"reach","nodeId":5},"reward":{"gold":10},"unlocks":[8]})";
        }
        const auto invalidQuestFile = directory / "assets" / "quests" / "invalid.json";
        {
            std::ofstream fixture(invalidQuestFile);
            fixture << R"({"id":"invalid_test","title":"Invalid test","objective":{"type":"reach","nodeId":6},"reward":{"gold":10,"xp":-1},"unlocks":[9]})";
        }
        const auto concurrentQuestFile = directory / "assets" / "quests" / "concurrent.json";
        {
            std::ofstream fixture(concurrentQuestFile);
            fixture << R"({"id":"concurrent_test","title":"Concurrent test","objective":{"type":"reach","nodeId":6},"reward":{"gold":20}})";
        }
        const auto invalidGoldQuestFile = directory / "assets" / "quests" / "invalid_gold.json";
        {
            std::ofstream fixture(invalidGoldQuestFile);
            fixture << R"({"id":"invalid_gold_test","title":"Invalid gold test","objective":{"type":"reach","nodeId":1},"reward":{"gold":-1,"xp":10},"unlocks":[10]})";
        }
        fs::current_path(directory);
        PartyContext &ctx = PartyContext::instance();
        ctx.ensureInitialized();
        const int firstId = ctx.roster().units().at(1).instanceId;
        const int secondId = ctx.roster().units().at(0).instanceId;
        RosterUnit *first = ctx.roster().findById(firstId);
        RosterUnit *second = ctx.roster().findById(secondId);
        first->skillPoints = 5;
        require(first->skills.learnOrUpgrade("slash", first->skillPoints) &&
                    first->skills.learnOrUpgrade("slash", first->skillPoints) &&
                    first->skills.equip("slash"),
                "could not prepare first saved build");
        first->skills.setClass(BaseClass::Soldier, PromotionClass::Knight);
        first->level = 41;
        second->skillPoints = 3;
        require(second->skills.learnOrUpgrade("heal", second->skillPoints) && second->skills.equip("heal"),
                "could not prepare second saved build");
        second->exp = 90;
        ctx.inventory() = Inventory(1);
        const ItemDefinition *sword = ctx.gearCatalog().findItem(1);
        require(sword && ctx.inventory().add(*sword, 1), "could not fill campaign inventory");
        const int beforeGold = ctx.gold();
        std::string invalidRewardError;
        require(ctx.completeQuestsForNode(6, false, &invalidRewardError).empty() && !invalidRewardError.empty() &&
                    !ctx.questLog().isCompleted("invalid_test") && !ctx.questLog().isCompleted("concurrent_test") &&
                    !ctx.questLog().isNodeUnlocked(9) &&
                    ctx.gold() == beforeGold,
                "invalid quest XP partially completed a quest");
        require(ctx.completeQuestsForNode(1, false, &invalidRewardError).empty() && !invalidRewardError.empty() &&
                    !ctx.questLog().isCompleted("invalid_gold_test") && !ctx.questLog().isNodeUnlocked(10) &&
                    ctx.gold() == beforeGold,
                "invalid quest gold partially completed a quest");
        require(!ctx.questLog().isNodeUnlocked(7), "quest gate started unlocked");
        require(ctx.completeQuestsForNode(2, false).empty(), "defeat completed victory quest");
        ctx.setGold(std::numeric_limits<int>::max() - 79);
        std::string questError;
        require(ctx.completeQuestsForNode(2, true, &questError).empty() && !questError.empty() &&
                    !ctx.questLog().isCompleted("reward_test") &&
                    ctx.questLog().pendingRewards().empty() &&
                    second->level == 1 && second->exp == 90 && second->skillPoints == 2,
                "overflowing gold partially completed the quest");
        ctx.setGold(beforeGold);
        second->skillPoints = std::numeric_limits<int>::max();
        require(ctx.completeQuestsForNode(2, true, &questError).empty() && !questError.empty() &&
                    !ctx.questLog().isCompleted("reward_test") &&
                    ctx.gold() == beforeGold && ctx.questLog().pendingRewards().empty() &&
                    second->level == 1 && second->exp == 90,
                "overflowing skill points partially completed the quest");
        second->skillPoints = 2;
        first->level = 50;
        first->exp = std::numeric_limits<int>::max() - 19;
        require(ctx.completeQuestsForNode(2, true, &questError).empty() && !questError.empty() &&
                    !ctx.questLog().isCompleted("reward_test") &&
                    ctx.gold() == beforeGold && ctx.questLog().pendingRewards().empty() &&
                    first->level == 50 && first->exp == std::numeric_limits<int>::max() - 19 &&
                    second->level == 1 && second->exp == 90 && second->skillPoints == 2,
                "overflowing XP partially completed the quest");
        first->level = 41;
        first->exp = 0;
        require(ctx.completeQuestsForNode(2, true, &questError).size() == 1 && questError.empty(),
                "victory did not complete quest");
        require(ctx.questLog().isNodeUnlocked(7), "quest gate did not unlock");
        require(ctx.gold() == beforeGold + 80 && second->level == 2 &&
                    second->exp == 10 && second->skillPoints == 3,
                "quest XP failed to level the unit and grant its skill point");
        require(ctx.completeQuestsForNode(2, true).empty() && ctx.gold() == beforeGold + 80,
                "repeated victory awarded quest twice");
        require(ctx.questLog().pendingRewards().size() == 3, "quest rewards were lost");
        SaveManager &saves = SaveManager::instance();
        require(saves.saveCampaign(ctx.roster(), ctx.party(), ctx.inventory(), 2, ctx.gold(),
                                   false, false, ctx.questLog().toJson()),
                "campaign loop save failed");
        std::vector<unsigned char> bytes;
        require(readWholeFile("user.dat", bytes), "could not read campaign save");
        const auto saved = nlohmann::json::parse(deobfuscate(bytes));
        CampaignSave campaign;
        require(campaignFromJson(saved.at("entries").at(0).at("data"), campaign),
                "could not parse campaign save");
        ctx.resetForNewGame();
        require(ctx.applyCampaign(campaign), "could not restore campaign");
        require(ctx.questLog().isCompleted("reward_test") && ctx.questLog().isNodeUnlocked(7) &&
                    ctx.questLog().pendingRewards().size() == 3 && ctx.gold() == beforeGold + 80,
                "campaign state was not preserved");
        first = ctx.roster().findById(firstId);
        second = ctx.roster().findById(secondId);
        require(first && second && first->skillPoints == 3 && first->skills.levelOf("slash") == 2 &&
                    first->skills.isEquipped("slash") && first->skills.getPromotion() == PromotionClass::Knight &&
                    first->level == 41 && second->level == 2 && second->exp == 10 && second->skillPoints == 3 &&
                    second->skills.levelOf("heal") == 1 && second->skills.isEquipped("heal"),
                "distinct saved builds changed during campaign reload");
        BattleSession battle;
        battle.init({UnitSpawn{.unitFilePath = first->templatePath, .startPos = Vec2i{0, 0}, .rosterInstanceId = firstId},
                     UnitSpawn{.unitFilePath = second->templatePath, .startPos = Vec2i{1, 0}, .rosterInstanceId = secondId}});
        const auto &battleUnits = battle.getUnits();
        require(battleUnits.size() == 2 && battleUnits[0].getSkillProgression().levelOf("slash") == 2 &&
                    std::count(battleUnits[0].getSkillIds().begin(), battleUnits[0].getSkillIds().end(), "slash") == 1 &&
                    battleUnits[0].getPromotion() == PromotionClass::Knight &&
                    battleUnits[0].getLevel() == 41 && battleUnits[0].getSkillPoints() == 3 &&
                    battleUnits[0].getMaxHp() == 110 &&
                    battleUnits[1].getSkillProgression().levelOf("heal") == 1 &&
                    std::count(battleUnits[1].getSkillIds().begin(), battleUnits[1].getSkillIds().end(), "heal") == 1,
                "reloaded builds did not reach their battle units");
        const SkillData slash = SkillLoader::load((oldDirectory / "assets" / "skills" / "slash.json").string());
        const HitContext slashContext = CombatSystem::hitContextFor(slash, battleUnits[0], battleUnits[1]);
        require(slashContext.basePower == 8,
                "reloaded level-two skill did not reach the combat power calculation");
        require(!ctx.questLog().isNodeUnlocked(8), "reach quest gate started unlocked");
        require(ctx.completeQuestsForNode(5, false).size() == 1 && ctx.gold() == beforeGold + 90 &&
                    ctx.questLog().isCompleted("reach_test") && ctx.questLog().isNodeUnlocked(8),
                "reaching a node failed to award its quest and unlock the next node");
        require(ctx.completeQuestsForNode(5, false).empty() && ctx.gold() == beforeGold + 90,
                "repeated node arrival awarded a reach quest twice");
        require(saves.saveCampaign(ctx.roster(), ctx.party(), ctx.inventory(), 5, ctx.gold(),
                                   false, false, ctx.questLog().toJson()),
                "could not save completed reach quest");
        CampaignSave reachSave;
        require(saves.loadLatestCampaign(reachSave), "could not reload completed reach quest");
        ctx.resetForNewGame();
        require(ctx.applyCampaign(reachSave) && ctx.questLog().isCompleted("reach_test") &&
                    ctx.questLog().isNodeUnlocked(8) && ctx.gold() == beforeGold + 90 &&
                    ctx.completeQuestsForNode(5, false).empty(),
                "completed reach quest did not survive reload exactly once");
        require(ctx.inventory().remove(1, 1) && ctx.claimPendingLoot(0) &&
                    ctx.inventory().quantity(1) == 1,
                "first pending loot was not claimed");
        require(ctx.inventory().remove(1, 1) && ctx.claimPendingLoot(0) &&
                    ctx.inventory().quantity(2) == 1,
                "second pending loot was not claimed");
        require(ctx.questLog().pendingRewards() == std::vector<std::string>{"unknown_item"} &&
                    !ctx.claimPendingLoot(0) && ctx.discardPendingLoot(0) &&
                    ctx.questLog().pendingRewards().empty(),
                "unknown reward was claimed or could not be discarded");
        ctx.resetForNewGame();
        const int queuedId = ctx.party().memberIds().front();
        RosterUnit *queued = ctx.roster().findById(queuedId);
        require(queued != nullptr, "missing unit for ordered quest experience");
        queued->level = 1;
        queued->exp = 0;
        queued->skillPoints = std::numeric_limits<int>::max();
        require(!ctx.grantExperience(queuedId, 100), "overflowing battle experience was not queued");
        std::string orderedError;
        require(ctx.completeQuestsForNode(2, true, &orderedError).size() == 1 && orderedError.empty() &&
                    queued->level == 1 && queued->exp == 0 &&
                    ctx.questLog().pendingXp().size() == 2 &&
                    ctx.questLog().pendingXp()[0].amount == 100 &&
                    ctx.questLog().pendingXp()[1].amount == 20,
                "quest experience bypassed earlier deferred battle experience");
        require(saves.saveCampaign(ctx.roster(), ctx.party(), ctx.inventory(), 2, ctx.gold(),
                                   false, false, ctx.questLog().toJson()),
                "could not save ordered experience");
        CampaignSave orderedSave;
        require(saves.loadLatestCampaign(orderedSave), "could not reload ordered experience");
        ctx.resetForNewGame();
        require(ctx.applyCampaign(orderedSave), "could not restore ordered experience");
        queued = ctx.roster().findById(queuedId);
        require(queued && ctx.questLog().pendingXp().size() == 2 &&
                    ctx.questLog().pendingXp()[0].amount == 100 && ctx.questLog().pendingXp()[1].amount == 20,
                "ordered experience did not survive campaign reload");
        queued->skillPoints = 0;
        require(ctx.claimPendingRewards() == 2 && queued->level == 2 && queued->exp == 20 &&
                    queued->skillPoints == 1 && ctx.questLog().pendingXp().empty(),
                "ordered experience batches did not claim exactly once");
        fs::current_path(oldDirectory);
#if defined(_DEBUG)
        if (std::FILE *log = engine_log::latestRunFile())
            std::fclose(log);
        fs::remove(directory / "latest_debug_run.txt");
#endif
        fs::remove(directory / "user.dat");
        fs::remove(questFile);
        fs::remove(reachQuestFile);
        fs::remove(invalidQuestFile);
        fs::remove(invalidGoldQuestFile);
        fs::remove(concurrentQuestFile);
        fs::remove(directory / "assets" / "units" / "aria.json");
        fs::remove(directory / "assets" / "units" / "soldier.json");
        fs::remove(directory / "assets" / "units");
        fs::remove(directory / "assets" / "quests");
        fs::remove(directory / "assets");
        fs::remove(directory);
    }

    void testSkillPointTransactions()
    {
        SkillProgression skills(BaseClass::Scout, PromotionClass::None);
        int points = 4;
        require(skills.learnOrUpgrade("slash", points) && points == 3,
                "learning a skill spent the wrong number of points");
        require(skills.learnOrUpgrade("slash", points) && points == 2,
                "upgrading a skill spent the wrong number of points");
        require(skills.learnOrUpgrade("slash", points) && points == 0 &&
                    skills.levelOf("slash") == 3,
                "maximum skill level did not consume its full point cost");
        require(!skills.learnOrUpgrade("slash", points) && points == 0 &&
                    skills.levelOf("slash") == 3,
                "upgrading a maxed skill changed progression");
        require(!skills.learnOrUpgrade("fireball", points) && points == 0 &&
                    !skills.isLearned("fireball"),
                "an unaffordable skill changed progression");
    }

    void testSkillLevelDescriptionsMatchCombatPower()
    {
        const SkillData slash = SkillLoader::load("assets/skills/slash.json");
        require(skill_effects::describeLevelProgression(slash, 0, 3) == "Next: Lv 1 power 5",
                "unlearned skill did not show its first-level power");
        require(skill_effects::describeLevelProgression(slash, 2, 3) ==
                    "Current: Lv 2 power 8 | Next: Lv 3 power 11",
                "skill description did not show current and next combat power");
        require(skill_effects::describeLevelProgression(slash, 3, 3) ==
                    "Current: Lv 3 power 11 | Max level",
                "maxed skill description offered an unavailable upgrade");
        const SkillData valor = SkillLoader::load("assets/skills/valor.json");
        require(skill_effects::describeLevelProgression(valor, 1, 1) == "Current: Lv 1 | Max level",
                "non-scaling buff description implied a power upgrade");
    }

    void testSkillEquipmentLimit()
    {
        SkillProgression skills(BaseClass::Scout, PromotionClass::None);
        int points = 6;
        for (const char *id : {"slash", "fireball", "valor", "sunder", "venom_strike", "thunder_jolt"})
            require(skills.learnOrUpgrade(id, points), "failed to learn a skill for the equip test");
        for (const char *id : {"slash", "fireball", "valor", "sunder", "venom_strike"})
            require(skills.equip(id), "failed to equip a learned skill");
        require(!skills.equip("thunder_jolt") && !skills.isEquipped("thunder_jolt"),
                "equipping beyond the active skill limit succeeded");
        require(skills.unequip("fireball") && skills.equip("thunder_jolt"),
                "freeing an active slot did not allow another skill");
        require(skills.isLearned("fireball") && !skills.isEquipped("fireball"),
                "unequipping a skill removed permanent learning");
    }

    void testShippedUnitSkillReferences()
    {
        const auto skills = SkillLoader::loadAll("assets/skills");
        const auto units = UnitLoader::loadAll("assets/units");
        require(!skills.empty() && !units.empty(), "shipped unit or skill catalog was empty");
        std::unordered_set<std::string> ids;
        for (const auto &skill : skills)
            ids.insert(skill.id);
        for (const auto &unit : units)
            for (const auto &skillId : unit.skillIds)
                require(ids.count(skillId) != 0,
                        ("unit '" + unit.name + "' references missing skill '" + skillId + "'").c_str());
    }

    void testWorldPathUsesCheapestRoute()
    {
        world::WorldGraph graph;
        for (int id = 0; id < 5; ++id)
            graph.addNode(id, Vec2f{});
        graph.addUndirectedEdge(0, 1, 10);
        graph.addUndirectedEdge(0, 2, 1);
        graph.addUndirectedEdge(2, 1, 1);
        graph.addUndirectedEdge(1, 3, 1);
        graph.addUndirectedEdge(2, 3, 20);
        require(world::shortestPath(graph, 0, 3) == std::vector<int>{0, 2, 1, 3},
                "world route did not use the least-cost path");
        require(world::shortestPath(graph, 0, 4).empty(),
                "world route reached a disconnected node");
    }

    void testCamera()
    {
        Camera camera;
        const Vec2f view{640.f, 360.f};
        camera.setTileSize(64, 32);
        camera.setMapSize(100, 100);
        camera.setViewportSize(view);
        camera.setMapBoundsMargin(Vec2f{0.f, 0.f});
        BattleCameraController controller;
        BattleCameraController::Context ctx;
        ctx.tileSize = Vec2f{64.f, 32.f};
        ctx.cursorTile = Vec2i{50, 50};
        controller.frameCursor(camera, view, ctx);
        Vec2f screen = camera.tileToScreen(ctx.cursorTile);
        require(std::abs(screen.x - 320.f) < 1.f && std::abs(screen.y - 180.f) < 1.f,
                "turn-start cursor framing incorrect");
        ctx.cursorTile = Vec2i{54, 50};
        ctx.centerCursor = true;
        for (int i = 0; i < 180; ++i)
            controller.update(1.f / 60.f, camera, view, ctx);
        screen = camera.tileToScreen(ctx.cursorTile);
        require(std::abs(screen.x - 320.f) < 1.f && std::abs(screen.y - 180.f) < 1.f,
                "target cursor framing incorrect");
        ctx.centerCursor = false;
        ctx.casterTile = Vec2i{50, 50};
        ctx.focusTile = Vec2i{54, 50};
        ctx.frameActionMidpoint = true;
        for (int i = 0; i < 180; ++i)
            controller.update(1.f / 60.f, camera, view, ctx);
        const Vec2f actor = camera.tileToScreen(ctx.casterTile);
        const Vec2f target = camera.tileToScreen(ctx.focusTile);
        require(std::abs((actor.x + target.x) * 0.5f - 320.f) < 1.f &&
                    std::abs((actor.y + target.y) * 0.5f - 180.f) < 1.f,
                "action midpoint framing incorrect");
    }

    void testTargetSelectionPan()
    {
        Camera camera;
        const Vec2f view{640.f, 360.f};
        camera.setTileSize(64, 32);
        camera.setMapSize(100, 100);
        camera.setViewportSize(view);
        camera.setMapBoundsMargin(Vec2f{0.f, 0.f});
        BattleCameraController controller;
        BattleCameraController::Context ctx;
        ctx.tileSize = Vec2f{64.f, 32.f};
        ctx.cursorTile = Vec2i{50, 50};
        controller.frameCursor(camera, view, ctx);
        const float initial = camera.getOffset().x;
        ctx.centerCursor = true;
        ctx.centerOnIso = Vec2f{192.f, 1696.f};
        controller.update(0.05f, camera, view, ctx);
        const float first = camera.getOffset().x;
        controller.update(0.05f, camera, view, ctx);
        const float second = camera.getOffset().x;
        require(first > initial && second - first > first - initial,
                "target pan did not accelerate from its starting point");
        controller.update(0.05f, camera, view, ctx);
        const float third = camera.getOffset().x;
        controller.update(0.05f, camera, view, ctx);
        const float fourth = camera.getOffset().x;
        controller.update(0.05f, camera, view, ctx);
        const float fifth = camera.getOffset().x;
        require(fifth - fourth < fourth - third,
                "target pan did not decelerate as it approached");
        controller.update(0.1f, camera, view, ctx);
        require(std::abs(camera.getOffset().x - (192.f - view.x * 0.5f)) < 1.f,
                "target pan did not settle promptly");

        ctx.centerOnIso = Vec2f{384.f, 1696.f};
        for (int i = 0; i < 2; ++i)
            controller.update(0.05f, camera, view, ctx);
        const Vec2f beforeRedirect = camera.getOffset();
        ctx.centerOnIso = Vec2f{-192.f, 1696.f};
        controller.update(0.f, camera, view, ctx);
        require(std::abs(camera.getOffset().x - beforeRedirect.x) < 0.01f,
                "changing targets snapped the camera");
        for (int i = 0; i < 24; ++i)
            controller.update(0.05f, camera, view, ctx);
        require(std::abs(camera.getOffset().x - (-192.f - view.x * 0.5f)) < 1.f,
                "redirected target pan did not reach the new target");
    }

    void testLongTargetPanDuration()
    {
        Camera camera;
        const Vec2f view{640.f, 360.f};
        camera.setTileSize(64, 32);
        camera.setMapSize(100, 100);
        camera.setViewportSize(view);
        camera.setMapBoundsMargin(Vec2f{0.f, 0.f});
        BattleCameraController controller;
        BattleCameraController::Context ctx;
        ctx.tileSize = Vec2f{64.f, 32.f};
        ctx.cursorTile = Vec2i{50, 50};
        controller.frameCursor(camera, view, ctx);
        ctx.centerOnIso = Vec2f{1000.f, 1600.f};
        controller.update(0.4f, camera, view, ctx);
        require(controller.isCenteredOn(camera, view, *ctx.centerOnIso),
                "long target pan exceeded the intended duration");
    }

    void testSmallMapCamera()
    {
        Camera camera;
        const Vec2f view{640.f, 360.f};
        camera.setTileSize(64, 32);
        camera.setMapSize(5, 5);
        camera.setMapBoundsTopExtra(80.f);
        camera.setViewportSize(view);
        camera.setMapBoundsMargin(Vec2f{48.f, 112.f});
        camera.clampToBounds(Camera::SmallMapFit::Frame);
        BattleCameraController controller;
        BattleCameraController::Context ctx;
        ctx.tileSize = Vec2f{64.f, 32.f};
        ctx.cursorTile = Vec2i{4, 4};
        ctx.centerOnIso = Vec2f{0.f, 128.f};
        for (int i = 0; i < 120; ++i)
            controller.update(1.f / 60.f, camera, view, ctx);
        require(std::abs(camera.getOffset().x + 320.f) < 1.f &&
                    std::abs(camera.getOffset().y + 52.f) < 1.f,
                "target focus did not center on a fitting map");
        require(controller.isCenteredOn(camera, view, *ctx.centerOnIso),
                "fitting map cannot finish target playback");

        ctx.centerOnIso.reset();
        const Vec2f focused = camera.getOffset();
        controller.releaseFocusToCursor();
        controller.update(1.f / 60.f, camera, view, ctx);
        require(camera.getOffset() == focused,
                "canceling focus restored an old view instead of the current dead zone");
        ctx.followMovement = true;
        ctx.followTile = Vec2f{4.f, 4.f};
        for (int i = 0; i < 120; ++i)
            controller.update(1.f / 60.f, camera, view, ctx);
        const Vec2f screen = camera.tileToScreen(ctx.followTile);
        require(std::abs(screen.x - view.x * 0.5f) < 1.f &&
                    std::abs(screen.y - (view.y * 0.5f + 22.f)) < 1.f,
                "movement follow did not center on a fitting map");
    }

    void testCameraFocusCentersOnSmallMap()
    {
        Camera camera;
        const Vec2f view{640.f, 360.f};
        camera.setTileSize(64, 32);
        camera.setMapSize(5, 5);
        camera.setViewportSize(view);
        camera.setMapBoundsMargin(Vec2f{0.f, 0.f});
        camera.clampToBounds(Camera::SmallMapFit::Frame);
        BattleCameraController controller;
        BattleCameraController::Context ctx;
        ctx.tileSize = Vec2f{64.f, 32.f};
        ctx.cursorTile = Vec2i{0, 0};
        ctx.centerOnIso = Vec2f{0.f, 0.f};
        for (int i = 0; i < 120; ++i)
            controller.update(1.f / 60.f, camera, view, ctx);
        require(std::abs(camera.getOffset().x + 320.f) < 0.01f &&
                    std::abs(camera.getOffset().y + 180.f) < 0.01f,
                "focus did not center the target on a fitting map");
        require(controller.isCenteredOn(camera, view, *ctx.centerOnIso),
                "clamped focus could not settle");
    }

    void testCameraWithOneFittingAxis()
    {
        Camera camera;
        const Vec2f view{640.f, 600.f};
        camera.setTileSize(64, 32);
        camera.setMapSize(20, 5);
        camera.setMapBoundsTopExtra(80.f);
        camera.setViewportSize(view);
        camera.setMapBoundsMargin(Vec2f{48.f, 112.f});
        camera.clampToBounds(Camera::SmallMapFit::Frame);
        const Vec2f initial = camera.getOffset();

        BattleCameraController controller;
        BattleCameraController::Context ctx;
        ctx.tileSize = Vec2f{64.f, 32.f};
        ctx.cursorTile = Vec2i{10, 2};
        ctx.centerOnIso = Vec2f{400.f, 300.f};
        for (int i = 0; i < 180; ++i)
            controller.update(1.f / 60.f, camera, view, ctx);
        require(std::abs(camera.getOffset().x - initial.x) > 10.f,
                "overflowing axis did not focus");
        require(std::abs(camera.getOffset().y - (ctx.centerOnIso->y - view.y * 0.5f)) < 1.f,
                "target focus did not center on the fitting axis");
        require(controller.isCenteredOn(camera, view, *ctx.centerOnIso),
                "fitting axis blocked target playback");
    }

    void testTurnFocusAfterViewportExpansion()
    {
        Camera camera;
        camera.setTileSize(64, 32);
        camera.setMapSize(5, 5);
        camera.setViewportSize(Vec2f{400.f, 360.f});
        camera.setMapBoundsMargin(Vec2f{0.f, 0.f});
        camera.clampToBounds(Camera::SmallMapFit::Frame);
        camera.setViewportSize(Vec2f{640.f, 360.f});
        const Vec2f start = camera.getOffset();
        BattleCameraController controller;
        BattleCameraController::Context ctx;
        ctx.tileSize = Vec2f{64.f, 32.f};
        ctx.cursorTile = Vec2i{2, 2};
        controller.startTurnFocus(ctx.cursorTile, 0, false);
        controller.update(1.f / 60.f, camera, camera.getViewportSize(), ctx);
        require(camera.getOffset().x != start.x,
                "turn focus did not move on a newly fitting axis");
        for (int i = 0; i < 180; ++i)
            controller.update(1.f / 60.f, camera, camera.getViewportSize(), ctx);
        require(std::abs(camera.getOffset().x + 320.f) < 1.f &&
                    std::abs(camera.getOffset().y + 138.f) < 1.f,
                "turn focus failed to center the unit after resizing");
    }

    void testBattleIntroTimingAndCamera()
    {
        Camera camera;
        const Vec2f view{640.f, 360.f};
        camera.setTileSize(64, 32);
        camera.setMapSize(100, 100);
        camera.setViewportSize(view);
        camera.setMapBoundsMargin(Vec2f{0.f, 0.f});
        camera.setOffset(Vec2f{-600.f, 1000.f});
        const Vec2f start = camera.getOffset();
        BattleCameraController controller;
        controller.startBattleIntro(camera, view, Vec2f{64.f, 32.f}, Vec2i{50, 50}, 0);
        require(controller.isBattleIntroActive() && !controller.isBattleIntroBannerVisible(),
                "battle intro did not begin with a quiet pause");
        controller.updateBattleIntro(0.19f, camera);
        require(camera.getOffset() == start && !controller.isBattleIntroBannerVisible(),
                "battle intro moved or showed its banner before the opening pause");
        controller.updateBattleIntro(0.02f, camera);
        require(controller.isBattleIntroBannerVisible(),
                "battle intro banner did not appear when the pan began");
        controller.updateBattleIntro(0.991f, camera);
        const Vec2f screen = camera.tileToScreen(Vec2i{50, 50});
        require(std::abs(screen.x - 320.f) < 0.01f && std::abs(screen.y - 202.f) < 0.01f,
                "battle intro pan did not reach the first unit before the banner ended");
        require(controller.isBattleIntroActive() && !controller.isBattleIntroBannerVisible(),
                "battle intro did not remain locked for the final pause");
        const Vec2f settled = camera.getOffset();
        controller.updateBattleIntro(0.19f, camera);
        require(controller.isBattleIntroActive() && camera.getOffset() == settled,
                "battle intro moved or ended before the final pause finished");
        controller.updateBattleIntro(0.02f, camera);
        require(!controller.isBattleIntroActive() && camera.getOffset() == settled,
                "battle intro did not finish at the settled camera position");
        BattleCameraController::Context ctx;
        ctx.tileSize = Vec2f{64.f, 32.f};
        ctx.cursorTile = Vec2i{50, 50};
        controller.startTurnFocus(ctx.cursorTile, 0);
        controller.update(1.f / 60.f, camera, view, ctx);
        require(camera.getOffset() == settled,
                "first turn changed the settled battle intro framing");

        Camera smallCamera;
        smallCamera.setTileSize(64, 32);
        smallCamera.setMapSize(5, 5);
        smallCamera.setViewportSize(view);
        smallCamera.clampToBounds(Camera::SmallMapFit::Frame);
        BattleCameraController smallIntro;
        smallIntro.startBattleIntro(smallCamera, view, Vec2f{64.f, 32.f}, Vec2i{0, 0}, 0);
        smallIntro.updateBattleIntro(1.21f, smallCamera);
        const Vec2f corner = smallCamera.tileToScreen(Vec2i{0, 0});
        require(std::abs(corner.x - view.x * 0.5f) < 0.01f &&
                    std::abs(corner.y - (view.y * 0.5f + 22.f)) < 0.01f,
                "battle intro did not center an actor on a fitting map");
    }

    void testBattleIntroViewportChange()
    {
        Camera camera;
        camera.setTileSize(64, 32);
        camera.setMapSize(100, 100);
        camera.setViewportSize(Vec2f{640.f, 360.f});
        camera.setOffset(Vec2f{-600.f, 1000.f});
        BattleCameraController controller;
        controller.startBattleIntro(camera, camera.getViewportSize(),
                                    Vec2f{64.f, 32.f}, Vec2i{50, 50}, 0);
        controller.updateBattleIntro(0.7f, camera);
        const Vec2f beforeResize = camera.getOffset();
        camera.setViewportSize(Vec2f{800.f, 450.f});
        controller.updateBattleIntro(0.f, camera);
        require(camera.getOffset() == beforeResize,
                "resizing during the battle intro snapped the camera");
        controller.updateBattleIntro(0.51f, camera);
        const Vec2f screen = camera.tileToScreen(Vec2i{50, 50});
        require(std::abs(screen.x - 400.f) < 0.01f && std::abs(screen.y - 247.f) < 0.01f,
                "battle intro kept a stale target after the viewport changed");
        camera.setViewportSize(Vec2f{900.f, 500.f});
        controller.updateBattleIntro(0.f, camera);
        const Vec2f resizedScreen = camera.tileToScreen(Vec2i{50, 50});
        require(std::abs(resizedScreen.x - 450.f) < 0.01f && std::abs(resizedScreen.y - 272.f) < 0.01f,
                "resizing during the settled pause left a stale intro target");
        const Vec2f settled = camera.getOffset();
        controller.updateBattleIntro(0.2f, camera);
        BattleCameraController::Context ctx;
        ctx.tileSize = Vec2f{64.f, 32.f};
        ctx.cursorTile = Vec2i{50, 50};
        controller.startTurnFocus(ctx.cursorTile, 0);
        controller.update(1.f / 60.f, camera, camera.getViewportSize(), ctx);
        require(camera.getOffset() == settled,
                "resizing during the intro caused a first-turn camera correction");
    }

    void testDeploymentLayoutHandoff()
    {
        for (const Vec2i output : {Vec2i{1280, 720}, Vec2i{1600, 900}, Vec2i{1920, 1080}})
        {
            const BattleLayout framed = computeBattleLayout(output.x, output.y, BattleLayoutMode::Framed);
            const BattleLayout full = computeBattleLayout(output.x, output.y, BattleLayoutMode::Fullscreen);
            Camera oldCamera;
            oldCamera.setTileSize(64, 32);
            oldCamera.setViewportSize(Vec2f{static_cast<float>(framed.playRect.w), static_cast<float>(output.y)});
            oldCamera.setRenderScale(static_cast<float>(framed.artScale));
            oldCamera.setZoom(framed.worldScale / framed.artScale);
            oldCamera.setOffset(Vec2f{-100.f, 230.f});
            Camera camera = oldCamera;
            camera.setViewportSize(Vec2f{static_cast<float>(output.x), static_cast<float>(output.y)});
            preserveBattleLayoutView(camera, oldCamera, framed, full);
            for (const Vec2i tile : {Vec2i{8, 9}, Vec2i{13, 2}})
            {
                const Vec2f oldPos = oldCamera.tileToScreen(tile);
                const Vec2f newPos = camera.tileToScreen(tile);
                require(std::abs(oldPos.x + framed.playRect.x - newPos.x) < 0.01f &&
                            std::abs(oldPos.y - newPos.y) < 0.01f,
                        "deployment-to-combat layout changed the on-screen map position");
            }
        }
    }

    void testCursorDeadZone()
    {
        Camera camera;
        const Vec2f view{640.f, 360.f};
        camera.setTileSize(64, 32);
        camera.setMapSize(100, 100);
        camera.setViewportSize(view);
        camera.setMapBoundsMargin(Vec2f{0.f, 0.f});
        BattleCameraController controller;
        BattleCameraController::Context ctx;
        ctx.tileSize = Vec2f{64.f, 32.f};
        ctx.cursorTile = Vec2i{50, 50};
        controller.frameCursor(camera, view, ctx);
        const Vec2f initial = camera.getOffset();
        ctx.cursorTile = Vec2i{51, 51};
        for (int i = 0; i < 60; ++i)
            controller.update(1.f / 60.f, camera, view, ctx);
        require(std::abs(camera.getOffset().x - initial.x) < 0.01f &&
                    std::abs(camera.getOffset().y - initial.y) < 0.01f,
                "cursor inside dead zone moved the camera");
    }

    void testCameraFocusIsSticky()
    {
        Camera camera;
        const Vec2f view{640.f, 360.f};
        camera.setTileSize(64, 32);
        camera.setMapSize(100, 100);
        camera.setViewportSize(view);
        camera.setMapBoundsMargin(Vec2f{0.f, 0.f});
        BattleCameraController controller;
        BattleCameraController::Context ctx;
        ctx.tileSize = Vec2f{64.f, 32.f};
        ctx.cursorTile = Vec2i{50, 50};
        controller.frameCursor(camera, view, ctx);
        ctx.cursorTile = Vec2i{55, 50};
        ctx.centerOnIso = Vec2f{160.f, 1680.f};
        for (int i = 0; i < 120; ++i)
            controller.update(1.f / 60.f, camera, view, ctx);
        const Vec2f focused = camera.getOffset();
        ctx.centerOnIso.reset();
        for (int i = 0; i < 120; ++i)
            controller.update(1.f / 60.f, camera, view, ctx);
        require(camera.getOffset() == focused,
                "camera returned to a previous view after focus ended");
    }

    void testTurnFocusAndTargetTracking()
    {
        Camera camera;
        const Vec2f view{640.f, 360.f};
        camera.setTileSize(64, 32);
        camera.setMapSize(100, 100);
        camera.setViewportSize(view);
        camera.setMapBoundsMargin(Vec2f{0.f, 0.f});
        BattleCameraController controller;
        BattleCameraController::Context ctx;
        ctx.tileSize = Vec2f{64.f, 32.f};
        ctx.cursorTile = Vec2i{40, 40};
        controller.frameCursor(camera, view, ctx);
        ctx.cursorTile = Vec2i{50, 50};
        controller.startTurnFocus(ctx.cursorTile, 0);
        controller.update(1.f / 60.f, camera, view, ctx);
        float y = camera.tileToScreen(ctx.cursorTile).y;
        require(y > view.y * 0.5f + 1.f, "turn focus snapped rather than panned");
        for (int i = 0; i < 180; ++i)
            controller.update(1.f / 60.f, camera, view, ctx);
        require(std::abs(camera.tileToScreen(ctx.cursorTile).y - (view.y * 0.5f + 22.f)) < 1.f,
                "turn focus did not settle");

        controller.startTurnFocus(Vec2i{70, 70}, 0);
        ctx.cursorTile = Vec2i{50, 50};
        const Vec2f interrupted = camera.getOffset();
        controller.update(1.f / 60.f, camera, view, ctx);
        require(std::abs(camera.getOffset().y - interrupted.y) < 1.f,
                "turn pan ignored changed cursor");

        controller.startTurnFocus(Vec2i{60, 60}, 0, false);
        controller.update(1.f / 60.f, camera, view, ctx);
        require(camera.getOffset().y > interrupted.y + 1.f,
                "enemy turn pan was interrupted by the player cursor");
        ctx.cursorTile = Vec2i{50, 50};
        controller.startTurnFocus(ctx.cursorTile, 0);
        for (int i = 0; i < 180; ++i)
            controller.update(1.f / 60.f, camera, view, ctx);

        ctx.centerOnIso = Vec2f{0.f, 1760.f};
        ctx.quickCenter = true;
        require(!controller.isCenteredOn(camera, view, *ctx.centerOnIso),
                "distant target incorrectly marked as centered");
        for (int i = 0; i < 180; ++i)
            controller.update(1.f / 60.f, camera, view, ctx);
        const Vec2f screen = camera.tileToScreen(Vec2i{55, 55});
        require(std::abs(screen.x - view.x * 0.5f) < 1.f &&
                    std::abs(screen.y - view.y * 0.5f) < 1.f,
                "global focus was not centered");
        require(controller.isCenteredOn(camera, view, *ctx.centerOnIso),
                "centered target not ready for playback");
        ctx.centerOnIso = Vec2f{0.f, -10000.f};
        for (int i = 0; i < 180; ++i)
            controller.update(1.f / 60.f, camera, view, ctx);
        require(controller.isCenteredOn(camera, view, *ctx.centerOnIso),
                "map bounds prevented playback readiness");
    }

    void testResolutionTrackEasesInsteadOfCutting()
    {
        Camera camera;
        const Vec2f view{640.f, 360.f};
        camera.setTileSize(64, 32);
        camera.setMapSize(100, 100);
        camera.setViewportSize(view);
        camera.setMapBoundsMargin(Vec2f{0.f, 0.f});
        BattleCameraController controller;
        BattleCameraController::Context ctx;
        ctx.tileSize = Vec2f{64.f, 32.f};
        ctx.cursorTile = Vec2i{50, 50};
        controller.frameCursor(camera, view, ctx);

        ctx.phase = BattleCameraController::Phase::ResolutionTrack;
        ctx.casterTile = Vec2i{50, 50};
        ctx.focusTile = Vec2i{56, 50};
        for (int i = 0; i < 180; ++i)
            controller.update(1.f / 60.f, camera, view, ctx);
        require(controller.isCenteredOn(
                    camera, view,
                    battleworld::unitCenterIso(ctx.focusTile, ctx.tileSize, 0.f)),
                "resolution beat did not reach its hit target");

        // Hand the beat back to the actor (the moment the old code cut).
        // One frame must start easing, not teleport the view.
        const Vec2f before = camera.getOffset();
        const Vec2f actorIso =
            battleworld::unitCenterIso(ctx.casterTile, ctx.tileSize, 0.f);
        ctx.focusTile = ctx.casterTile;
        controller.update(1.f / 60.f, camera, view, ctx);
        require(camera.getOffset() != before,
                "beat hand-off did not start easing toward the actor");
        require(!controller.isCenteredOn(camera, view, actorIso),
                "beat hand-off teleported to the actor");

        for (int i = 0; i < 180; ++i)
            controller.update(1.f / 60.f, camera, view, ctx);
        require(controller.isCenteredOn(camera, view, actorIso),
                "beat hand-off never settled on the actor");
    }

    void testMovementCameraFollow()
    {
        Camera camera;
        const Vec2f view{640.f, 360.f};
        camera.setTileSize(64, 32);
        camera.setMapSize(100, 100);
        camera.setViewportSize(view);
        camera.setMapBoundsMargin(Vec2f{0.f, 0.f});
        BattleCameraController controller;
        BattleCameraController::Context ctx;
        ctx.tileSize = Vec2f{64.f, 32.f};
        ctx.cursorTile = Vec2i{50, 50};
        controller.frameCursor(camera, view, ctx);
        controller.startTurnFocus(Vec2i{70, 70}, 0, false);
        ctx.followMovement = true;
        ctx.followTile = Vec2f{50.f, 50.f};
        controller.update(1.f / 60.f, camera, view, ctx);

        for (int i = 1; i <= 30; ++i)
        {
            ctx.followTile = Vec2f{50.f + static_cast<float>(i) * 0.1f, 50.f};
            ctx.followHeight = static_cast<float>(i) * 0.05f;
            controller.update(1.f / 60.f, camera, view, ctx);
            Vec2f screen = camera.tileToScreen(ctx.followTile);
            screen.y -= (ctx.followHeight * 16.f + 22.f) * camera.getZoom() * camera.getRenderScale();
            require(std::abs(screen.x - view.x * 0.5f) < 25.f &&
                        std::abs(screen.y - view.y * 0.5f) < 25.f,
                    "camera did not smoothly follow moving unit");
        }

        ctx.followMovement = false;
        controller.update(1.f / 60.f, camera, view, ctx);
        ctx.followMovement = true;
        ctx.followTile = Vec2f{70.f, 70.f};
        ctx.followHeight = 0.f;
        controller.update(1.f / 60.f, camera, view, ctx);
        const Vec2f screen = camera.tileToScreen(ctx.followTile);
        require(std::abs(screen.y - view.y * 0.5f) > 10.f,
                "new movement snapped instead of easing to its subject");

        ctx.followTile = Vec2f{0.f, 0.f};
        for (int i = 0; i < 180; ++i)
            controller.update(1.f / 60.f, camera, view, ctx);
        require(std::abs(camera.getOffset().x + view.x * 0.5f) < 1.f &&
                    std::abs(camera.getOffset().y) < 1.f,
                "movement follow did not respect the map edge");
    }

    void testMovementCameraSmoothsElevationMoreThanHorizontal()
    {
        Camera camera;
        const Vec2f view{640.f, 360.f};
        camera.setTileSize(64, 32);
        camera.setMapSize(100, 100);
        camera.setViewportSize(view);
        camera.setMapBoundsMargin(Vec2f{0.f, 0.f});
        BattleCameraController controller;
        BattleCameraController::Context ctx;
        ctx.tileSize = Vec2f{64.f, 32.f};
        ctx.cursorTile = Vec2i{50, 50};
        controller.frameCursor(camera, view, ctx);
        ctx.followMovement = true;
        ctx.followTile = Vec2f{50.f, 50.f};
        for (int i = 0; i < 120; ++i)
            controller.update(1.f / 60.f, camera, view, ctx);
        const Vec2f before = camera.getOffset();
        ctx.followTile = Vec2f{51.f, 49.f};
        controller.update(1.f / 60.f, camera, view, ctx);
        const float horizontal = camera.getOffset().x - before.x;
        ctx.followTile = Vec2f{50.f, 50.f};
        ctx.followHeight = 4.f;
        controller.update(1.f / 60.f, camera, view, ctx);
        const float vertical = before.y - camera.getOffset().y;
        require(horizontal > 0.f && vertical > 0.f && vertical < horizontal,
                "movement follow did not smooth elevation more than horizontal motion");
    }

    void testAllEnemyTargets()
    {
        const SkillData skill = SkillLoader::load("assets/skills/debug_fire_all.json");
        require(skill.targetAllEnemies && skill.visualOnHit.id == "fire", "all-enemy skill was not loaded");
        UnitData data{};
        data.race = Race::Human;
        data.gender = Gender::Female;
        Unit caster(data, RaceData{}, GenderData{}, Vec2i{0, 0});
        Unit ally(data, RaceData{}, GenderData{}, Vec2i{1, 0});
        data.team = 1;
        Unit enemy(data, RaceData{}, GenderData{}, Vec2i{2, 0});
        Unit dead(data, RaceData{}, GenderData{}, Vec2i{3, 0});
        dead.kill();
        data.team = 2;
        Unit enemy2(data, RaceData{}, GenderData{}, Vec2i{9, 9});
        Grid grid(10, 10);
        TileMapData mapData;
        mapData.width = 10;
        mapData.height = 10;
        mapData.tileWidth = 64;
        mapData.tileHeight = 32;
        mapData.layers.emplace_back();
        BattleMap map;
        require(map.buildFrom(mapData), "test map failed to build");
        map.at(9, 9).height = 8;
        PendingAttackController pending;
        pending.begin(&caster, Vec2i{0, 0}, nullptr, &skill, RangeRule{}, grid, map,
                      {&caster, &ally, &enemy, &dead, &enemy2, nullptr});
        require(pending.targets().size() == 2 && pending.focusedTarget() == &enemy,
                "all-enemy target filtering failed");
        const auto overview = pending.cameraTarget(map, 64, 32);
        require(overview && std::abs(overview->x - 32.f) < 0.01f &&
                    std::abs(overview->y - 74.f) < 0.01f,
                "target-all overview did not center the projected target bounds");
        require(pending.tiles().count(enemy2.getPosition()) == 1, "distant enemy not highlighted");
        const auto center = pending.focusedTargetCenter(map, 64, 32);
        require(center && std::abs(center->x - 64.f) < 0.01f &&
                    std::abs(center->y - 10.f) < 0.01f,
                "camera focus did not use the selected enemy");
        pending.cycleFocus(1);
        require(pending.focusedTarget() == &enemy2, "enemy focus did not cycle");
        const auto nextCenter = pending.focusedTargetCenter(map, 64, 32);
        require(nextCenter && std::abs(nextCenter->x) < 0.01f &&
                    std::abs(nextCenter->y - 138.f) < 0.01f,
                "camera focus did not follow the elevated selected enemy");
        pending.cycleFocus(1);
        require(pending.focusedTarget() == &enemy, "enemy focus did not wrap");
        pending.begin(&caster, enemy2.getPosition(), &enemy2, &skill, RangeRule{}, grid, map,
                      {&caster, &enemy, &enemy2});
        require(pending.focusedTarget() == &enemy, "target-all did not start with the nearest enemy");
        pending.begin(&caster, Vec2i{0, 0}, nullptr, &skill, RangeRule{}, grid, map, {&caster, &ally, &dead});
        require(pending.empty(), "all-enemy cast accepted without living enemies");
        require(!pending.focusedTargetCenter(map, 64, 32), "empty targets have a center");

        const SkillData all = SkillLoader::load("tests/data/skill_all_units.json");
        require(all.targetAllUnits && !all.targetAllEnemies, "all-units skill was not loaded");
        pending.begin(&caster, Vec2i{0, 0}, nullptr, &all, RangeRule{}, grid, map,
                      {&caster, &ally, &enemy, &dead, &enemy2, nullptr});
        require(pending.targets().size() == 4 && pending.targets().front() == &caster &&
                    pending.tiles().count(enemy2.getPosition()) == 1,
                "all-units targeting missed caster, allies or distant elevated enemies");

        SkillData areaSkill;
        areaSkill.area = 2;
        RangeRule areaRule;
        areaRule.area = 2;
        pending.begin(&caster, Vec2i{1, 0}, nullptr, &areaSkill, areaRule, grid, map,
                      {&enemy, &ally});
        require(pending.targets().size() == 2, "area skill missed nearby units");
        // Aiming frames the aim tile at unit center (the cast and hit beats use
        // the same height), not at the lower walkable floor surface.
        const auto areaOverview = pending.cameraTarget(map, 64, 32);
        const Vec2f aimTile = battleworld::unitCenterIso(map, Vec2i{1, 0}, 64, 32);
        require(areaOverview && std::abs(areaOverview->x - aimTile.x) < 0.01f &&
                    std::abs(areaOverview->y - aimTile.y) < 0.01f,
                "area targeting did not frame the aim tile like a unit");
        require(pending.focusedTarget() == &ally, "unit on area aim tile was not first");
        pending.cycleFocus(1);
        const auto areaCenter = pending.focusedTargetCenter(map, 64, 32);
        require(areaCenter && std::abs(areaCenter->x - 64.f) < 0.01f &&
                    std::abs(areaCenter->y - 10.f) < 0.01f,
                "area skill camera did not follow selected target");
        pending.cycleFocus(1);
        require(pending.focusedTarget() == &ally, "area target cycle did not wrap");
        pending.begin(&caster, Vec2i{1, 1}, nullptr, &areaSkill, areaRule, grid, map,
                      {&ally, &enemy});
        require(pending.focusedTarget() == &ally, "empty area aim did not prioritize the nearest unit");
    }

    void testEnemyPlansBasicAttacksOnly()
    {
        Grid grid(5, 5);
        TileMapData mapData;
        mapData.width = 5;
        mapData.height = 5;
        mapData.tileWidth = 64;
        mapData.tileHeight = 32;
        mapData.layers.emplace_back();
        BattleMap map;
        require(map.buildFrom(mapData), "enemy basic-attack map failed to build");

        UnitData enemyData;
        enemyData.team = 1;
        enemyData.maxMp = 8;
        enemyData.skillIds = {"thunder_jolt"};
        Unit enemy(enemyData, RaceData{}, GenderData{}, Vec2i{0, 0});
        UnitData targetData;
        targetData.team = 0;
        Unit target(targetData, RaceData{}, GenderData{}, Vec2i{2, 0});
        const SkillData basic = SkillData::makeBasicAttack();
        std::vector<Unit *> units{&enemy, &target};

        const auto plan = EnemyAI::planTurn(enemy, grid, map, units, &basic);
        require(plan.target == &target &&
                    plan.action == EnemyAI::EnemyTurnPlan::Action::BasicAttack &&
                    plan.wantsToMove && plan.destination == Vec2i{1, 0},
                "enemy planned a skill instead of moving into basic-attack range");

        target.setPosition(Vec2i{1, 0});
        const auto inRangePlan = EnemyAI::planTurn(enemy, grid, map, units, &basic);
        require(inRangePlan.target == &target && !inRangePlan.wantsToMove &&
                    inRangePlan.action == EnemyAI::EnemyTurnPlan::Action::BasicAttack,
                "enemy moved despite being able to make a basic attack");
    }

    void testEnemyTurnCostReflectsActionsAndActualMovement()
    {
        Grid grid(5, 5);
        TileMapData mapData;
        mapData.width = 5;
        mapData.height = 5;
        mapData.tileWidth = 64;
        mapData.tileHeight = 32;
        mapData.layers.emplace_back();
        BattleMap map;
        require(map.buildFrom(mapData), "enemy turn-cost map failed to build");
        const SkillData basic = SkillData::makeBasicAttack();

        UnitData enemyData;
        enemyData.team = 1;
        enemyData.moveRange = 2;
        enemyData.speed = 100;
        Unit stationaryEnemy(enemyData, RaceData{}, GenderData{}, Vec2i{0, 0});
        UnitData targetData;
        targetData.team = 0;
        Unit nearbyTarget(targetData, RaceData{}, GenderData{}, Vec2i{1, 0});
        std::vector<Unit *> stationaryUnits{&stationaryEnemy, &nearbyTarget};
        EnemyAI::takeTurn(stationaryEnemy, grid, map, stationaryUnits, basic);
        require(stationaryEnemy.hasActed() && !stationaryEnemy.hasMoved() &&
                    std::abs(TurnQueue::turnCostFor(stationaryEnemy) - 0.75f) < 0.001f,
                "stationary enemy attack paid movement cost");

        Unit waitingEnemy(enemyData, RaceData{}, GenderData{}, Vec2i{0, 1});
        std::vector<Unit *> waitingUnits{&waitingEnemy};
        EnemyAI::takeTurn(waitingEnemy, grid, map, waitingUnits, basic);
        require(!waitingEnemy.hasActed() && !waitingEnemy.hasMoved() &&
                    std::abs(TurnQueue::turnCostFor(waitingEnemy) - 0.4f) < 0.001f,
                "enemy wait paid movement cost");

        Unit movingEnemy(enemyData, RaceData{}, GenderData{}, Vec2i{0, 3});
        Unit distantTarget(targetData, RaceData{}, GenderData{}, Vec2i{4, 3});
        std::vector<Unit *> movingUnits{&movingEnemy, &distantTarget};
        EnemyAI::takeTurn(movingEnemy, grid, map, movingUnits, basic);
        require(movingEnemy.hasMoved() && !movingEnemy.hasActed() &&
                    std::abs(TurnQueue::turnCostFor(movingEnemy) - 0.5f) < 0.001f,
                "enemy movement without an attack did not use move cost");
    }

    void testEnemyTargetTieDoesNotDependOnUnitOrder()
    {
        UnitData enemyData{};
        enemyData.team = 1;
        Unit enemy(enemyData, RaceData{}, GenderData{}, Vec2i{2, 2});
        UnitData playerData{};
        Unit left(playerData, RaceData{}, GenderData{}, Vec2i{1, 2});
        Unit right(playerData, RaceData{}, GenderData{}, Vec2i{3, 2});
        std::vector<Unit *> first{&enemy, &left, &right};
        std::vector<Unit *> second{&right, &enemy, &left};
        require(EnemyAI::chooseTarget(enemy, first) == EnemyAI::chooseTarget(enemy, second),
                "enemy target changed when equivalent units were reordered");
    }

    void testEnemyMovementTieUsesStableTileOrder()
    {
        Grid grid(4, 4);
        TileMapData mapData;
        mapData.width = 4;
        mapData.height = 4;
        mapData.tileWidth = 64;
        mapData.tileHeight = 32;
        mapData.layers.emplace_back();
        BattleMap map;
        require(map.buildFrom(mapData), "enemy movement map failed to build");
        UnitData enemyData{};
        enemyData.team = 1;
        enemyData.moveRange = 1;
        Unit enemy(enemyData, RaceData{}, GenderData{}, Vec2i{0, 0});
        UnitData playerData{};
        Unit target(playerData, RaceData{}, GenderData{}, Vec2i{2, 2});
        std::vector<Unit *> units{&enemy, &target};
        const auto plan = EnemyAI::planTurn(enemy, grid, map, units);
        require(plan.wantsToMove && plan.destination == Vec2i{0, 1},
                "enemy movement tie did not choose first tile in coordinate order");
    }

    void testWeightedMovementFindsCheapestRoute()
    {
        Grid grid(4, 2);
        grid.getTile(Vec2i{1, 0}).moveCost = 2;
        TileMapData mapData;
        mapData.width = 4;
        mapData.height = 2;
        mapData.tileWidth = 64;
        mapData.tileHeight = 32;
        mapData.layers.emplace_back();
        BattleMap map;
        require(map.buildFrom(mapData), "weighted movement map failed to build");
        const auto result = MovementRange::compute(grid, map, Vec2i{0, 0}, 4, 0, {}, 1);
        const auto cost = result.costs.find(Vec2i{2, 1});
        require(cost != result.costs.end() && cost->second == 3,
                "weighted movement did not use cheapest route");
        require(result.reachable.count(Vec2i{3, 1}) == 1 && result.costs.at(Vec2i{3, 1}) == 4,
                "weighted movement omitted affordable destination");
        PathRules rules;
        rules.getNeighbors = [&grid](Vec2i from)
        {
            std::vector<Vec2i> neighbors;
            for (const Vec2i delta : {Vec2i{1, 0}, Vec2i{-1, 0}, Vec2i{0, 1}, Vec2i{0, -1}})
            {
                const Vec2i next = from + delta;
                if (grid.isValid(next))
                    neighbors.push_back(next);
            }
            return neighbors;
        };
        rules.moveCost = [&grid](Vec2i from, Vec2i to)
        { return grid.getMoveCost(from, to); };
        const auto path = Pathfinder::findPath(grid, PathRequest{Vec2i{0, 0}, Vec2i{3, 1}}, rules);
        require(!path.empty() && path.front() == Vec2i{0, 0} && path.back() == Vec2i{3, 1},
                "weighted reachable tile had no path");
        int costOfPath = 0;
        for (std::size_t i = 1; i < path.size(); ++i)
            costOfPath += grid.getMoveCost(path[i - 1], path[i]);
        require(costOfPath == 4, "weighted path cost disagreed with movement range");

        BattleSession session;
        session.init({UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{0, 0}},
                      UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{1, 1}}});
        Unit *actor = session.getUnitPtrs().front();
        const auto occupied = MovementCommitSystem::commitMovement(session, grid, map, actor, Vec2i{1, 1});
        require(!occupied.valid, "movement commit allowed landing on an ally");
        const auto committed = MovementCommitSystem::commitMovement(session, grid, map, actor, Vec2i{3, 1});
        require(committed.valid && !committed.teleport && !committed.segments.empty() &&
                    committed.segments.front().from == Vec2i{0, 0} &&
                    committed.segments.back().to == Vec2i{3, 1},
                "movement commit could not find a path through an ally");
        int committedCost = 0;
        for (const MoveSegment &segment : committed.segments)
            committedCost += grid.getMoveCost(segment.from, segment.to);
        require(committedCost == 4 && committed.cost == 4,
                "movement commit path disagreed with the least-cost range");
        actor->spendMovePoints(1);
        require(!MovementCommitSystem::commitMovement(session, grid, map, actor, Vec2i{3, 1}).valid,
                "movement commit accepted a path exceeding the remaining budget");

        StateMachine<Scene> machine;
        {
            BattleState pendingState(machine, nullptr, BattleRequest{}, {});
            auto pending = pendingState.makeHumanTurnContext();
            pending.grid = grid;
            pending.battleMap = map;
            pending.session.init({UnitSpawn{.unitFilePath = "assets/units/soldier.json",
                                            .startPos = Vec2i{0, 0}}});
            Unit *pendingUnit = pending.session.getUnitPtrs().front();
            pending.grid.getTile(Vec2i{0, 0}).occupied = true;
            pendingState.requestHumanWalk(pendingUnit, Vec2i{3, 1}, []() {});
            require(pendingUnit->getPosition() == Vec2i{0, 0} &&
                        !pendingState.movementAnimation().isAnimating(),
                    "player walk started before the camera could focus");
        }
        BattleState state(machine, nullptr, BattleRequest{}, {});
        auto context = state.makeHumanTurnContext();
        context.grid = grid;
        context.battleMap = map;
        context.session.init({UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{0, 0}},
                              UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{1, 1}}});
        Unit *moving = context.session.getUnitPtrs().front();
        context.grid.getTile(Vec2i{0, 0}).occupied = true;
        int completions = 0;
        state.beginUnitWalk(moving, Vec2i{3, 1}, false, [&completions]()
                            { ++completions; });
        require(moving->getPosition() == Vec2i{3, 1} && moving->getMoveRangeLeft() == 0 &&
                    !context.grid.getTile(Vec2i{0, 0}).occupied && context.grid.getTile(Vec2i{3, 1}).occupied,
                "battle walk did not commit the weighted move and occupancy");
        auto &animation = state.movementAnimation();
        require(animation.isAnimating() && animation.getVisualTilePos() == Vec2f{0.f, 0.f} && completions == 0,
                "battle walk did not begin at the original visual position");
        animation.update(0.075f);
        const Vec2f intermediate = animation.getVisualTilePos();
        require(animation.isAnimating() && intermediate != Vec2f{0.f, 0.f} &&
                    intermediate != Vec2f{3.f, 1.f} && completions == 0,
                "battle walk did not animate between tiles");
        animation.update(10.f);
        animation.update(10.f);
        require(!animation.isAnimating() && completions == 1,
                "battle walk did not finish exactly once");
        state.beginUnitWalk(moving, Vec2i{0, 0}, false, [&completions]()
                            { ++completions; });
        require(moving->getPosition() == Vec2i{3, 1} && moving->getMoveRangeLeft() == 0 &&
                    context.grid.getTile(Vec2i{3, 1}).occupied && completions == 2 &&
                    !animation.isAnimating(),
                "rejected battle walk changed state or failed to resume the turn");

        TileMapData corridorData;
        corridorData.width = 3;
        corridorData.height = 1;
        corridorData.tileWidth = 64;
        corridorData.tileHeight = 32;
        corridorData.layers.emplace_back();
        context.grid = Grid(3, 1);
        require(context.battleMap.buildFrom(corridorData), "teleport movement map failed to build");
        context.session.init({UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{0, 0}, .team = 0},
                              UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{1, 0}, .team = 2}});
        moving = context.session.getUnitPtrs().front();
        require(!MovementCommitSystem::commitMovement(context.session, context.grid, context.battleMap,
                                                      moving, Vec2i{2, 0})
                     .valid,
                "ordinary movement passed through an enemy");
        Gear teleportGear(ItemDefinition{}, GearSlot::Accessory, false, WeaponHandedness::OneHanded,
                          false, AccessorySubtype::Shoes, {}, GearSpecialEffect::TeleportMovement);
        EquipmentLoadout teleportLoadout{};
        teleportLoadout.slots[static_cast<std::size_t>(GearSlot::Accessory)] = &teleportGear;
        moving->setResolvedEquipmentLoadout(teleportLoadout);
        require(!MovementCommitSystem::commitMovement(context.session, context.grid, context.battleMap,
                                                      moving, Vec2i{1, 0})
                     .valid,
                "teleport movement landed on an enemy");
        context.grid.getTile(Vec2i{0, 0}).occupied = true;
        const int beforeTeleport = moving->getMoveRangeLeft();
        state.beginUnitWalk(moving, Vec2i{2, 0}, false, [&completions]()
                            { ++completions; });
        require(moving->getPosition() == Vec2i{2, 0} && moving->getMoveRangeLeft() == beforeTeleport - 2 &&
                    !context.grid.getTile(Vec2i{0, 0}).occupied && context.grid.getTile(Vec2i{2, 0}).occupied &&
                    completions == 3 && !animation.isAnimating(),
                "teleport movement did not cross the enemy and commit exactly once");
        context.grid = Grid(3, 1);
        context.session.init({UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{0, 0}, .team = 0},
                              UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{2, 0}, .team = 2}});
        moving = context.session.getUnitPtrs()[0];
        Unit *blocker = context.session.getUnitPtrs()[1];
        context.grid.getTile(Vec2i{0, 0}).occupied = true;
        const auto preview = MovementRange::compute(context.grid, context.battleMap, moving->getPosition(),
                                                    moving->getMoveRangeLeft(), moving->getTeam(),
                                                    context.session.getUnitPtrs(), moving->getJump());
        require(preview.reachable.count(Vec2i{1, 0}) == 1, "empty destination missing from movement preview");
        blocker->setPosition(Vec2i{1, 0});
        const int beforeBlocked = moving->getMoveRangeLeft();
        state.beginUnitWalk(moving, Vec2i{1, 0}, false, [&completions]()
                            { ++completions; });
        require(moving->getPosition() == Vec2i{0, 0} && moving->getMoveRangeLeft() == beforeBlocked &&
                    context.grid.getTile(Vec2i{0, 0}).occupied && completions == 4 && !animation.isAnimating(),
                "movement committed a destination occupied after preview");
    }

    void testMovementSegmentCurves()
    {
        UnitData data{};
        data.race = Race::Human;
        data.gender = Gender::Female;
        Unit unit(data, RaceData{}, GenderData{}, Vec2i{0, 0});

        // DROP: prep pause → quarter circle → recovery pause.
        {
            MovementAnimationController animation;
            animation.begin(&unit,
                            {MoveSegment{Vec2i{0, 0}, Vec2i{1, 0}, MoveSegmentKind::Drop}},
                            {5, 1}, []() {});
            require(std::abs(animation.getVisualHeight() - 5.0f) < 1e-4f,
                    "drop did not start at the origin height");

            const float baseFlight = Tuning::Movement::kDropBaseDuration +
                                     4.0f * Tuning::Movement::kDropDurationPerLevel;
            const float prep = Tuning::Movement::kDropPrepDuration;
            const float recovery = Tuning::Movement::kDropRecoveryDuration;

            // During prep: paused at the ledge, no movement.
            animation.update(prep * 0.5f);
            require(std::abs(animation.getVisualTilePos().x - 0.0f) < 1e-4f,
                    "drop moved horizontally during prep");
            require(std::abs(animation.getVisualHeight() - 5.0f) < 1e-4f,
                    "drop moved vertically during prep");

            // Half-way through the quarter circle it has drifted most of the
            // way across (sin 45° ≈ 0.71) but only begun to drop
            // (1 − cos 45° ≈ 0.29): the step off the ledge comes first.
            const float midFlight = prep + baseFlight * 0.5f;
            animation.update(midFlight - prep * 0.5f);
            require(animation.getVisualTilePos().x > 0.6f,
                    "drop did not drift off the ledge first");
            require(animation.getVisualHeight() > 3.0f &&
                        animation.getVisualHeight() < 5.0f,
                    "drop fell too fast before leaving the ledge");

            // End of the quarter circle: landed exactly on the destination.
            const float flightEnd = prep + baseFlight;
            animation.update(flightEnd - midFlight);
            require(std::abs(animation.getVisualTilePos().x - 1.0f) < 1e-3f,
                    "drop did not reach the destination tile");
            require(std::abs(animation.getVisualHeight() - 1.0f) < 1e-3f,
                    "drop did not land on the destination height");

            // Recovery: the unit pauses on the destination before moving on.
            animation.update(recovery * 0.5f);
            require(std::abs(animation.getVisualTilePos().x - 1.0f) < 1e-3f,
                    "drop moved during recovery");
            require(std::abs(animation.getVisualHeight() - 1.0f) < 1e-3f,
                    "drop rose during recovery");

            float previous = animation.getVisualHeight();
            float maxHeight = 5.0f;
            bool monotonic = true;
            for (int i = 0; i < 600 && animation.isAnimating(); ++i)
            {
                animation.update(1.0f / 240.0f);
                const float height = animation.getVisualHeight();
                if (height > previous + 1e-4f)
                    monotonic = false;
                previous = height;
                maxHeight = std::max(maxHeight, height);
            }
            require(!animation.isAnimating(), "drop animation did not finish");
            require(monotonic && maxHeight <= 5.0001f,
                    "drop height increased or exceeded the origin");
            require(std::abs(animation.getVisualHeight() - 1.0f) < 1e-4f,
                    "drop did not end on the destination height");
        }

        // CLIMB: prep pause → asymmetric arc (vertical launch, late peak,
        // forward diagonal touchdown) → recovery pause.
        {
            MovementAnimationController animation;
            animation.begin(&unit,
                            {MoveSegment{Vec2i{0, 0}, Vec2i{1, 0}, MoveSegmentKind::Climb}},
                            {0, 1}, []() {});
            require(std::abs(animation.getVisualHeight()) < 1e-4f,
                    "climb did not start at the origin height");

            const float baseFlight =
                Tuning::Movement::kWalkDuration * Tuning::Movement::kJumpWalkTimeFactor;
            const float prep = Tuning::Movement::kJumpPrepDuration;

            // During prep: paused at ledge, no movement.
            animation.update(prep * 0.5f);
            require(std::abs(animation.getVisualTilePos().x - 0.0f) < 1e-4f,
                    "climb moved horizontally during prep");
            require(std::abs(animation.getVisualHeight() - 0.0f) < 1e-4f,
                    "climb moved vertically during prep");

            // Early flight: just after prep, moving horizontally and vertically.
            const float earlyFlight = prep + baseFlight * 0.1f;
            animation.update(earlyFlight - prep * 0.5f);
            const float earlyX = animation.getVisualTilePos().x;
            require(earlyX > 0.0f && earlyX < 0.2f,
                    "climb did not start moving immediately after prep");
            require(animation.getVisualHeight() > 0.0f,
                    "climb did not leave the ground");

            // Mid-flight: still climbing; the arc peaks at
            // 1 - kJumpDescentFraction, not at half-flight. Horizontal travel
            // is p^kJumpLandingSpeedShare, so it is only a quarter across here.
            const float midFlight = prep + baseFlight * 0.5f;
            animation.update(midFlight - earlyFlight);
            const float halfX =
                std::pow(0.5f, Tuning::Movement::kJumpLandingSpeedShare);
            require(std::abs(animation.getVisualTilePos().x - halfX) < 0.05f,
                    "climb horizontal did not follow the eased curve");
            require(animation.getVisualHeight() > 1.0f,
                    "climb did not clear the higher tile by half-flight");

            // The peak sits late in the flight, so the drop onto the landing
            // tile is short instead of a long slide down the arc.
            const float apexP = 1.0f - Tuning::Movement::kJumpDescentFraction;
            const float apexTime = prep + baseFlight * apexP;
            animation.update(apexTime - midFlight);
            require(animation.getVisualHeight() > 1.5f,
                    "climb did not peak above the higher tile");
            require(animation.getVisualTilePos().x >
                        std::pow(apexP, Tuning::Movement::kJumpLandingSpeedShare) - 0.02f,
                    "climb did not ride the eased curve to the late peak");

            // Sample the rest of flight + recovery: must land exactly, camera ignores arc.
            float maxHeight = animation.getVisualHeight();
            float maxCameraHeight = animation.getCameraHeight();
            for (int i = 0; i < 600 && animation.isAnimating(); ++i)
            {
                animation.update(1.0f / 240.0f);
                maxHeight = std::max(maxHeight, animation.getVisualHeight());
                maxCameraHeight = std::max(maxCameraHeight, animation.getCameraHeight());
            }
            require(!animation.isAnimating(), "climb animation did not finish");
            require(std::abs(animation.getVisualHeight() - 1.0f) < 1e-4f,
                    "climb did not end on the destination height");
            require(maxHeight > 1.0f + 0.05f,
                    "climb did not clear the higher tile");
            require(maxCameraHeight <= 1.0001f,
                    "camera followed the climb arc");
        }

        // CLIMB touchdown keeps horizontal momentum: the final 1% of the flight
        // still covers ~2% of the jump (p²), so the unit lands on a slope
        // instead of dropping vertically onto the tile.
        {
            MovementAnimationController animation;
            animation.begin(&unit,
                            {MoveSegment{Vec2i{0, 0}, Vec2i{1, 0}, MoveSegmentKind::Climb}},
                            {0, 1}, []() {});
            const float flight =
                Tuning::Movement::kWalkDuration * Tuning::Movement::kJumpWalkTimeFactor;
            const float prep = Tuning::Movement::kJumpPrepDuration;

            animation.update(prep + flight * 0.99f);
            const float nearX = animation.getVisualTilePos().x;
            const float nearHeight = animation.getVisualHeight();
            animation.update(flight * 0.01f); // reach the end of the flight
            require(animation.getVisualTilePos().x - nearX > 0.01f,
                    "climb lost horizontal momentum at touchdown (vertical drop)");
            require(animation.getVisualHeight() < nearHeight,
                    "climb rose instead of descending into touchdown");
        }

        // WALK_FLAT: no vertical motion at all.
        {
            MovementAnimationController animation;
            animation.begin(&unit,
                            {MoveSegment{Vec2i{0, 0}, Vec2i{1, 0}, MoveSegmentKind::WalkFlat}},
                            {2, 2}, []() {});
            for (int i = 0; i < 60 && animation.isAnimating(); ++i)
            {
                animation.update(1.0f / 240.0f);
                require(std::abs(animation.getVisualHeight() - 2.0f) < 1e-4f,
                        "flat walk moved vertically");
            }
            require(!animation.isAnimating(), "flat walk did not finish");
            require(std::abs(animation.getVisualHeight() - 2.0f) < 1e-4f,
                    "flat walk ended at the wrong height");
        }

        // GAP_JUMP: prep pause → asymmetric arc over two tiles → recovery pause.
        {
            MovementAnimationController animation;
            animation.begin(&unit,
                            {MoveSegment{Vec2i{0, 0}, Vec2i{2, 0}, MoveSegmentKind::GapJump}},
                            {5, 5}, []() {});
            const float baseFlight =
                Tuning::Movement::kWalkDuration *
                Tuning::Movement::kJumpWalkTimeFactor; // same air time as a climb
            const float prep = Tuning::Movement::kJumpPrepDuration;

            // During prep: paused.
            animation.update(prep * 0.5f);
            require(std::abs(animation.getVisualTilePos().x - 0.0f) < 1e-4f,
                    "gap jump moved horizontally during prep");
            require(std::abs(animation.getVisualHeight() - 5.0f) < 1e-4f,
                    "gap jump moved vertically during prep");

            // The hump peaks at 1 - kJumpDescentFraction of the flight (past
            // the midpoint), so the drop onto the landing tile is short.
            const float apexP = 1.0f - Tuning::Movement::kJumpDescentFraction;
            const float apexTime = prep + baseFlight * apexP;
            animation.update(apexTime - prep * 0.5f);
            require(animation.getVisualTilePos().x > 1.0f,
                    "gap jump peaked before reaching the midpoint");
            require(std::abs(animation.getVisualHeight() -
                             (5.0f + Tuning::Movement::kJumpArcHeight)) < 0.02f,
                    "gap jump did not peak at the configured apex");

            // Run to completion (flight + recovery).
            float maxHeight = animation.getVisualHeight();
            float maxCameraHeight = animation.getCameraHeight();
            for (int i = 0; i < 600 && animation.isAnimating(); ++i)
            {
                animation.update(1.0f / 240.0f);
                maxHeight = std::max(maxHeight, animation.getVisualHeight());
                maxCameraHeight = std::max(maxCameraHeight, animation.getCameraHeight());
            }
            require(!animation.isAnimating(), "gap jump animation did not finish");
            require(maxHeight > 5.0f + Tuning::Movement::kJumpArcHeight * 0.5f,
                    "gap jump had no ballistic hump");
            require(maxCameraHeight <= 5.0001f, "camera followed the gap jump arc");
            require(std::abs(animation.getVisualHeight() - 5.0f) < 1e-4f,
                    "gap jump did not end on the destination height");
        }

        // JUMP DURATION: air time is 150% of a flat-tile walk and does not grow
        // with the height climbed or with the width of the gap; the prep and
        // recovery pauses are added on top.
        {
            const auto totalDuration = [&](MoveSegment segment, int from, int to)
            {
                MovementAnimationController animation;
                animation.begin(&unit, {segment}, {from, to}, []() {});

                float elapsed = 0.0f;
                constexpr float kStep = 1.0f / 1000.0f;
                while (animation.isAnimating() && elapsed < 5.0f)
                {
                    animation.update(kStep);
                    elapsed += kStep;
                }
                return elapsed;
            };

            const float expected =
                Tuning::Movement::kJumpPrepDuration +
                Tuning::Movement::kWalkDuration * Tuning::Movement::kJumpWalkTimeFactor +
                Tuning::Movement::kJumpRecoveryDuration;

            const float climb = totalDuration(
                MoveSegment{Vec2i{0, 0}, Vec2i{1, 0}, MoveSegmentKind::Climb}, 0, 1);
            const float highClimb = totalDuration(
                MoveSegment{Vec2i{0, 0}, Vec2i{1, 0}, MoveSegmentKind::Climb}, 0, 3);
            const float gapJump = totalDuration(
                MoveSegment{Vec2i{0, 0}, Vec2i{2, 0}, MoveSegmentKind::GapJump}, 5, 5);

            require(std::abs(climb - expected) < 0.002f,
                    "climb is not 150% of a flat-tile walk plus the pauses");
            require(std::abs(highClimb - climb) < 0.002f,
                    "climbing higher slowed the jump");
            require(std::abs(gapJump - climb) < 0.002f,
                    "gap jump air time differs from a one-tile climb");
        }
    }

    void testGapJumpMovementRules()
    {
        const auto makeMap = [](int width, int height)
        {
            TileMapData mapData;
            mapData.width = width;
            mapData.height = height;
            mapData.tileWidth = 64;
            mapData.tileHeight = 32;
            mapData.layers.emplace_back();
            BattleMap map;
            require(map.buildFrom(mapData), "gap jump test map failed to build");
            return map;
        };

        // ORIGIN h=5, MID h=0, DEST h=5: edge exists at GAP_JUMP_COST.
        {
            Grid grid(3, 1);
            BattleMap map = makeMap(3, 1);
            map.at(0, 0).height = 5;
            map.at(1, 0).height = 0;
            map.at(2, 0).height = 5;

            const auto range = MovementRange::compute(grid, map, Vec2i{0, 0}, 10, 0, {}, 3);
            require(range.reachable.count(Vec2i{2, 0}) == 1,
                    "gap jump edge was not generated");
            require(range.costs.at(Vec2i{2, 0}) == Tuning::Movement::kGapJumpCost,
                    "gap jump edge used the wrong cost");
        }

        // DEST h=4 still valid; h=6 and h=3 are not; jump < 3 is not.
        {
            Grid grid(3, 1);
            BattleMap map = makeMap(3, 1);
            map.at(0, 0).height = 5;
            map.at(1, 0).height = 0;
            map.at(2, 0).height = 4;

            require(MovementRange::compute(grid, map, Vec2i{0, 0}, 10, 0, {}, 3)
                            .reachable.count(Vec2i{2, 0}) == 1,
                    "gap jump rejected a one-level drop");

            map.at(2, 0).height = 6;
            require(MovementRange::compute(grid, map, Vec2i{0, 0}, 10, 0, {}, 3)
                            .reachable.count(Vec2i{2, 0}) == 0,
                    "gap jump allowed a climb");

            map.at(2, 0).height = 3;
            require(MovementRange::compute(grid, map, Vec2i{0, 0}, 10, 0, {}, 3)
                            .reachable.count(Vec2i{2, 0}) == 0,
                    "gap jump allowed a two-level drop");
        }
        {
            Grid grid(3, 1);
            BattleMap map = makeMap(3, 1);
            map.at(0, 0).height = 5;
            map.at(1, 0).height = 0;
            map.at(2, 0).height = 5;
            require(MovementRange::compute(grid, map, Vec2i{0, 0}, 10, 0, {}, 2)
                            .reachable.count(Vec2i{2, 0}) == 0,
                    "gap jump accepted a jump stat below the minimum");
        }

        // MID wall at/below the allowed rise is jumpable; above it is not.
        {
            Grid grid(3, 1);
            BattleMap map = makeMap(3, 1);
            map.at(0, 0).height = 5;
            map.at(1, 0).height = 0;
            map.at(1, 0).impassable = true;
            map.at(2, 0).height = 5;

            require(MovementRange::compute(grid, map, Vec2i{0, 0}, 10, 0, {}, 3)
                            .reachable.count(Vec2i{2, 0}) == 1,
                    "gap jump rejected a low wall");

            map.at(1, 0).height = 5 + Tuning::Movement::kGapJumpMaxMidRise + 1;
            require(MovementRange::compute(grid, map, Vec2i{0, 0}, 10, 0, {}, 3)
                            .reachable.count(Vec2i{2, 0}) == 0,
                    "gap jump cleared a wall above the allowed rise");
        }

        // Allies never block MID; enemies follow ENEMY_ON_MID_BLOCKS_JUMP.
        {
            UnitData data{};
            data.race = Race::Human;
            data.gender = Gender::Female;
            Unit ally(data, RaceData{}, GenderData{}, Vec2i{1, 0});
            data.team = 2;
            Unit enemy(data, RaceData{}, GenderData{}, Vec2i{1, 0});

            Grid grid(3, 1);
            BattleMap map = makeMap(3, 1);
            map.at(0, 0).height = 5;
            map.at(1, 0).height = 0;
            map.at(2, 0).height = 5;

            const auto allyRange = MovementRange::compute(grid, map, Vec2i{0, 0}, 10, 0, {&ally}, 3);
            require(allyRange.reachable.count(Vec2i{2, 0}) == 1,
                    "ally on MID blocked a gap jump");

            const auto enemyRange = MovementRange::compute(grid, map, Vec2i{0, 0}, 10, 0, {&enemy}, 3);
            require((enemyRange.reachable.count(Vec2i{2, 0}) == 1) !=
                        Tuning::Movement::kEnemyOnMidBlocksJump,
                    "enemy-on-MID config did not match its rule");
        }

        // Occupied DEST is never a landing tile; an ally there can be crossed.
        {
            UnitData data{};
            data.race = Race::Human;
            data.gender = Gender::Female;
            Unit ally(data, RaceData{}, GenderData{}, Vec2i{2, 0});
            data.team = 2;
            Unit enemy(data, RaceData{}, GenderData{}, Vec2i{2, 0});

            Grid grid(4, 1);
            BattleMap map = makeMap(4, 1);
            map.at(0, 0).height = 5;
            map.at(1, 0).height = 0;
            map.at(2, 0).height = 5;
            map.at(3, 0).height = 5;

            const auto allyRange = MovementRange::compute(grid, map, Vec2i{0, 0}, 10, 0, {&ally}, 3);
            require(allyRange.reachable.count(Vec2i{2, 0}) == 0,
                    "ally-occupied DEST was a landing tile");
            require(allyRange.reachable.count(Vec2i{3, 0}) == 1,
                    "ally-occupied DEST could not be crossed");

            const auto enemyRange = MovementRange::compute(grid, map, Vec2i{0, 0}, 10, 0, {&enemy}, 3);
            require(enemyRange.reachable.count(Vec2i{2, 0}) == 0 &&
                        enemyRange.reachable.count(Vec2i{3, 0}) == 0,
                    "enemy-occupied DEST was reachable");
        }

        // Gap jump inside a longer path, and its committed segment kinds.
        {
            Grid grid(5, 1);
            BattleMap map = makeMap(5, 1);
            map.at(0, 0).height = 5;
            map.at(1, 0).height = 5;
            map.at(2, 0).height = 0;
            map.at(3, 0).height = 5;
            map.at(4, 0).height = 5;

            const auto range = MovementRange::compute(grid, map, Vec2i{0, 0}, 10, 0, {}, 3);
            require(range.reachable.count(Vec2i{4, 0}) == 1,
                    "gap jump was not usable inside a longer path");
            require(range.costs.at(Vec2i{4, 0}) ==
                        1 + Tuning::Movement::kGapJumpCost + 1,
                    "long gap-jump path had the wrong cost");

            BattleSession session;
            session.init({UnitSpawn{.unitFilePath = "assets/units/soldier.json",
                                    .startPos = Vec2i{0, 0}}});
            Unit *actor = session.getUnitPtrs().front();
            auto snapshot = actor->snapshot();
            snapshot.data.jump = 3;
            snapshot.data.moveRange = 10;
            snapshot.moveRangeLeft = 10;
            require(actor->restoreSnapshot(snapshot),
                    "could not raise the test unit's jump stat");

            const auto committed =
                MovementCommitSystem::commitMovement(session, grid, map, actor, Vec2i{4, 0});
            require(committed.valid && committed.segments.size() == 3,
                    "long gap-jump path did not commit three segments");
            require(committed.segments[0].kind == MoveSegmentKind::WalkFlat &&
                        committed.segments[1].kind == MoveSegmentKind::GapJump &&
                        committed.segments[2].kind == MoveSegmentKind::WalkFlat,
                    "long gap-jump path had the wrong segment kinds");
            require(committed.cost == 1 + Tuning::Movement::kGapJumpCost + 1,
                    "committed gap-jump path had the wrong cost");

            std::vector<int> heights;
            heights.push_back(map.at(committed.segments.front().from.x,
                                     committed.segments.front().from.y)
                                  .height);
            for (const MoveSegment &segment : committed.segments)
                heights.push_back(map.at(segment.to.x, segment.to.y).height);

            MovementAnimationController animation;
            animation.begin(actor, committed.segments, heights, []() {});
            for (int i = 0; i < 1200 && animation.isAnimating(); ++i)
                animation.update(1.0f / 240.0f);
            require(!animation.isAnimating(), "long gap-jump animation did not finish");
            require(std::abs(animation.getVisualHeight() - 5.0f) < 1e-4f,
                    "long gap-jump animation did not settle on the destination");
        }

        // Single gap jump: arcs into the air and lands exactly.
        {
            UnitData data{};
            data.race = Race::Human;
            data.gender = Gender::Female;
            Unit unit(data, RaceData{}, GenderData{}, Vec2i{0, 0});

            MovementAnimationController animation;
            animation.begin(&unit,
                            {MoveSegment{Vec2i{0, 0}, Vec2i{2, 0}, MoveSegmentKind::GapJump}},
                            {5, 5}, []() {});
            float maxHeight = 0.0f;
            for (int i = 0; i < 600 && animation.isAnimating(); ++i)
            {
                animation.update(1.0f / 240.0f);
                maxHeight = std::max(maxHeight, animation.getVisualHeight());
            }
            require(!animation.isAnimating(), "gap jump did not finish");
            require(maxHeight > 5.0f + Tuning::Movement::kJumpArcHeight - 0.01f,
                    "gap jump did not arc into the air");
            require(std::abs(animation.getVisualHeight() - 5.0f) < 1e-4f,
                    "gap jump did not end exactly on the destination height");
        }
    }

    void testSharedSkillResolutionAndBattleRewards()
    {
        App app("Battle integration test", 1280, 720);
        {
            RosterUnit unit;
            unit.instanceId = 9910;
            unit.templatePath = "assets/units/soldier.json";
            unit.baseClass = BaseClass::Soldier;
            unit.skillPoints = 3;
            unit.skills.setClass(BaseClass::Soldier, PromotionClass::None);
            RosterSystem roster;
            roster.setUnits({unit});
            UIManager ui;
            ui.push<SkillProgressionWindow>(WindowId::PartySkills, *roster.findById(9910), roster);
            require(ui.hasBlockingWindow(), "skill window did not block input below it");
            auto press = [&ui](SDL_Scancode code, bool repeat = false)
            {
                SDL_Event event{};
                event.type = SDL_EVENT_KEY_DOWN;
                event.key.scancode = code;
                require(SDL_PushEvent(&event), "could not queue skill window input");
                Input &input = Input::instance();
                require(input.pollEvents(), "unexpected quit while testing skill input");
                ui.update(0.016f);
                ui.handleInput(input);
                if (repeat)
                {
                    event.key.repeat = true;
                    require(SDL_PushEvent(&event), "could not queue repeated skill input");
                    require(input.pollEvents(), "unexpected quit during repeated skill input");
                    ui.update(0.5f);
                    ui.handleInput(input);
                }
                event.type = SDL_EVENT_KEY_UP;
                require(SDL_PushEvent(&event), "could not release skill window input");
                require(input.pollEvents(), "unexpected quit while releasing skill input");
                ui.update(0.016f);
                ui.handleInput(input);
            };
            press(SDL_SCANCODE_RETURN, true);
            require(roster.findById(9910)->skillPoints == 3 &&
                        roster.findById(9910)->skills.levelOf("slash") == 0,
                    "opening skill confirmation spent points");
            press(SDL_SCANCODE_ESCAPE);
            require(ui.drainEvents().empty(), "canceling skill confirmation closed the window");
            press(SDL_SCANCODE_RETURN);
            require(roster.findById(9910)->skillPoints == 3,
                    "skill confirmation was not canceled");
            press(SDL_SCANCODE_RETURN);
            require(roster.findById(9910)->skillPoints == 2 &&
                        roster.findById(9910)->skills.levelOf("slash") == 1 &&
                        roster.findById(9910)->skills.isEquipped("slash"),
                    "confirming a skill did not spend once and auto-equip");
            press(SDL_SCANCODE_TAB);
            press(SDL_SCANCODE_RETURN);
            require(!roster.findById(9910)->skills.isEquipped("slash"),
                    "skill equip mode did not unequip the selected skill");
            press(SDL_SCANCODE_RETURN);
            require(roster.findById(9910)->skills.isEquipped("slash") &&
                        roster.findById(9910)->skillPoints == 2,
                    "skill equip mode changed points or failed to re-equip");
            press(SDL_SCANCODE_ESCAPE);
            require(ui.drainEvents().size() == 1, "closing skill window did not emit a UI event");

            ui.clear();
            RosterUnit *changed = roster.findById(9910);
            changed->skillPoints = 3;
            changed->skills = SkillProgression(BaseClass::Soldier, PromotionClass::None);
            ui.push<SkillProgressionWindow>(WindowId::PartySkills, *changed, roster);
            press(SDL_SCANCODE_RETURN);
            changed->baseClass = BaseClass::Mage;
            changed->skills = SkillProgression(BaseClass::Mage, PromotionClass::None);
            press(SDL_SCANCODE_RETURN);
            require(changed->skills.getBaseClass() == BaseClass::Mage &&
                        changed->skillPoints == 3 && !changed->skills.isLearned("slash"),
                    "stale skill confirmation changed the unit's class or spent points");
            press(SDL_SCANCODE_RETURN);
            require(changed->skillPoints == 3 && !changed->skills.isLearned("fireball"),
                    "refreshed class skipped skill confirmation");
            press(SDL_SCANCODE_RETURN);
            require(changed->skills.getBaseClass() == BaseClass::Mage && changed->skillPoints == 2 &&
                        changed->skills.isLearned("fireball"),
                    "refreshed skill window did not use the unit's current class");

            ui.clear();
            changed->baseClass = BaseClass::Soldier;
            changed->skillPoints = 3;
            changed->skills = SkillProgression(BaseClass::Soldier, PromotionClass::None);
            ui.push<SkillProgressionWindow>(WindowId::PartySkills, *changed, roster);
            press(SDL_SCANCODE_RETURN);
            changed->skills.setClass(BaseClass::Soldier, PromotionClass::Knight);
            press(SDL_SCANCODE_RETURN);
            require(changed->skills.getPromotion() == PromotionClass::Knight &&
                        changed->skillPoints == 3 && !changed->skills.isLearned("slash"),
                    "stale skill confirmation reverted promotion or spent points");
            changed->baseClass = BaseClass::Mage;
            press(SDL_SCANCODE_RETURN);
            require(changed->skills.getBaseClass() == BaseClass::Soldier &&
                        changed->skills.getPromotion() == PromotionClass::Knight && changed->skillPoints == 3,
                    "inconsistent class data was silently changed by the skill window");
            press(SDL_SCANCODE_ESCAPE);
            require(ui.drainEvents().size() == 1, "inconsistent class data trapped the skill window");

            ui.clear();
            RosterUnit *scout = roster.findById(9910);
            scout->baseClass = BaseClass::Scout;
            scout->skills = SkillProgression(BaseClass::Scout, PromotionClass::None);
            int points = 6;
            for (const char *id : {"slash", "fireball", "valor", "sunder", "venom_strike", "thunder_jolt"})
                require(scout->skills.learnOrUpgrade(id, points), "could not prepare skill equip limit test");
            for (const char *id : {"slash", "fireball", "valor", "sunder", "venom_strike"})
                require(scout->skills.equip(id), "could not fill skill equip slots");
            ui.push<SkillProgressionWindow>(WindowId::PartySkills, *scout, roster);
            press(SDL_SCANCODE_TAB);
            for (int i = 0; i < 5; ++i)
                press(SDL_SCANCODE_DOWN);
            press(SDL_SCANCODE_RETURN);
            require(!scout->skills.isEquipped("thunder_jolt") &&
                        scout->skills.equippedActive().size() == 5,
                    "skill window allowed equipping past the active-slot limit");
        }
        StateMachine<Scene> machine;
        {
            BattleState tutorial(machine, App::getRenderer(),
                                 BattleRequest{.mapPath = "assets/maps/1v1_test.tmj", .tutorial = true}, {});
            tutorial.onEnter();
            auto opening = tutorial.makeDeploymentContext();
            require(opening.session.getCurrentUnit() != nullptr, "tutorial has no first actor");
            const Vec2f view = opening.camera.getViewportSize();
            const Vec2f mid{(static_cast<float>(opening.mapData.width) - 1.f) * 0.5f,
                            (static_cast<float>(opening.mapData.height) - 1.f) * 0.5f};
            Vec2f center = tileToIso(mid, opening.mapData.tileWidth, opening.mapData.tileHeight);
            center.y -= opening.camera.getMapBoundsTopExtra() * 0.5f;
            const float scale = opening.camera.getZoom() * opening.camera.getRenderScale();
            const Vec2f expected = center - view * (0.5f / scale);
            const Vec2f start = opening.camera.getOffset();
            require(std::abs(start.x - expected.x) < 0.01f &&
                        std::abs(start.y - expected.y) < 0.01f,
                    "tutorial did not open on map center");
            tutorial.update(0.6f);
            tutorial.update(0.4f);
            require(opening.camera.getOffset() != start,
                    "tutorial did not pan from map center to the first actor");
            tutorial.update(1.0f);
            const Vec2f settled = opening.camera.getOffset();
            tutorial.update(0.1f);
            tutorial.update(0.016f);
            require(opening.camera.getOffset() == settled,
                    "tutorial opening blinked when the controls tip appeared");
            tutorial.onExit();
        }
        BattleState state(machine, App::getRenderer(),
                          BattleRequest{.mapPath = "assets/maps/1v1_test.tmj"}, {});
        state.onEnter();
        auto ctx = state.makeAttackResolutionContext();
        auto menu = state.makeMenuContext();
        const auto healIt = ctx.skillDB.find("heal");
        const auto koIt = ctx.skillDB.find("debug_oneshot");
        require(healIt != ctx.skillDB.end() && koIt != ctx.skillDB.end(),
                "battle skill database was not initialized");
        ctx.session.init({UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{0, 0}, .team = 2},
                          UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{1, 0}, .team = 2},
                          UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{2, 0}, .team = 0}});
        Unit *actor = ctx.session.getUnitPtrs()[0];
        Unit *ally = ctx.session.getUnitPtrs()[1];
        Unit *player = ctx.session.getUnitPtrs()[2];
        require(ctx.session.getCurrentUnit() == actor, "enemy did not start first");
        ally->setCurrentHp(1);
        const int beforeMp = actor->getCurrentMp();
        ctx.pendingActor = actor;
        menu.attackResolution.pendingSkillId() = healIt->first;
        menu.attackResolution.prepare(actor, ally->getPosition(), ally, &healIt->second, false);
        menu.attackResolution.beginResolution(actor, &healIt->second, true);
        menu.attackResolution.processNextResult();
        require(ally->getCurrentHp() > 1, "enemy skill did not apply its healing");
        menu.attackResolution.processNextResult();
        require(actor->getCurrentMp() == beforeMp - healIt->second.mpCost &&
                    actor->getMajorAction() == MajorAction::Skill &&
                    ctx.pendingResolution == BattleState::PendingResolution::None &&
                    ctx.session.getCurrentUnit() == ally,
                "enemy skill did not charge and advance exactly once");

        ctx.session.init({UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{0, 0}, .team = 2},
                          UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{1, 0}, .team = 2},
                          UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{2, 0}, .team = 0}});
        actor = ctx.session.getUnitPtrs()[0];
        ally = ctx.session.getUnitPtrs()[1];
        SkillProgression learnedHeal(BaseClass::Mage, PromotionClass::None);
        int healPoints = 2;
        require(learnedHeal.learnOrUpgrade("heal", healPoints) &&
                    learnedHeal.learnOrUpgrade("heal", healPoints) && learnedHeal.equip("heal"),
                "could not prepare leveled heal");
        actor->importRosterProgression(healPoints, learnedHeal);
        ally->setCurrentHp(1);
        const HitContext leveledHeal = state.makeHitContext(actor, ally, &healIt->second);
        require(skill_effects::computeHealAmount(leveledHeal) == 17,
                "leveled heal preview did not use the learned power");
        ctx.pendingActor = actor;
        menu.attackResolution.pendingSkillId() = healIt->first;
        menu.attackResolution.prepare(actor, ally->getPosition(), ally, &healIt->second, false);
        menu.attackResolution.beginResolution(actor, &healIt->second, true);
        menu.attackResolution.processNextResult();
        menu.attackResolution.processNextResult();
        require(ally->getCurrentHp() == 18 && actor->getCurrentMp() == 5,
                "leveled heal resolution disagreed with its preview or MP cost");

        ctx.session.init({UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{0, 0}, .team = 2},
                          UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{2, 0}, .team = 2},
                          UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{3, 0}, .team = 0}});
        actor = ctx.session.getUnitPtrs()[0];
        ally = ctx.session.getUnitPtrs()[1];
        player = ctx.session.getUnitPtrs()[2];
        ally->setCurrentHp(1);
        player->setCurrentHp(1);
        SkillData areaHeal = healIt->second;
        areaHeal.area = 1;
        areaHeal.range = 4;
        ctx.pendingActor = actor;
        menu.attackResolution.pendingSkillId() = areaHeal.id;
        menu.attackResolution.prepare(actor, Vec2i{1, 0}, ally, &areaHeal, false);
        menu.attackResolution.beginResolution(actor, &areaHeal, true);
        for (int i = 0; i < 10 && ctx.pendingResolution != BattleState::PendingResolution::None; ++i)
            menu.attackResolution.processNextResult();
        require(ally->getCurrentHp() == 14 && player->getCurrentHp() == 1 &&
                    actor->getCurrentMp() == 5 && actor->getMajorAction() == MajorAction::Skill &&
                    ctx.pendingResolution == BattleState::PendingResolution::None &&
                    ctx.session.getCurrentUnit() == ally,
                "enemy area heal did not resolve safely, charge, and advance once");

        ctx.session.init({UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{0, 0}, .team = 2},
                          UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{1, 0}, .team = 0}});
        actor = ctx.session.getUnitPtrs()[0];
        player = ctx.session.getUnitPtrs()[1];
        actor->applyStatMod(StatKind::Magic, 100, 3);
        player->applyStatMod(StatKind::Evasion, -100, 3);
        const auto debuffIt = ctx.skillDB.find("sunder");
        require(debuffIt != ctx.skillDB.end(), "missing debuff skill");
        const int beforeHp = player->getCurrentHp();
        ctx.floatingText.clear();
        ctx.pendingActor = actor;
        menu.attackResolution.pendingSkillId() = debuffIt->first;
        menu.attackResolution.prepare(actor, player->getPosition(), player, &debuffIt->second, false);
        menu.attackResolution.beginResolution(actor, &debuffIt->second, true);
        menu.attackResolution.processNextResult();
        menu.attackResolution.processNextResult();
        require(player->getCurrentHp() == beforeHp && !player->isDead(),
                "pure debuff dealt damage");
        require(ctx.floatingText.getEntries().empty(), "debuff produced floating status text");
        menu.attackResolution.processNextResult();

        {
            auto &testSkills = const_cast<std::unordered_map<std::string, SkillData> &>(ctx.skillDB);
            SkillData &jolt = testSkills.at("thunder_jolt");
            const SkillData originalJolt = jolt;
            struct RestoreSkill
            {
                SkillData &skill;
                const SkillData original;
                ~RestoreSkill() { skill = original; }
            } restore{jolt, originalJolt};
            jolt.neverMiss = true;
            jolt.basePower = 10000;
            jolt.statuses = {{.type = StatusType::Stun, .turns = 2, .chance = 100}};
            ctx.session.init({UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{0, 0}, .team = 2},
                              UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{1, 0}, .team = 0}});
            actor = ctx.session.getUnitPtrs()[0];
            player = ctx.session.getUnitPtrs()[1];
            ctx.pendingActor = actor;
            menu.attackResolution.pendingSkillId() = jolt.id;
            menu.attackResolution.prepare(actor, player->getPosition(), player, &jolt, false);
            menu.attackResolution.beginResolution(actor, &jolt, true);
            for (int i = 0; i < 10 && ctx.pendingResolution != BattleState::PendingResolution::None; ++i)
                menu.attackResolution.processNextResult();
            require(player->isDead() && !player->hasStatus(StatusType::Stun),
                    "lethal damage applied a status rider to the defeated target");
        }

        ctx.session.init({UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{0, 0}, .team = 2},
                          UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{1, 0}, .team = 0}});
        actor = ctx.session.getUnitPtrs()[0];
        player = ctx.session.getUnitPtrs()[1];
        int deaths = 0;
        BattleDefinition events;
        events.events.push_back(BattleEvent{.trigger = BattleTriggerType::OnUnitDeath,
                                            .actions = {BattleEventAction{.type = BattleActionType::PlayAnimation,
                                                                          .text = "death"}}});
        ctx.eventSystem.initialize(events, BattleEventSystem::Callbacks{.playAnimation = [&deaths](const std::string &)
                                                                        { ++deaths; }});
        ctx.pendingActor = actor;
        menu.attackResolution.pendingSkillId() = koIt->first;
        menu.attackResolution.prepare(actor, player->getPosition(), player, &koIt->second, false);
        menu.attackResolution.beginResolution(actor, &koIt->second, true);
        menu.attackResolution.processNextResult();
        require(!player->isDead(), "KO landed before its visual beat");
        menu.attackResolution.processNextResult();
        require(player->isDead() && state.checkDefeat(), "enemy KO did not trigger battle defeat");
        menu.attackResolution.processNextResult();
        require(deaths == 1 && ctx.pendingResolution == BattleState::PendingResolution::None &&
                    ctx.session.getCurrentUnit() == actor,
                "enemy KO duplicated death or advanced after defeat");
        ctx.session.init({UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{0, 0}, .team = 2},
                          UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{1, 0}, .team = 0},
                          UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{2, 0}, .team = 0}});
        actor = ctx.session.getUnitPtrs()[0];
        player = ctx.session.getUnitPtrs()[1];
        Unit *secondVictim = ctx.session.getUnitPtrs()[2];
        SkillData areaKo = koIt->second;
        areaKo.area = 1;
        areaKo.neverMiss = true;
        deaths = 0;
        ctx.pendingActor = actor;
        menu.attackResolution.pendingSkillId() = areaKo.id;
        menu.attackResolution.prepare(actor, secondVictim->getPosition(), player, &areaKo, false);
        menu.attackResolution.beginResolution(actor, &areaKo, true);
        for (int i = 0; i < 30 && ctx.pendingResolution != BattleState::PendingResolution::None; ++i)
            menu.attackResolution.processNextResult();
        require(player->isDead() && secondVictim->isDead() && deaths == 2 &&
                    ctx.pendingResolution == BattleState::PendingResolution::None && state.checkDefeat(),
                "multi-target KO did not report each death exactly once");

        {
            namespace fs = std::filesystem;
            const fs::path skillFile = fs::temp_directory_path() /
                                       ("trpg-mixed-skill-" +
                                        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".json");
            struct RemoveSkillFixture
            {
                fs::path path;
                ~RemoveSkillFixture()
                {
                    std::error_code error;
                    fs::remove(path, error);
                }
            } cleanup{skillFile};
            auto &testSkills = const_cast<std::unordered_map<std::string, SkillData> &>(ctx.skillDB);
            const auto runMixed = [&](const char *recipient, int power, bool miss)
            {
                nlohmann::json definition = {{"id", "test_mixed"}, {"name", "Mixed"}, {"basePower", power}, {"range", 3}, {"neverMiss", !miss}, {"effectTypes", {"damage", "heal"}}, {"healRecipient", recipient}};
                {
                    std::ofstream output(skillFile);
                    output << definition;
                    require(output.good(), "could not write mixed skill fixture");
                }
                testSkills.insert_or_assign("test_mixed", SkillLoader::load(skillFile.string()));
                const SkillData &mixed = testSkills.at("test_mixed");
                ctx.session.init({UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{0, 0}, .team = 2},
                                  UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{1, 0}, .team = 0},
                                  UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{2, 0}, .team = 0}});
                Unit *caster = ctx.session.getUnitPtrs()[0];
                Unit *target = ctx.session.getUnitPtrs()[1];
                caster->setCurrentHp(1);
                target->setCurrentHp(10);
                target->applyStatMod(StatKind::Defense, 100, 3);
                if (miss)
                    target->applyStatMod(StatKind::Evasion, 1000, 3);
                ctx.pendingActor = caster;
                menu.attackResolution.pendingSkillId() = mixed.id;
                menu.attackResolution.prepare(caster, target->getPosition(), target, &mixed, false);
                menu.attackResolution.beginResolution(caster, &mixed, true);
                for (int i = 0; i < 10 && ctx.pendingResolution != BattleState::PendingResolution::None; ++i)
                    menu.attackResolution.processNextResult();
                return std::pair{caster->getCurrentHp(), target->getCurrentHp()};
            };
            require(runMixed("target", 0, false) == std::pair{1, 13}, "mixed skill did not heal its target after damage");
            require(runMixed("caster", 0, false) == std::pair{4, 10}, "mixed skill did not heal its caster after damage");
            require(runMixed("caster", 0, true) == std::pair{1, 10}, "mixed skill healed on a miss");
            require(runMixed("target", 10000, false).second == 0, "mixed skill revived its defeated target");
            const auto lethalCaster = runMixed("caster", 10000, false);
            require(lethalCaster.first > 1 && lethalCaster.second == 0, "lethal hit did not heal its caster");
            runMixed("caster", 0, false);
            SkillData &areaMixed = testSkills.at("test_mixed");
            areaMixed.area = 1;
            ctx.session.init({UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{0, 0}, .team = 2},
                              UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{1, 0}, .team = 0},
                              UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{2, 0}, .team = 0}});
            Unit *areaCaster = ctx.session.getUnitPtrs()[0];
            Unit *firstTarget = ctx.session.getUnitPtrs()[1];
            Unit *secondTarget = ctx.session.getUnitPtrs()[2];
            areaCaster->setCurrentHp(1);
            firstTarget->applyStatMod(StatKind::Defense, 100, 3);
            secondTarget->applyStatMod(StatKind::Defense, 100, 3);
            ctx.pendingActor = areaCaster;
            menu.attackResolution.pendingSkillId() = areaMixed.id;
            menu.attackResolution.prepare(areaCaster, secondTarget->getPosition(), secondTarget, &areaMixed, false);
            menu.attackResolution.beginResolution(areaCaster, &areaMixed, true);
            for (int i = 0; i < 20 && ctx.pendingResolution != BattleState::PendingResolution::None; ++i)
                menu.attackResolution.processNextResult();
            require(areaCaster->getCurrentHp() == 7, "area mixed skill did not heal once per hit");
            bool rejected = false;
            try
            {
                runMixed("invalid", 0, false);
            }
            catch (const std::exception &)
            {
                rejected = true;
            }
            require(rejected, "invalid healing recipient was accepted");
            testSkills.erase("test_mixed");
        }
        {
            auto &testSkills = const_cast<std::unordered_map<std::string, SkillData> &>(ctx.skillDB);
            SkillData sequence = ctx.skillDB.at("fireball");
            sequence.id = "test_sequence";
            sequence.area = 1;
            sequence.neverMiss = true;
            sequence.visualOnHit = {};
            sequence.statuses = {{.type = StatusType::Burn, .turns = 2, .damagePerTick = 1, .chance = 100}};
            testSkills.insert_or_assign(sequence.id, sequence);
            ctx.session.init({UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{0, 0}, .team = 2},
                              UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{1, 0}, .team = 0},
                              UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{2, 0}, .team = 0}});
            actor = ctx.session.getUnitPtrs()[0];
            Unit *first = ctx.session.getUnitPtrs()[1];
            Unit *second = ctx.session.getUnitPtrs()[2];
            ctx.pendingActor = actor;
            ctx.floatingText.clear();
            menu.attackResolution.pendingSkillId() = sequence.id;
            menu.attackResolution.prepare(actor, second->getPosition(), second, &sequence, false);
            CombatResult rolled{};
            rolled.hit = true;
            rolled.damage = 1;
            menu.attackResolution.beginResolution(actor, &sequence, true, &rolled);
            require(menu.attackResolution.currentHitTarget() == first,
                    "sequence did not start with the closest target");
            menu.attackResolution.processNextResult();
            require(ctx.floatingText.getEntries().empty(), "damage text preceded target animation");
            menu.attackResolution.processNextResult();
            require(ctx.floatingText.getEntries().size() == 1 &&
                        first->hasStatus(StatusType::Burn) &&
                        ctx.floatingText.getEntries().front().ttl < 1.f &&
                        menu.attackResolution.hasPendingAdvance() &&
                        menu.attackResolution.currentHitTarget() == first,
                    "target text was not paced before advancing");
            menu.attackResolution.advanceFocus();
            require(menu.attackResolution.currentHitTarget() == second,
                    "sequence did not follow the selected target order");
            menu.attackResolution.cancel();
            sequence.effectPerTarget = false;
            testSkills.insert_or_assign(sequence.id, sequence);
            ctx.floatingText.clear();
            menu.attackResolution.pendingSkillId() = sequence.id;
            menu.attackResolution.prepare(actor, second->getPosition(), second, &sequence, false);
            menu.attackResolution.beginResolution(actor, &sequence, true, &rolled);
            require(menu.attackResolution.areaEffectActive() && ctx.floatingText.getEntries().empty(),
                    "single area animation did not precede target outcomes");
            menu.attackResolution.finishAreaEffect();
            menu.attackResolution.processNextResult();
            require(ctx.floatingText.getEntries().size() == 1 &&
                        menu.attackResolution.hasPendingAdvance(),
                    "single area animation did not lead to individual target text");
            menu.attackResolution.cancel();
            testSkills.erase(sequence.id);
        }
        {
            const UnitSpawn actorSpawn{.unitFilePath = "assets/units/soldier.json",
                                       .startPos = Vec2i{0, 0},
                                       .team = 2};
            const UnitSpawn targetSpawn{.unitFilePath = "assets/units/soldier.json",
                                        .startPos = Vec2i{1, 0},
                                        .team = 0};
            ctx.session.init({actorSpawn, targetSpawn});
            actor = ctx.session.getUnitPtrs()[0];
            player = ctx.session.getUnitPtrs()[1];
            ctx.pendingActor = actor;
            menu.attackResolution.pendingSkillId() = koIt->first;
            menu.attackResolution.prepare(actor, player->getPosition(), player, &koIt->second, false);
            menu.attackResolution.beginResolution(actor, &koIt->second, true);
            const auto originalCenter = menu.attackResolution.currentHitCenter();
            const auto generation = ctx.session.unitGeneration(player);
            const Vec2i lastTile{2, 0};
            player->setPosition(lastTile);
            player->kill();
            ctx.session.replaceUnit(player, targetSpawn);
            require(ctx.session.unitGeneration(player) != generation,
                    "replaced unit retained the previous identity");
            require(ctx.session.retiredUnitPosition(generation) == lastTile,
                    "replacement lost the original unit's last position");
            menu.attackResolution.refreshTargetPositions();
            require(menu.attackResolution.currentHitTarget() == nullptr &&
                        menu.attackResolution.currentHitCenter() != originalCenter,
                    "replaced target did not retain its last animation focus");
            const int replacementHp = player->getCurrentHp();
            for (int i = 0; i < 5 && ctx.pendingResolution != BattleState::PendingResolution::None; ++i)
                menu.attackResolution.processNextResult();
            require(player->getCurrentHp() == replacementHp,
                    "pending attack affected a replacement unit");
        }
        state.onExit();

        namespace fs = std::filesystem;
        const fs::path unitFile = fs::temp_directory_path() /
                                  ("trpg-enemy-basic-" +
                                   std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".json");
        struct RemoveFixture
        {
            fs::path path;
            ~RemoveFixture()
            {
                std::error_code error;
                fs::remove(path, error);
            }
        } cleanup{unitFile};
        {
            std::ifstream input("assets/units/soldier.json");
            require(input.good(), "could not read enemy fixture template");
            nlohmann::json unit = nlohmann::json::parse(input);
            unit["skills"] = nlohmann::json::array({"thunder_jolt"});
            std::ofstream output(unitFile);
            output << unit;
            require(output.good(), "could not write enemy fixture template");
        }

        BattleState live(machine, App::getRenderer(),
                         BattleRequest{.mapPath = "assets/maps/1v1_test.tmj"}, {});
        live.onEnter();
        auto liveCtx = live.makeAttackResolutionContext();
        auto deployment = live.makeDeploymentContext();
        auto liveMenu = live.makeMenuContext();
        liveCtx.session.init({UnitSpawn{.unitFilePath = unitFile.string(), .startPos = Vec2i{0, 0}, .team = 2},
                              UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{1, 0}, .team = 0}});
        actor = liveCtx.session.getUnitPtrs()[0];
        player = liveCtx.session.getUnitPtrs()[1];
        const int beforeEnemyMp = actor->getCurrentMp();
        PartyContext::instance().markBattleControlsTutorialShown();
        live.update(1.f);
        liveMenu.uiManager.popById(WindowId::BattleDialog);
        liveMenu.uiManager.popById(WindowId::BattleDeploymentConfirm);
        deployment.flowPhase = BattleState::BattleFlowPhase::Combat;
        live.update(0.f);
        live.update(2.f);
        live.update(0.f);

        liveCtx.pendingActor = actor;
        liveCtx.pendingResolution = BattleState::PendingResolution::EnemyAction;
        liveCtx.turnState = BattleState::TurnState::WaitingForAnimation;
        liveCtx.turnTimer = 0.f;
        live.update(0.1f);
        require(liveCtx.pendingResolution == BattleState::PendingResolution::PlayerConfirmedAttack &&
                    actor->getPosition() == Vec2i{0, 0} &&
                    !actor->hasMoved() && actor->getCurrentMp() == beforeEnemyMp &&
                    liveMenu.attackResolution.pendingSkillId() == kBasicAttackSkillId,
                "live enemy did not use a stationary basic attack despite having an equipped skill");
        for (int i = 0; i < 100 && liveCtx.pendingResolution != BattleState::PendingResolution::None; ++i)
            live.update(0.1f);
        require(liveCtx.pendingResolution == BattleState::PendingResolution::None &&
                    actor->getMajorAction() == MajorAction::Attack &&
                    liveCtx.session.getCurrentUnit() == player,
                "live enemy basic attack did not resolve and advance exactly once");
        live.onExit();

        PartyContext &party = PartyContext::instance();
        party.resetForNewGame();
        party.setGold(100);
        party.inventory() = Inventory();
        const int rosterId = party.roster().units().front().instanceId;
        RosterUnit *roster = party.roster().findById(rosterId);
        require(roster != nullptr, "missing roster unit for battle rewards");
        roster->level = 1;
        roster->exp = 20;
        roster->skillPoints = 0;
        BattleState victory(machine, App::getRenderer(),
                            BattleRequest{.mapPath = "assets/maps/test_map.tmj"}, {});
        victory.onEnter();
        auto victoryCtx = victory.makeAttackResolutionContext();
        victoryCtx.session.init({UnitSpawn{.unitFilePath = roster->templatePath, .startPos = Vec2i{0, 0}, .team = 0, .rosterInstanceId = rosterId},
                                 UnitSpawn{.unitFilePath = "assets/units/soldier.json",
                                           .startPos = Vec2i{1, 0},
                                           .team = 2}});
        victory.update(1.f);
        BattleDefinition victoryEvents;
        victoryEvents.events.push_back(BattleEvent{
            .trigger = BattleTriggerType::OnVictory,
            .actions = {BattleEventAction{.type = BattleActionType::PlayAnimation, .text = "observe"}}});
        bool eventBeforeRewards = false;
        victoryCtx.eventSystem.initialize(victoryEvents, BattleEventSystem::Callbacks{.playAnimation = [&](const std::string &)
                                                                                      {
                                                                                          eventBeforeRewards = party.gold() == 100 && roster->level == 1 && roster->exp == 20;
                                                                                      }});
        victoryCtx.session.applyKo(*victoryCtx.session.getUnitPtrs()[1]);
        victory.evaluateBattleResult();
        victory.updatePendingBattleEnd();
        victory.updatePendingBattleEnd();
        const Gear *ring = party.gearCatalog().findByKey("starter_ring");
        const Gear *boots = party.gearCatalog().findByKey("starter_boots");
        require(eventBeforeRewards, "victory event was emitted after rewards were finalized");
        require(ring && boots, "battle reward gear was missing from the catalog");
        const auto &pendingLoot = party.questLog().pendingRewards();
        require(pendingLoot.size() == 2, "battle victory queued the wrong number of loot items");
        require(pendingLoot[0] == "starter_boots" && pendingLoot[1] == "starter_ring",
                "battle victory queued loot in the wrong order");
        require(party.inventory().quantity(ring->id) == 0 &&
                    party.inventory().quantity(boots->id) == 0,
                "battle loot was added to inventory before being claimed");
        require(party.gold() == 400, "battle victory did not award gold exactly once");
        require(roster->level == 3 && roster->exp == 10 && roster->skillPoints == 2,
                "battle victory did not award XP and level exactly once");
        require(party.claimPendingLoot(0) && party.claimPendingLoot(0) &&
                    party.questLog().pendingRewards().empty() &&
                    party.inventory().quantity(ring->id) == 1 &&
                    party.inventory().quantity(boots->id) == 1,
                "battle loot was not individually claimable");
        victory.onExit();

        const int goldBeforeMissing = party.gold();
        const Inventory inventoryBeforeMissing = party.inventory();
        const auto questsBeforeMissing = party.questLog().toJson();
        BattleState missingRosterVictory(machine, App::getRenderer(),
                                         BattleRequest{.mapPath = "assets/maps/1v1_test.tmj"}, {});
        missingRosterVictory.onEnter();
        auto missingCtx = missingRosterVictory.makeAttackResolutionContext();
        constexpr int missingRosterId = 99999;
        missingCtx.session.init({UnitSpawn{.unitFilePath = roster->templatePath, .startPos = Vec2i{0, 0}, .team = 0, .rosterInstanceId = missingRosterId},
                                 UnitSpawn{.unitFilePath = "assets/units/soldier.json",
                                           .startPos = Vec2i{1, 0},
                                           .team = 2}});
        missingRosterVictory.update(1.f);
        missingCtx.session.applyKo(*missingCtx.session.getUnitPtrs()[1]);
        missingRosterVictory.evaluateBattleResult();
        missingRosterVictory.updatePendingBattleEnd();
        require(std::any_of(party.questLog().pendingXp().begin(), party.questLog().pendingXp().end(),
                            [](const QuestLog::PendingXp &xp)
                            { return xp.rosterId == missingRosterId; }),
                "battle experience for a missing roster member was lost");
        missingRosterVictory.onExit();
        party.setGold(goldBeforeMissing);
        party.inventory() = inventoryBeforeMissing;
        require(party.questLog().fromJson(questsBeforeMissing), "could not restore reward fixture state");

        const fs::path directory = fs::temp_directory_path() /
                                   ("trpg-battle-reward-" +
                                    std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        require(fs::create_directory(directory), "could not create isolated battle reward directory");
        struct SaveFixture
        {
            fs::path directory;
            fs::path original = fs::current_path();
            ~SaveFixture()
            {
                std::error_code error;
                fs::current_path(original, error);
                fs::remove(directory / "user.dat", error);
                fs::remove(directory, error);
            }
        } saveFixture{directory};
        fs::current_path(directory);
        SaveManager &saves = SaveManager::instance();
        saves.loadIndex();
        require(saves.saveCampaign(party.roster(), party.party(), party.inventory(), 4, party.gold(),
                                   true, true, party.questLog().toJson()),
                "could not save battle rewards");
        CampaignSave saved;
        require(saves.loadLatestCampaign(saved), "could not load battle rewards");
        party.resetForNewGame();
        require(party.applyCampaign(saved), "could not restore battle rewards");
        roster = party.roster().findById(rosterId);
        require(roster && party.gold() == 400 && party.inventory().quantity(ring->id) == 1 &&
                    party.inventory().quantity(boots->id) == 1 &&
                    roster->level == 3 && roster->exp == 10 && roster->skillPoints == 2,
                "saved battle rewards did not survive campaign reload");
        party.setGold(std::numeric_limits<int>::max() - 100);
        roster->level = 39;
        roster->exp = 3890;
        roster->skillPoints = 0;
        fs::current_path(saveFixture.original);
        BattleState overflowVictory(machine, App::getRenderer(),
                                    BattleRequest{.mapPath = "assets/maps/test_map.tmj"}, {});
        overflowVictory.onEnter();
        auto overflowCtx = overflowVictory.makeAttackResolutionContext();
        overflowCtx.session.init({UnitSpawn{.unitFilePath = roster->templatePath, .startPos = Vec2i{0, 0}, .team = 0, .rosterInstanceId = rosterId},
                                  UnitSpawn{.unitFilePath = "assets/units/soldier.json",
                                            .startPos = Vec2i{1, 0},
                                            .team = 2}});
        overflowVictory.update(1.f);
        overflowCtx.session.applyKo(*overflowCtx.session.getUnitPtrs()[1]);
        overflowVictory.evaluateBattleResult();
        overflowVictory.updatePendingBattleEnd();
        overflowVictory.updatePendingBattleEnd();
        require(party.gold() == std::numeric_limits<int>::max() - 100 &&
                    party.questLog().pendingGold() == std::vector<int>{300},
                "overflowing battle gold was lost or awarded more than once");
        require(roster->level == 40 && roster->exp == 280 && roster->skillPoints == 1,
                "battle victory discarded experience after reaching the level cap");
        overflowVictory.onExit();
        fs::current_path(directory);
        require(saves.saveCampaign(party.roster(), party.party(), party.inventory(), 4, party.gold(),
                                   true, true, party.questLog().toJson()) &&
                    saves.loadLatestCampaign(saved),
                "could not save and reload pending battle gold");
        party.resetForNewGame();
        require(party.applyCampaign(saved) && party.questLog().pendingGold() == std::vector<int>{300},
                "pending battle gold did not survive disk reload");
        roster = party.roster().findById(rosterId);
        require(roster && roster->level == 40 && roster->exp == 280 && roster->skillPoints == 1,
                "level-cap experience did not survive disk reload");
        party.setGold(std::numeric_limits<int>::max() - 300);
        require(party.claimPendingRewards() == 1 && party.gold() == std::numeric_limits<int>::max() &&
                    party.claimPendingRewards() == 0,
                "pending battle gold was not claimed exactly once");
        roster->level = 1;
        roster->exp = 80;
        roster->skillPoints = std::numeric_limits<int>::max();
        fs::current_path(saveFixture.original);
        BattleState xpVictory(machine, App::getRenderer(),
                              BattleRequest{.mapPath = "assets/maps/test_map.tmj"}, {});
        xpVictory.onEnter();
        auto xpCtx = xpVictory.makeAttackResolutionContext();
        xpCtx.session.init({UnitSpawn{.unitFilePath = roster->templatePath, .startPos = Vec2i{0, 0}, .team = 0, .rosterInstanceId = rosterId},
                            UnitSpawn{.unitFilePath = "assets/units/soldier.json",
                                      .startPos = Vec2i{1, 0},
                                      .team = 2}});
        xpVictory.update(1.f);
        xpCtx.session.applyKo(*xpCtx.session.getUnitPtrs()[1]);
        xpVictory.evaluateBattleResult();
        xpVictory.updatePendingBattleEnd();
        require(roster->level == 1 && roster->exp == 80 &&
                    roster->skillPoints == std::numeric_limits<int>::max() &&
                    !party.questLog().pendingXp().empty(),
                "battle XP overflow changed progression or lost the reward");
        xpVictory.onExit();
        fs::current_path(directory);
        require(saves.saveCampaign(party.roster(), party.party(), party.inventory(), 4, party.gold(),
                                   true, true, party.questLog().toJson()) &&
                    saves.loadLatestCampaign(saved),
                "could not save pending battle experience");
        party.resetForNewGame();
        require(party.applyCampaign(saved), "could not reload pending battle experience");
        roster = party.roster().findById(rosterId);
        require(roster && roster->level == 1 && roster->exp == 80 &&
                    roster->skillPoints == std::numeric_limits<int>::max() &&
                    !party.questLog().pendingXp().empty(),
                "battle experience did not survive disk reload");
        roster->skillPoints = 0;
        require(party.claimPendingRewards() == 2 && roster->level == 3 && roster->exp == 70 &&
                    roster->skillPoints == 2 && party.claimPendingRewards() == 0,
                "saved battle experience was not claimed exactly once");
        require(roster->skills.learnOrUpgrade("heal", roster->skillPoints) &&
                    roster->skills.learnOrUpgrade("heal", roster->skillPoints) &&
                    roster->skills.equip("heal"),
                "could not prepare saved combat loadout");
        const int allyRosterId = party.roster().units().at(1).instanceId;
        RosterUnit *savedAlly = party.roster().findById(allyRosterId);
        require(savedAlly != nullptr, "missing ally for saved combat loadout");
        savedAlly->level = 10;
        require(saves.saveCampaign(party.roster(), party.party(), party.inventory(), 4, party.gold(),
                                   true, true, party.questLog().toJson()) &&
                    saves.loadLatestCampaign(saved),
                "could not save combat loadout");
        party.resetForNewGame();
        require(party.applyCampaign(saved), "could not reload combat loadout");
        roster = party.roster().findById(rosterId);
        savedAlly = party.roster().findById(allyRosterId);
        require(roster && savedAlly && roster->skills.levelOf("heal") == 2 &&
                    roster->skills.isEquipped("heal"),
                "saved combat loadout did not survive reload");
        fs::current_path(saveFixture.original);
        BattleState loadoutBattle(machine, App::getRenderer(),
                                  BattleRequest{.mapPath = "assets/maps/1v1_test.tmj"}, {});
        loadoutBattle.onEnter();
        auto loadoutCtx = loadoutBattle.makeAttackResolutionContext();
        auto loadoutMenu = loadoutBattle.makeMenuContext();
        loadoutCtx.session.init({UnitSpawn{.unitFilePath = roster->templatePath, .startPos = Vec2i{0, 0}, .team = 0, .rosterInstanceId = rosterId},
                                 UnitSpawn{.unitFilePath = savedAlly->templatePath, .startPos = Vec2i{1, 0}, .team = 0, .rosterInstanceId = allyRosterId},
                                 UnitSpawn{.unitFilePath = "assets/units/soldier.json",
                                           .startPos = Vec2i{2, 0},
                                           .team = 2}});
        Unit *savedCaster = loadoutCtx.session.getUnitPtrs()[0];
        Unit *savedTarget = loadoutCtx.session.getUnitPtrs()[1];
        const auto savedHeal = loadoutCtx.skillDB.find("heal");
        require(savedHeal != loadoutCtx.skillDB.end() &&
                    std::count(savedCaster->getSkillIds().begin(), savedCaster->getSkillIds().end(), "heal") == 1,
                "reloaded equipped heal was not available in battle");
        const HitContext savedPreview = loadoutBattle.makeHitContext(savedCaster, savedTarget, &savedHeal->second);
        require(savedPreview.basePower == 14 && savedTarget->getMaxHp() > 15 + savedCaster->getMagic(),
                "reloaded skill level did not reach an uncapped battle preview");
        savedTarget->setCurrentHp(1);
        const int savedMp = savedCaster->getCurrentMp();
        loadoutCtx.pendingActor = savedCaster;
        loadoutMenu.attackResolution.pendingSkillId() = savedHeal->first;
        loadoutMenu.attackResolution.prepare(savedCaster, savedTarget->getPosition(), savedTarget,
                                             &savedHeal->second, false);
        loadoutMenu.attackResolution.beginResolution(savedCaster, &savedHeal->second, true);
        loadoutMenu.attackResolution.processNextResult();
        loadoutMenu.attackResolution.processNextResult();
        require(savedTarget->getCurrentHp() == 15 + savedCaster->getMagic() &&
                    savedCaster->getCurrentMp() == savedMp - 3,
                "saved skill level or MP cost was not applied in battle resolution");
        loadoutBattle.onExit();
    }

    void testLegacySaveLoading()
    {
        namespace fs = std::filesystem;
        const auto directory = fs::temp_directory_path() /
                               ("trpg-legacy-save-" +
                                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        require(fs::create_directory(directory), "could not create isolated legacy save directory");
        struct SaveFixture
        {
            fs::path directory;
            fs::path original = fs::current_path();
            ~SaveFixture()
            {
                std::error_code error;
                fs::current_path(original, error);
                fs::remove(directory / "user.dat", error);
                fs::remove(directory, error);
            }
        } saveFixture{directory};
        const auto legacyQueue = nlohmann::json::parse(R"({
            "v":1,
            "entries":[
                {"slot":0,"kind":0,"label":"legacy campaign","ts":1,"data":{
                    "formatVersion":1,"kind":0,"worldNodeId":4,
                    "roster":[{"instanceId":7,"templatePath":"assets/units/aria.json",
                               "customName":"Aria","recruited":true,"level":3,"exp":25,
                               "equippedGear":{"slots":[null],"accessories":[null]}}],
                    "party":[7],"inventory":{"capacity":20,"stacks":[]}}},
                {"slot":1,"kind":1,"label":"legacy battle","ts":1,"data":{
                    "formatVersion":1,"kind":1,"worldNodeId":4,
                    "roster":[{"instanceId":7,"templatePath":"assets/units/aria.json",
                               "customName":"Aria","recruited":true,"level":3,"exp":25,
                               "equippedGearSlots":[null],"equippedGearAccessories":[null]}],
                    "party":[7],"inventory":{"capacity":20,"stacks":[]},
                    "battle":{"legacyFixture":true}}}
            ]
        })");
        const auto legacyBytes = obfuscate(legacyQueue.dump());
        require(writeWholeFile(directory / "user.dat", std::string(legacyBytes.begin(), legacyBytes.end())),
                "could not write isolated legacy save");
        fs::current_path(directory);
        SaveManager &saves = SaveManager::instance();
        saves.loadIndex();
        fs::current_path(saveFixture.original);
        PartyContext &party = PartyContext::instance();
        party.ensureInitialized();
        CampaignSave legacyCampaign;
        require(saves.loadCampaign(0, legacyCampaign) && party.applyCampaign(legacyCampaign),
                "historical campaign save could not be loaded");
        const RosterUnit *legacyUnit = party.roster().findById(7);
        require(legacyUnit && legacyUnit->baseClass == BaseClass::Mage &&
                    legacyUnit->level == 3 && legacyUnit->exp == 25 &&
                    legacyUnit->skillPoints == 0 && party.party().memberIds() == std::vector<int>{7} &&
                    party.gold() == 0 && legacyCampaign.controlsTutorialShown &&
                    legacyCampaign.battleControlsTutorialShown,
                "historical campaign state or progression defaults changed on load");
        CampaignSave legacyBattle;
        nlohmann::json legacyBattlePayload;
        require(saves.loadBattle(1, legacyBattle, legacyBattlePayload) &&
                    legacyBattle.partyMemberIds == std::vector<int>{7} &&
                    legacyBattle.roster.size() == 1 && legacyBattle.roster[0].baseClass == BaseClass::Mage &&
                    legacyBattle.roster[0].level == 3 && legacyBattle.roster[0].exp == 25 &&
                    legacyBattlePayload.value("legacyFixture", false),
                "historical battle save could not be loaded");
    }

    void testBattleSaveIsConsumedBeforeResume()
    {
        namespace fs = std::filesystem;
        const auto original = fs::current_path();
        const auto directory = fs::temp_directory_path() /
                               ("trpg-battle-save-" +
                                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        require(fs::create_directory(directory), "could not create isolated battle save directory");
        struct SaveFixture
        {
            fs::path directory;
            fs::path original;
            ~SaveFixture()
            {
                std::error_code error;
                fs::current_path(original, error);
                fs::remove(directory / "user.dat", error);
                fs::remove(directory, error);
            }
        } saveFixture{directory, original};
        fs::current_path(directory);

        SaveManager &saves = SaveManager::instance();
        saves.loadIndex();
        CampaignSave campaign;
        campaign.worldNodeId = 4;
        const nlohmann::json battlePayload = {
            {"schemaVersion", 1},
            {"mapPath", "assets/maps/1v1_test.tmj"},
            {"turnsElapsed", 3}};
        require(saves.saveBattle(campaign, battlePayload), "could not create battle save");
        const int slot = saves.battleSaveSlot();
        require(slot >= 0, "battle save was not indexed");

        CampaignSave loadedCampaign;
        nlohmann::json loadedBattle;
        require(saves.takeBattleSave(slot, loadedCampaign, loadedBattle),
                "battle save could not be consumed for resume");
        require(loadedCampaign.worldNodeId == campaign.worldNodeId &&
                    loadedBattle == battlePayload && saves.battleSaveSlot() == -1,
                "battle save was exposed without being durably consumed");
        require(!saves.takeBattleSave(slot, loadedCampaign, loadedBattle),
                "consumed battle save could be loaded again");
    }

    void testBattleSessionSnapshotRoundTrip()
    {
        BattleSession original;
        original.init({UnitSpawn{.unitFilePath = "assets/units/aria.json", .startPos = Vec2i{0, 0}, .team = 0, .isCritical = true},
                       UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{2, 0}, .team = 2, .isBoss = true}});
        Unit *player = original.getUnitPtrs().front();
        player->setPosition(Vec2i{1, 1});
        player->setFacing(IsoDirection::NorthEast);
        player->setCurrentHp(17);
        player->setCurrentMp(3);
        player->spendMovePoints(2);
        player->setMajorAction(MajorAction::Attack);
        player->applyStatus(StatusType::Poison, 3, 4);
        player->applyStatMod(StatKind::Attack, -2, 2);

        BattleSession::Snapshot saved = original.snapshot();
        BattleSession timelineSource;
        timelineSource.init({UnitSpawn{.unitFilePath = "assets/units/aria.json", .startPos = Vec2i{0, 0}, .team = 0},
                             UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{2, 0}, .team = 2},
                             UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{3, 0}, .team = 2}});
        const BattleSession::Snapshot timelineSnapshot = timelineSource.snapshot();
        TurnQueue validatedQueue;
        std::vector<Unit *> unitPointers = timelineSource.getUnitPtrs();
        require(validatedQueue.restore(unitPointers, timelineSnapshot.timeline),
                "valid turn queue snapshot could not be restored");
        const Unit *previousCurrentUnit = validatedQueue.getCurrentUnit();
        std::vector<TurnQueue::SnapshotEntry> unsortedTimeline = timelineSnapshot.timeline;
        require(unsortedTimeline.size() == 3, "battle queue snapshot did not include every unit");
        unsortedTimeline[0].timeUntilTurn = 0.f;
        unsortedTimeline[1].timeUntilTurn = 2.f;
        unsortedTimeline[2].timeUntilTurn = 1.f;
        require(!validatedQueue.restore(unitPointers, unsortedTimeline) &&
                    validatedQueue.getCurrentUnit() == previousCurrentUnit,
                "unsorted turn queue snapshot changed the active queue");
        std::vector<TurnQueue::SnapshotEntry> nonzeroTimeline = timelineSnapshot.timeline;
        for (auto &entry : nonzeroTimeline)
            entry.timeUntilTurn += 1.f;
        require(!validatedQueue.restore(unitPointers, nonzeroTimeline),
                "unnormalized turn queue snapshot was accepted");

        BattleSession resumed;
        require(resumed.restore(saved), "battle session snapshot could not be restored");

        const Unit *restored = resumed.getUnitPtrs().front();
        require(resumed.getCurrentUnit() == restored &&
                    restored->getPosition() == Vec2i{1, 1} &&
                    restored->getFacing() == IsoDirection::NorthEast &&
                    restored->getCurrentHp() == 17 && restored->getCurrentMp() == 3 &&
                    restored->getMoveRangeLeft() == player->getMoveRangeLeft() &&
                    restored->getMajorAction() == MajorAction::Attack &&
                    restored->hasStatus(StatusType::Poison) &&
                    restored->statusTurns(StatusType::Poison) == 3 &&
                    restored->activeStatMod(StatKind::Attack) == -2 &&
                    resumed.getPreview().front().unit == restored,
                "battle session snapshot lost player turn state");

        resumed.getUnitPtrs()[1]->kill();
        resumed.checkResult();
        require(resumed.getResult() == BattleResult::Victory,
                "battle session snapshot lost boss victory metadata");

        BattleSession resumedDefeat;
        require(resumedDefeat.restore(saved), "battle session snapshot could not be restored for defeat check");
        resumedDefeat.getUnitPtrs()[0]->kill();
        resumedDefeat.checkResult();
        require(resumedDefeat.getResult() == BattleResult::Defeat,
                "battle session snapshot lost critical-unit defeat metadata");
    }

    void testBattleEventSnapshotPreservesProgress()
    {
        BattleDefinition battle;
        battle.events = {
            BattleEvent{.trigger = BattleTriggerType::OnTurnStart, .once = true, .actions = {BattleEventAction{.type = BattleActionType::GiveReward, .value = 1}}},
            BattleEvent{.trigger = BattleTriggerType::OnTurnEnd, .minTurn = 3, .actions = {BattleEventAction{.type = BattleActionType::GiveReward, .value = 10}}}};
        int rewards = 0;
        const auto callbacks =
            BattleEventSystem::Callbacks{.giveRewardXp = [&rewards](int xp)
                                         { rewards += xp; }};
        BattleEventSystem original;
        original.initialize(battle, callbacks);
        original.setTurn(3);
        original.emit(BattleTriggerType::OnTurnStart);
        original.emit(BattleTriggerType::OnTurnEnd);

        BattleEventSystem resumed;
        resumed.initialize(battle, callbacks);
        require(resumed.restore(original.snapshot()), "battle event snapshot could not be restored");
        resumed.emit(BattleTriggerType::OnTurnStart);
        require(rewards == 11, "battle event snapshot repeated or lost a fired event");
    }

    void testBattleMapSnapshotRoundTrip()
    {
        TileMapData mapData;
        mapData.width = 2;
        mapData.height = 1;
        mapData.layers.emplace_back();
        BattleMap original;
        require(original.buildFrom(mapData), "snapshot map failed to build");
        original.at(1, 0).height = 4;
        original.at(1, 0).classFlags = 9u;
        original.at(1, 0).impassable = true;

        BattleMap resumed;
        require(resumed.buildFrom(mapData), "resume map failed to build");
        require(resumed.restore(original.snapshot()), "battle map snapshot could not be restored");
        require(resumed.at(1, 0).height == 4 && resumed.at(1, 0).classFlags == 9u &&
                    resumed.at(1, 0).impassable,
                "battle map snapshot lost runtime tile state");
    }

    void testCombatRandomStateRoundTrip()
    {
        const std::string saved = CombatSystem::randomState();
        const bool first = CombatSystem::chanceRoll(50);
        require(CombatSystem::restoreRandomState(saved), "combat RNG state could not be restored");
        require(CombatSystem::chanceRoll(50) == first, "combat RNG resumed from a different state");
    }

    void testBattleSaveSnapshotCodecRoundTrip()
    {
        BattleSession session;
        session.init({UnitSpawn{.unitFilePath = "assets/units/aria.json", .startPos = Vec2i{0, 0}, .team = 0, .isCritical = true},
                      UnitSpawn{.unitFilePath = "assets/units/soldier.json", .startPos = Vec2i{1, 0}, .team = 2, .isBoss = true}});
        Unit *savedUnit = session.getUnitPtrs().front();
        savedUnit->setCurrentHp(21);
        const int expectedHp = savedUnit->getCurrentHp();

        TileMapData mapData;
        mapData.width = 2;
        mapData.height = 1;
        mapData.layers.emplace_back();
        BattleMap map;
        require(map.buildFrom(mapData), "snapshot codec map failed to build");
        map.at(1, 0).impassable = true;

        BattleDefinition definition;
        definition.events = {
            BattleEvent{.trigger = BattleTriggerType::OnTurnStart, .once = true}};
        BattleEventSystem events;
        events.initialize(definition, {});
        events.setTurn(2);
        events.emit(BattleTriggerType::OnTurnStart);

        BattleSnapshot original;
        original.mapPath = "assets/maps/1v1_test.tmj";
        original.returnWorldNodeId = 7;
        original.session = session.snapshot();
        original.map = map.snapshot();
        original.events = events.snapshot();
        original.randomState = CombatSystem::randomState();
        original.cursorPosition = Vec2i{1, 0};
        original.cameraOffset = Vec2f{12.5f, 20.0f};
        original.worldZoom = 1.25f;

        const nlohmann::json encoded = BattleSaveCodec::encode(original);
        BattleSnapshot restored;
        require(BattleSaveCodec::decode(encoded, restored),
                "battle save snapshot JSON could not be decoded");
        BattleSession resumed;
        require(resumed.restore(restored.session), "decoded battle session could not be restored");
        BattleMap resumedMap;
        require(resumedMap.buildFrom(mapData) && resumedMap.restore(restored.map),
                "decoded battle map could not be restored");
        BattleEventSystem resumedEvents;
        resumedEvents.initialize(definition, {});
        require(resumedEvents.restore(restored.events),
                "decoded battle events could not be restored");
        require(restored.mapPath == original.mapPath &&
                    restored.returnWorldNodeId == original.returnWorldNodeId,
                "battle save codec lost request metadata");
        require(resumed.getUnitPtrs().front()->getCurrentHp() == expectedHp,
                "battle save codec lost unit resources");
        require(resumedMap.at(1, 0).impassable,
                "battle save codec lost map state");
        require(restored.events.turn == 2 &&
                    restored.cursorPosition == Vec2i{1, 0} &&
                    std::abs(restored.cameraOffset.x - 12.5f) < 0.001f &&
                    std::abs(restored.worldZoom - 1.25f) < 0.001f,
                "battle save codec lost event or presentation state");

        nlohmann::json invalid = encoded;
        invalid["session"]["units"][0]["majorAction"] = 99;
        require(!BattleSaveCodec::decode(invalid, restored),
                "battle save codec accepted an invalid unit action");
    }

    void testBattleInspectionShowsLiveState()
    {
        require(SDL_Init(SDL_INIT_EVENTS), "SDL initialization failed");
        require(TTF_Init(), "font initialization failed");
        {
            std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface(
                SDL_CreateSurface(1280, 720, SDL_PIXELFORMAT_RGBA32), SDL_DestroySurface);
            require(surface != nullptr, "inspection test surface creation failed");
            std::unique_ptr<SDL_Renderer, decltype(&SDL_DestroyRenderer)> backend(
                SDL_CreateSoftwareRenderer(surface.get()), SDL_DestroyRenderer);
            require(backend != nullptr, "inspection test renderer creation failed");
            Renderer renderer(backend.get());
            renderer.setLogicalPresentation(1280, 720, Renderer::PresentationMode::Letterbox);
            std::unique_ptr<Font> font(renderer.loadFont("assets/fonts/PixeloidSans.ttf", 20.f));
            require(font != nullptr, "inspection test font failed to load");

            UnitData data{};
            data.name = "Test";
            data.race = Race::Human;
            data.gender = Gender::Female;
            data.maxHp = 100;
            data.maxMp = 30;
            Unit unit(data, getRaceData(data.race), getGenderData(data.gender), Vec2i{0, 0});
            GearStatModifiers gearStats{};
            gearStats.maxHp = 20;
            gearStats.maxMp = 5;
            Gear gear(ItemDefinition{}, GearSlot::Body, false, WeaponHandedness::OneHanded,
                      false, AccessorySubtype::Ring, gearStats);
            EquipmentLoadout loadout{};
            loadout.slots[static_cast<std::size_t>(GearSlot::Body)] = &gear;
            unit.setResolvedEquipmentLoadout(loadout);
            GearCatalog catalog;
            const auto render = [&]()
            {
                renderer.clear(Color{0, 0, 0, 255});
                UnitDetailWindow window(WindowId::BattleInspect, unit, catalog);
                window.setFont(font.get());
                window.render(&renderer);
                renderer.present();
                const auto *pixels = static_cast<const unsigned char *>(surface->pixels);
                return std::vector<unsigned char>(pixels, pixels + surface->pitch * surface->h);
            };
            const auto healthy = render();
            unit.setCurrentHp(40);
            unit.setCurrentMp(7);
            const auto injured = render();
            require(injured != healthy, "battle inspection hid current HP and MP");
            renderer.clear(Color{0, 0, 0, 255});
            renderer.setBlendMode(Renderer::BlendMode::Blend);
            renderer.setDrawColor(UITheme::PopupBG);
            renderer.fillRect(Rectf{40.f, 32.f, 1200.f, 656.f});
            UnitPortrait::render(&renderer, font.get(), unit, Vec2f{64.f, 50.f},
                                 UnitPortrait::PortraitStyle{.team = unit.getTeam()});
            renderer.present();
            const auto *pixels = static_cast<const unsigned char *>(surface->pixels);
            for (int y = 52; y < 164; ++y)
            {
                for (int x = 65; x < 333; ++x)
                {
                    const std::size_t offset =
                        static_cast<std::size_t>(y * surface->pitch + x * 4);
                    for (int channel = 0; channel < 4; ++channel)
                        require(injured[offset + channel] == pixels[offset + channel],
                                "battle inspection portrait disagrees with the live unit");
                }
            }
            unit.applyStatus(StatusType::Poison, 3, 5);
            const auto poisoned = render();
            require(poisoned != injured, "battle inspection hid the active status");
            unit.applyStatMod(StatKind::Attack, 9, 3);
            require(render() != poisoned, "battle inspection hid the temporary stat modifier");

            UnitData otherData = data;
            otherData.name = "Enemy";
            Unit other(otherData, getRaceData(data.race), getGenderData(data.gender), Vec2i{1, 0});
            UnitPanelWindow panel(WindowId::BattleUnitPanel);
            panel.setFont(font.get());
            panel.setSingle(&unit);
            panel.setCombatHudVisible(true);
            const auto renderQueue = [&]()
            {
                renderer.clear(Color{0, 0, 0, 255});
                panel.render(&renderer);
                renderer.present();
                const auto *pixels = static_cast<const unsigned char *>(surface->pixels);
                std::vector<unsigned char> region;
                for (int y = 10; y < 150; ++y)
                {
                    const auto *begin = pixels + y * surface->pitch + 960 * 4;
                    region.insert(region.end(), begin, begin + 310 * 4);
                }
                return region;
            };
            const auto noQueue = renderQueue();
            panel.setUpcomingTurns({TurnEntry{&unit, 0.f}, TurnEntry{&other, 1.f}});
            const auto queue = renderQueue();
            require(queue != noQueue, "combat HUD did not render the upcoming turns");
            other.kill();
            panel.setUpcomingTurns({TurnEntry{&unit, 0.f}, TurnEntry{&other, 1.f}});
            const auto defeatedTurn = renderQueue();
            panel.setUpcomingTurns({TurnEntry{&unit, 0.f}});
            require(renderQueue() == defeatedTurn, "combat HUD showed a defeated unit as an upcoming turn");
            panel.setUpcomingTurns({});
            require(renderQueue() == noQueue, "combat HUD retained a cleared turn preview");

            RosterUnit scout;
            scout.instanceId = 9911;
            scout.templatePath = "assets/units/soldier.json";
            scout.baseClass = BaseClass::Scout;
            scout.skills = SkillProgression(BaseClass::Scout, PromotionClass::None);
            int points = 6;
            for (const char *id : {"slash", "fireball", "valor", "sunder", "venom_strike", "thunder_jolt"})
                require(scout.skills.learnOrUpgrade(id, points), "could not prepare skill display test");
            for (const char *id : {"slash", "fireball", "valor", "sunder", "venom_strike"})
                require(scout.skills.equip(id), "could not fill skill display slots");
            RosterSystem roster;
            roster.setUnits({scout});
            SkillProgressionWindow skills(WindowId::PartySkills, *roster.findById(9911), roster);
            skills.setFont(font.get());
            const auto press = [&](SDL_Scancode code)
            {
                SDL_Event event{};
                event.type = SDL_EVENT_KEY_DOWN;
                event.key.scancode = code;
                require(SDL_PushEvent(&event), "could not queue skill display input");
                Input &input = Input::instance();
                require(input.pollEvents(), "unexpected quit while testing skill display");
                skills.update(0.016f);
                skills.handleInput(input);
                event.type = SDL_EVENT_KEY_UP;
                require(SDL_PushEvent(&event), "could not release skill display input");
                require(input.pollEvents(), "unexpected quit while releasing skill display input");
                skills.update(0.016f);
                skills.handleInput(input);
            };
            press(SDL_SCANCODE_TAB);
            for (int i = 0; i < 5; ++i)
                press(SDL_SCANCODE_DOWN);
            const auto renderSkillAction = [&]()
            {
                renderer.clear(Color{0, 0, 0, 255});
                skills.render(&renderer);
                renderer.present();
                const auto *pixels = static_cast<const unsigned char *>(surface->pixels);
                std::vector<unsigned char> region;
                for (int y = 292; y < 322; ++y)
                {
                    const auto *begin = pixels + y * surface->pitch + 1086 * 4;
                    region.insert(region.end(), begin, begin + 118 * 4);
                }
                return region;
            };
            const auto fullSlots = renderSkillAction();
            require(roster.findById(9911)->skills.unequip("slash"), "could not free skill display slot");
            require(renderSkillAction() != fullSlots,
                    "skill window did not indicate that active slots were full");
        }
        TTF_Quit();
        SDL_Quit();
    }

    void testGearCategories()
    {
        const auto tabs = GearCategories::buildTabs({GearCategory::Shield, GearCategory::Sword, GearCategory::Shield});
        require(tabs.size() == 3, "tabs not deduplicated");
        require(tabs[0] == GearCategory::All, "All tab not first");
        require(tabs[1] == GearCategory::Sword && tabs[2] == GearCategory::Shield, "tabs not in enum order");
        require(GearCategories::buildTabs({}).size() == 1, "empty stock should only have All");

        require(GearCategories::cycle(0, -1, 3) == 2, "cycle did not wrap backwards");
        require(GearCategories::cycle(2, 1, 3) == 0, "cycle did not wrap forwards");
        require(GearCategories::cycle(0, 1, 0) == 0, "cycle with no tabs");

        require(GearCategories::matches(GearCategory::All, GearCategory::Bow), "All should match everything");
        require(GearCategories::matches(GearCategory::Bow, GearCategory::Bow), "same category should match");
        require(!GearCategories::matches(GearCategory::Bow, GearCategory::Mace), "different category matched");
    }

    void testAudio()
    {
        const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto path = std::filesystem::temp_directory_path() /
                          ("trpg-audio-test-" + std::to_string(suffix) + ".wav");
        struct RemoveFile
        {
            std::filesystem::path path;
            ~RemoveFile()
            {
                std::error_code error;
                std::filesystem::remove(path, error);
            }
        } cleanup{path};
        const unsigned char header[] = {
            'R', 'I', 'F', 'F', 0x64, 0x1f, 0, 0, 'W', 'A', 'V', 'E',
            'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 1, 0,
            0x40, 0x1f, 0, 0, 0x40, 0x1f, 0, 0, 1, 0, 8, 0,
            'd', 'a', 't', 'a', 0x40, 0x1f, 0, 0};
        std::ofstream file(path, std::ios::binary);
        file.write(reinterpret_cast<const char *>(header), sizeof(header));
        for (int i = 0; i < 8000; ++i)
            file.put(static_cast<char>(128));
        file.close();
        require(file.good(), "could not create test audio");
        AudioManager &audio = AudioManager::instance();
        require(audio.initialize(), "dummy audio initialization failed");
        audio.setVolumes(0.5f, 0.25f);
        require(audio.playEffect(path.string()), "effect playback failed");
        require(audio.playMusic(path.string()), "music playback failed");
        audio.stopMusic();
        require(!audio.playEffect("assets/audio/does_not_exist.wav"), "missing effect was accepted");
        audio.shutdown();
    }
}

int main(int argc, char **argv)
{
    try
    {
        if (argc == 2 && std::string(argv[1]) == "--corrupt-save")
        {
            testCorruptSaveIsNotOverwritten();
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--campaign-loop")
        {
            testCampaignRewardSaveLoad();
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--battle-integration")
        {
            testSharedSkillResolutionAndBattleRewards();
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--legacy-save")
        {
            testLegacySaveLoading();
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--battle-save")
        {
            testBattleSaveIsConsumedBeforeResume();
            testBattleSessionSnapshotRoundTrip();
            testBattleEventSnapshotPreservesProgress();
            testBattleMapSnapshotRoundTrip();
            testCombatRandomStateRoundTrip();
            testBattleSaveSnapshotCodecRoundTrip();
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--loot-claim")
        {
            testDeferredRewardRoundTrip();
            testInteractiveLootClaimTransactions();
            testLootWindowAllowsReplacingAnUnequippedDuplicate();
            return 0;
        }
        testRepeat();
        testStatusIndicatorCycle();
        testConfirmDialogDefaults();
        testQuests();
        testBattleEventsResetOnInitialize();
        testLargeBattleKeepsUnitPointersValid();
        testFailedCampaignLoadIsAtomic();
        testPurchaseIsAtomic();
        testMalformedCampaignPayloadIsRejected();
        testInvalidProgressionCannotLoad();
        testRosterLoadoutReimportKeepsOnlyInnateAndEquippedSkills();
        testFailedSavePreservesQueue();
        testDeferredRewardRoundTrip();
        testDeferredGoldRoundTrip();
        testDeferredExperienceRoundTrip();
        testInterruptedSavePreservesFile();
        testSkillPointTransactions();
        testSkillLevelDescriptionsMatchCombatPower();
        testSkillEquipmentLimit();
        testShippedUnitSkillReferences();
        testWorldPathUsesCheapestRoute();
        testCamera();
        testTargetSelectionPan();
        testLongTargetPanDuration();
        testSmallMapCamera();
        testCameraFocusCentersOnSmallMap();
        testCameraWithOneFittingAxis();
        testTurnFocusAfterViewportExpansion();
        testBattleIntroTimingAndCamera();
        testBattleIntroViewportChange();
        testDeploymentLayoutHandoff();
        testCursorDeadZone();
        testCameraFocusIsSticky();
        testTurnFocusAndTargetTracking();
        testResolutionTrackEasesInsteadOfCutting();
        testMovementCameraFollow();
        testMovementCameraSmoothsElevationMoreThanHorizontal();
        testAllEnemyTargets();
        testEnemyTurnCostReflectsActionsAndActualMovement();
        testEnemyPlansBasicAttacksOnly();
        testEnemyTargetTieDoesNotDependOnUnitOrder();
        testEnemyMovementTieUsesStableTileOrder();
        testWeightedMovementFindsCheapestRoute();
        testMovementSegmentCurves();
        testGapJumpMovementRules();
        testBattleInspectionShowsLiveState();
        testGearCategories();
        testAudio();
        std::cout << "game tests passed\n";
        return 0;
    }
    catch (const std::exception &error)
    {
        AudioManager::instance().shutdown();
        std::cerr << error.what() << '\n';
        return 1;
    }
}
