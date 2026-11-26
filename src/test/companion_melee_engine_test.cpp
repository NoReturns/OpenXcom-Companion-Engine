/*
 * Standalone melee regression using the initialized native terminal fixture.
 */
#define COMPANION_MELEE_FIXTURE_ONLY
#include "companion_mc_hostile_equipment_relay_terminal_test.cpp"
#include "../Savegame/Soldier.h"
#include "../Mod/RuleSoldier.h"
#include "../Engine/CompanionMeleeExecutionCore.h"
#include "../Engine/RNG.h"

namespace
{
RuleItem *meleeRule(Mod *mod, const char *id, bool knife)
{
	RuleItem *rule = mod->getItem(id, false);
	if (rule != 0) return rule;
	rule = new RuleItem(id);
	YAML::Node node;
	node["battleType"] = static_cast<int>(BT_MELEE);
	node["clipSize"] = -1;
	node["bigSprite"] = 26;
	node["floorSprite"] = 26;
	node["handSprite"] = 80;
	node["tuMelee"] = knife ? 20 : 30;
	node["accuracyMelee"] = 100;
	node["skillApplied"] = false;
	node["power"] = knife ? 40 : 65;
	node["damageType"] = static_cast<int>(knife ? DT_MELEE : DT_STUN);
	node["invWidth"] = 1;
	node["invHeight"] = knife ? 2 : 3;
	rule->load(node, mod, 0);
	mod->registerTestItemRule(rule);
	return rule;
}

struct MeleeCase
{
	CertHarness &h;
	BattleUnit *actor;
	BattleUnit *target;
	BattleItem *weapon;
	const char *hand;

	MeleeCase(bool knife = false, bool ai = true, int tu = 80, bool distant = false)
		: h(harness()), hand(knife ? "STR_LEFT_HAND" : "STR_RIGHT_HAND")
	{
		h.setupBattle(8, 8);
		Mod *mod = h.game->getMod();
		Soldier *soldier = new Soldier(mod->getSoldier("STR_SOLDIER", true),
			mod->getArmor("STR_NONE_UC", true), 1);
		h.base->getSoldiers()->push_back(soldier);
		actor = new BattleUnit(soldier, 0);
		actor->getBaseStats()->tu = 80;
		actor->getBaseStats()->health = 40;
		actor->getBaseStats()->melee = 100;
		actor->load(YAML::Load("health: 40\ntu: 80\nenergy: 80\nmorale: 100\narmor: [0,0,0,0,0]\nfatalWounds: [0,0,0,0,0,0]\n"));
		actor->setTimeUnits(tu);
		h.battle->getUnits()->push_back(actor);
		wireUnit(h.battle, actor, Position(2, 2, 0));
		target = h.addMcHostile(Position(distant ? 5 : 3, 2, 0), 60);
		target->load(YAML::Load("faction: 1\noriginalFaction: 1\nhealth: 26\nstunlevel: 0\narmor: [0,0,0,0,0]\nfatalWounds: [0,0,0,0,0,0]\n"));
		target->setVisible(true);
		actor->getVisibleUnits()->push_back(target);
		if (ai) h.battle->assignCompanionTacticalSoldierToAi(1);
		else h.battle->reclaimCompanionTacticalSoldierForHuman(1);
		weapon = new BattleItem(meleeRule(mod, knife ? "STR_TEST_KNIFE" : "STR_TEST_ROD", knife),
			h.battle->getCurrentItemId());
		weapon->setSlot(mod->getInventory(hand, true));
		weapon->moveToOwner(actor);
		h.battle->getItems()->push_back(weapon);
		actor->setActiveHand(hand);
		h.battle->setSelectedUnit(actor);
		expect(actor->getHealth() == 40 && actor->getHeight() > 0 && target->getHeight() > 0,
			"valid live unit stats and heights");
		expect(weapon->getId() == 0, "melee fixture retains item ID zero");
	}

	void rejected(const char *expected, const char *declaredHand)
	{
		const int tu = actor->getTimeUnits(), health = target->getHealth(), stun = target->getStunlevel();
		const int facing = actor->getDirection();
		const Position position = actor->getPosition();
		const std::string actorBefore = YAML::Dump(actor->save());
		const std::string targetBefore = YAML::Dump(target->save());
		const std::string weaponBefore = YAML::Dump(weapon->save());
		BattleUnit *selectedBefore = h.battle->getSelectedUnit();
		std::string reason;
		expect(!h.battleGame()->tryExecuteCompanionMeleeAttack(actor, weapon, declaredHand,
			target->getId(), &reason), "negative melee rejected");
		if (reason != expected) std::cerr << "actual rejection: " << reason << std::endl;
		expect(reason == expected, "exact rejection reason");
		expect(YAML::Dump(actor->save()) == actorBefore &&
			YAML::Dump(target->save()) == targetBefore &&
			YAML::Dump(weapon->save()) == weaponBefore &&
			h.battle->getSelectedUnit() == selectedBefore,
			"rejection preserves serialized actor, target, weapon and selection");
		expect(actor->getTimeUnits() == tu && target->getHealth() == health &&
			target->getStunlevel() == stun && actor->getDirection() == facing &&
			actor->getPosition() == position && weapon->getOwner() == actor &&
			weapon->getSlot()->getId() == hand && !h.battleGame()->isBusy(),
			"rejection preserves TU, target, facing, position, equipment and idle queue");
		std::cout << "negative result reason=[" << reason << "] TU=" << actor->getTimeUnits()
			<< " busy=" << h.battleGame()->isBusy() << std::endl;
	}

	void tuBoundary(bool turn, bool exact, bool reserve)
	{
		if (!turn)
		{
			actor->lookAt(actor->directionTo(target->getPosition()));
			for (int i = 0; i < 8 && actor->getStatus() == STATUS_TURNING; ++i)
			{
				actor->turn();
			}
		}
		const int turning = CompanionMeleeExecutionCore::estimateMeleeTurnSteps(actor, target);
		expect(turn ? turning == 2 : turning == 0, "fixture turning cost");
		const int required = actor->getActionTUs(BA_HIT, weapon) + turning;
		actor->setTimeUnits(required - (exact ? 0 : 1));
		h.battle->setKneelReserved(reserve);
		std::cout << "TU boundary turning=" << turning << " required=" << required
			<< " available=" << actor->getTimeUnits() << " reserve=" << reserve << std::endl;
		if (!exact || reserve)
		{
			rejected("Not enough time units for melee.", hand);
		}
		else
		{
			attack(false);
			expect(actor->getTimeUnits() == 0, "exact budget consumed");
		}
	}

	void relayTuBoundary(bool turn, bool exact, bool reserve)
	{
		h.resetRelayFiles();
		if (!turn)
		{
			actor->lookAt(actor->directionTo(target->getPosition()));
			for (int i = 0; i < 8 && actor->getStatus() == STATUS_TURNING; ++i)
			{
				actor->turn();
			}
		}
		const int turning = CompanionMeleeExecutionCore::estimateMeleeTurnSteps(actor, target);
		expect(turn ? turning == 2 : turning == 0, "relay fixture turning cost");
		const int required = actor->getActionTUs(BA_HIT, weapon) + turning;
		const int available = required - (exact ? 0 : 1);
		actor->setTimeUnits(available);
		h.battle->setKneelReserved(reserve);
		const ControlPublicationPlan control = buildControlPublicationJson(h.sessionId,
			h.campaign->getCompanionCampaignId(), h.battle->getCompanionTacticalBattleId(),
			std::set<int>{1}, std::vector<int>{1});
		expect(control.ok, "soldier control publication");
		certWrite(certJoin(h.relayDir, "companion-soldier-control.json"), control.jsonUtf8);
		expect(h.exportBinding(), "fresh melee relay binding");
		const std::string actorBefore = YAML::Dump(actor->save());
		const std::string targetBefore = YAML::Dump(target->save());
		const std::string weaponBefore = YAML::Dump(weapon->save());
		BattleUnit *selectedBefore = h.battle->getSelectedUnit();
		std::ostringstream command;
		command << "{\"schema_version\":1,\"command_id\":\"melee-preflight-35\","
			<< "\"command_type\":\"MELEE_ATTACK\",\"actor_unit_id\":1,"
			<< "\"target_unit_id\":" << target->getId()
			<< ",\"melee_weapon_battle_item_id\":" << weapon->getId()
			<< ",\"active_hand\":\"" << hand << "\",\"session_id\":\"" << h.sessionId
			<< "\",\"snapshot_sha256\":\"" << h.bindingSha256 << "\",\"turn\":"
			<< h.battle->getTurn() << ",\"state_version\":" << h.bindingStateVersion << "}";
		h.publish(command.str());
		h.tickRelay();
		if (!exact || reserve)
		{
			std::string reason;
			CompanionJsonLite::extractJsonStringField(h.resultJson(), "public_reason", &reason);
			expect(h.status() == "REJECTED" && reason == "Not enough time units for melee attack.",
				"relay rejects at TU preflight with existing public reason");
			expect(!h.battleGame()->isBusy() && YAML::Dump(actor->save()) == actorBefore &&
				YAML::Dump(target->save()) == targetBefore && YAML::Dump(weapon->save()) == weaponBefore &&
				h.battle->getSelectedUnit() == selectedBefore,
				"relay rejection preserves units, equipment, selection and idle queue");
		}
		else
		{
			expect(h.status() == "EXECUTING" && h.battleGame()->isBusy(), "relay exact budget accepted");
			int ticks = 0;
			while (h.battleGame()->isBusy() && ticks < 8000)
			{
				h.battlescape->think();
				SDL_Delay(1);
				h.tickRelay();
				++ticks;
			}
			h.tickRelay();
			expect(ticks < 8000 && h.status() == "COMPLETED", "relay exact budget completes");
			expect(actor->getTimeUnits() == 0, "relay consumes exact total TU");
		}
		std::cout << "relay turning=" << turning << " required=" << required << " available="
			<< available << " reserve=" << reserve << " status=" << h.status() << std::endl;
		if (h.status() != "COMPLETED" && h.status() != "REJECTED")
			std::cerr << h.resultJson() << std::endl;
		h.endWalkCase();
	}

	void attack(bool miss)
	{
		RNG::setSeed(7);
		if (miss) actor->getBaseStats()->melee = 0;
		if (miss)
		{
			// Use a separate skill-based test rule to guarantee a zero accuracy miss.
			RuleItem *rule = new RuleItem("STR_TEST_MISS");
			YAML::Node node = YAML::Load("battleType: 3\nbigSprite: 26\nfloorSprite: 26\nhandSprite: 80\nclipSize: -1\ntuMelee: 30\naccuracyMelee: 0\npower: 65\ndamageType: 6\n");
			rule->load(node, h.game->getMod(), 0);
			h.game->getMod()->registerTestItemRule(rule);
			weapon->moveToOwner(0);
			weapon = new BattleItem(rule, h.battle->getCurrentItemId());
			weapon->setSlot(h.game->getMod()->getInventory(hand, true));
			weapon->moveToOwner(actor);
			h.battle->getItems()->push_back(weapon);
		}
		const int tu = actor->getTimeUnits(), health = target->getHealth(), stun = target->getStunlevel();
		const int cost = actor->getActionTUs(BA_HIT, weapon) +
			CompanionMeleeExecutionCore::estimateMeleeTurnSteps(actor, target);
		std::string reason;
		const bool accepted = h.battleGame()->tryExecuteCompanionMeleeAttack(actor, weapon, hand,
			target->getId(), &reason);
		if (!accepted) std::cerr << reason << std::endl;
		expect(accepted && h.battleGame()->isBusy(), "native animated melee queued");
		int ticks = 0;
		while (h.battleGame()->isBusy() && ticks < 8000)
		{
			h.battlescape->think();
			SDL_Delay(1);
			++ticks;
		}
		expect(ticks < 8000 && !h.battleGame()->isBusy(), "native melee settles within tick bound");
		expect(actor->getTimeUnits() == tu - cost, "exact native turning and attack TU");
		expect(miss ? target->getHealth() == health && target->getStunlevel() == stun :
			target->getHealth() < health || target->getStunlevel() > stun, "native hit or miss effect");
		std::cout << "animated " << (miss ? "miss" : hand) << " ticks=" << ticks
			<< " TU=" << tu - actor->getTimeUnits() << " health=" << target->getHealth()
			<< " stun=" << target->getStunlevel() << std::endl;
	}
};
}

int main(int argc, char **argv) try
{
#ifdef _WIN32
	_putenv_s("OPENXCOM_COMPANION_MELEE_EXECUTION", "1");
#else
	setenv("OPENXCOM_COMPANION_MELEE_EXECUTION", "1", 1);
#endif
	CertHarness &h = harness();
	if (!h.initGame(argv[0], defaultDataDir())) return 1;
	Options::mute = true;
	{ MeleeCase c; c.attack(false); }
	{ MeleeCase c(true); c.attack(false); }
	{ MeleeCase c(false, true, 80, true); c.rejected("Target is not in melee range.", c.hand); }
	{ MeleeCase c(false, true, 1); c.rejected("Not enough time units for melee.", c.hand); }
	{ MeleeCase c(false, false); c.rejected("Actor not authorized for companion medikit commands.", c.hand); }
	{ MeleeCase c; c.rejected("Melee weapon is not equipped in the specified hand.", "STR_LEFT_HAND"); }
	{ MeleeCase c; c.target->setVisible(false); c.rejected("Target is not visible.", c.hand); }
	{ MeleeCase c; c.attack(true); }
	{ MeleeCase c; c.tuBoundary(false, false, false); }
	{ MeleeCase c; c.tuBoundary(false, true, false); }
	{ MeleeCase c; c.tuBoundary(true, false, false); }
	{ MeleeCase c; c.tuBoundary(true, true, false); }
	{ MeleeCase c; c.tuBoundary(false, true, true); }
	{ MeleeCase c; c.tuBoundary(true, true, true); }
	h.initRelayEnv();
	{ MeleeCase c; c.relayTuBoundary(false, true, false); }
	{ MeleeCase c; c.relayTuBoundary(false, false, false); }
	{ MeleeCase c; c.relayTuBoundary(true, true, false); }
	{ MeleeCase c; c.relayTuBoundary(true, false, false); }
	{ MeleeCase c; c.relayTuBoundary(false, true, true); }
	{ MeleeCase c; c.relayTuBoundary(true, true, true); }
	std::cout << "melee harness failures=" << g_failures << std::endl;
	return g_failures ? 1 : 0;
}
catch (const std::exception &e)
{
	std::cerr << "melee harness exception: " << e.what() << std::endl;
	return 1;
}
