#include <cstdlib>
/*
 * Open X-Com Companion — battle AAR capture tests (M1 AAR).
 */
#include "Engine/CompanionBattleAarCaptureCore.h"
#include "Engine/CompanionJsonLite.h"
#include "Engine/CompanionSha256.h"
#include "Engine/CompanionSnapshotBuild.h"
#include "Engine/CompanionSnapshotExportCore.h"
#include "../Savegame/MissionStatistics.h"
#include "../Savegame/GameTime.h"
#include "../Savegame/Soldier.h"
#include "../Battlescape/DebriefingState.h"
#include "../Mod/Unit.h"
#include "../Battlescape/BattlescapeState.h"
#include "../Engine/Game.h"
#include "../Engine/Options.h"
#include "../Engine/State.h"
#include "../Savegame/SavedBattleGame.h"
#include "../Savegame/SavedGame.h"
#include "../Mod/Mod.h"
#include "../Mod/Armor.h"
#include "../Mod/RuleSoldier.h"
#include "../Savegame/Base.h"
#include "../Savegame/BattleUnit.h"

#include <fstream>
#include <chrono>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#ifdef main
#undef main
#endif

using namespace OpenXcom;

static int g_failures = 0;

static void expect(bool condition, const char *message)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << message << std::endl;
		++g_failures;
	}
}

static void testYamlToJsonRoundTrip()
{
	YAML::Node root;
	root["seq"] = 7;
	root["ok"] = true;
	root["name"] = "STR_ALIENS_KILLED";
	YAML::Node child;
	child["droppedCount"] = 3;
	root["nested"] = child;

	std::ostringstream out;
	expect(CompanionBattleAarCaptureCore::appendYamlNodeAsJson(out, root), "yaml to json");
	const std::string json = out.str();
	int dropped = -1;
	expect(CompanionJsonLite::extractJsonIntField(json, "droppedCount", &dropped), "nested droppedCount");
	expect(dropped == 3, "droppedCount value");
	int seq = -1;
	expect(CompanionJsonLite::extractJsonIntField(json, "seq", &seq), "seq field");
	expect(seq == 7, "seq value");
}

static void testReportId()
{
	const std::string id1 = CompanionBattleAarCaptureCore::computeReportId("camp-a", "battle-b", 12);
	const std::string id2 = CompanionBattleAarCaptureCore::computeReportId("camp-a", "battle-b", 12);
	expect(!id1.empty() && id1 == id2, "report_id stable");
	expect(CompanionSha256::isValidHexDigest(id1), "report_id hex digest");
	const std::string id3 = CompanionBattleAarCaptureCore::computeReportId("camp-a", "battle-b", 13);
	expect(id1 != id3, "report_id changes with mission statistics id");
}

static void testBuildFinalizedMatchesDebriefStats()
{
	CompanionBattleAarCaptureCore::PhaseASnapshot phaseA = {};
	phaseA.captured = true;
	phaseA.campaignId = "test-campaign";
	phaseA.tacticalBattleId = "test-battle";
	phaseA.tacticalSessionId = "sess-1";
	phaseA.missionType = "STR_TERROR_MISSION";
	phaseA.tacticalTerminalYaml["turn"] = 5;
	YAML::Node perception;
	perception["droppedCount"] = 2;
	perception["events"] = YAML::Node(YAML::NodeType::Sequence);
	YAML::Node casualty;
	casualty["type"] = "combat_casualty_attributed";
	casualty["confidence"] = "fatal";
	casualty["subjectUnitId"] = 1000001;
	casualty["attributedActorUnitId"] = 3;
	perception["events"].push_back(casualty);
	phaseA.tacticalTerminalYaml["perceptionLog"] = perception;

	MissionStatistics ms;
	ms.id = 4;
	ms.type = "STR_TERROR_MISSION";
	ms.region = "STR_NORTH_AMERICA";
	ms.country = "STR_USA";
	ms.success = true;
	ms.score = 350;
	ms.rating = "STR_RATING_GOOD";
	ms.valiantCrux = false;
	ms.lootValue = 0;
	ms.time = GameTime(0, 10, 3, 1999, 14, 30, 0);
	ms.injuryList[101] = 5;

	DebriefingStat aliens("STR_ALIENS_KILLED", false);
	aliens.qty = 8;
	aliens.score = 400;
	DebriefingStat recovery("STR_ELERIUM_115", true);
	recovery.qty = 2;
	recovery.score = -50;

	std::vector<DebriefingStat *> stats;
	stats.push_back(&aliens);
	stats.push_back(&recovery);

	std::vector<CompanionBattleAarCaptureCore::DebriefOutcomeInput::SoldierStatsEntry> statRows;
	UnitStats delta;
	delta.firing = 2;
	delta.reactions = 1;
	statRows.push_back(std::make_pair(std::string("Test Operative"), delta));

	CompanionBattleAarCaptureCore::DebriefOutcomeInput outcome = {};
	outcome.missionStatistics = &ms;
	outcome.debriefStats = &stats;
	outcome.soldierStatIncreases = &statRows;
	outcome.missionAborted = false;
	outcome.promotionsUiScheduled = true;

	const CompanionBattleAarCaptureCore::BuildResult built =
		CompanionBattleAarCaptureCore::buildFinalizedJson(phaseA, 0, 0, outcome);
	expect(built.ok, "buildFinalizedJson ok");

	int score = -1;
	expect(CompanionJsonLite::extractJsonIntField(built.jsonUtf8, "score", &score), "outcome score field");
	expect(score == 350, "outcome score matches mission statistics");

	std::string status;
	expect(CompanionJsonLite::extractJsonStringField(built.jsonUtf8, "status", &status), "status field");
	expect(status == "finalized", "status finalized");

	int dropped = -1;
	expect(CompanionJsonLite::extractJsonIntField(built.jsonUtf8, "perception_log_dropped_count", &dropped), "dropped count");
	expect(dropped == 2, "dropped count preserved not zero-filled");
	int casualtySubject = -1;
	int casualtyActor = -1;
	expect(built.jsonUtf8.find("\"combat_casualty_attributed\"") != std::string::npos,
		"fatal casualty event retained");
	expect(CompanionJsonLite::extractJsonIntField(built.jsonUtf8, "subjectUnitId", &casualtySubject)
		&& casualtySubject == 1000001, "fatal casualty subject retained");
	expect(CompanionJsonLite::extractJsonIntField(built.jsonUtf8, "attributedActorUnitId", &casualtyActor)
		&& casualtyActor == 3, "fatal casualty actor retained");

	expect(built.jsonUtf8.find("\"lost_in_service\"") != std::string::npos, "lost_in_service section present");
	expect(built.jsonUtf8.find("\"wounded\"") != std::string::npos, "wounded section present");
	expect(built.jsonUtf8.find("\"mission_summary\"") == std::string::npos, "no invented mission_summary");
	expect(built.jsonUtf8.find("\"tactical_timeline\"") == std::string::npos, "no perception tactical_timeline");

	expect(built.reportId == CompanionBattleAarCaptureCore::computeReportId("test-campaign", "test-battle", 4),
		"embedded report_id");
}

static void testRankKeys()
{
	expect(CompanionBattleAarCaptureCore::soldierRankKey(RANK_COMMANDER) == "RANK_COMMANDER", "commander rank key");
	expect(CompanionBattleAarCaptureCore::soldierRankKey(RANK_ROOKIE) == "RANK_ROOKIE", "rookie rank key");
}

static void testPhaseAAfterRealBattlescapeDestruction(const char *argv0)
{
	const char *testData = std::getenv("OPENXCOM_TEST_DATA_DIR");
	const std::string dataDir = testData && *testData ? testData : "runtime/m0/bin";
	std::ifstream data((dataDir + "/UFO/TERRAIN/BLANKS.PCK").c_str());
	if (!data)
	{
		std::cerr << "FAIL: regression game data unavailable" << std::endl;
		++g_failures;
		return;
	}
	Options::mute = true;
	char *args[] = {const_cast<char *>(argv0), const_cast<char *>("-data"), const_cast<char *>(dataDir.c_str())};
	if (!Options::init(3, args))
	{
		expect(false, "Options::init for battle lifetime regression");
		return;
	}
	std::unique_ptr<Game> game(new Game("aar lifetime regression"));
	State::setGamePtr(game.get());
	Options::updateMods();
	game->loadMods();
	SavedGame *campaign = new SavedGame();
	game->setSavedGame(campaign);
	SavedBattleGame *battle = new SavedBattleGame();
	campaign->setBattleGame(battle);
	battle->initMap(10, 10, 1);
	battle->initUtilities(game->getMod());
	Base *base = new Base(game->getMod());
	campaign->getBases()->push_back(base);
	RuleSoldier *rules = game->getMod()->getSoldier("STR_SOLDIER", false);
	Armor *armor = game->getMod()->getArmor("STR_POWER_SUIT_UC", false);
	if (armor == 0)
		armor = game->getMod()->getArmor("STR_JUMPSUIT", false);
	expect(rules != 0 && armor != 0, "regression soldier rules loaded");
	if (rules == 0 || armor == 0)
		return;
	Soldier *soldier = new Soldier(rules, armor, 3);
	base->getSoldiers()->push_back(soldier);
	BattleUnit *unit = new BattleUnit(soldier, 0);
	unit->setPosition(Position(1, 1, 0));
	unit->setTimeUnits(50);
	battle->getUnits()->push_back(unit);
	if (Options::baseXResolution <= 0)
		Options::baseXResolution = Options::baseXBattlescape > 0 ? Options::baseXBattlescape : 320;
	if (Options::baseYResolution <= 0)
		Options::baseYResolution = Options::baseYBattlescape > 0 ? Options::baseYBattlescape : 200;
	std::unique_ptr<BattlescapeState> state(new BattlescapeState());
	battle->setBattleState(state.get());
	state->init();
	expect(battle->getBattleState() == state.get(), "real BattlescapeState attached");
	expect(battle->getBattleGame() != 0, "real BattlescapeGame attached");
	const YAML::Node live = CompanionSnapshotBuild::buildSnapshot(battle, campaign, 4, false);
	expect(live["tuReservation"]["engineReservationCheckAvailable"].as<bool>(),
		"live tactical reservation advice remains available");
	expect(live["units"].size() == 1, "live tactical soldier exported");
	expect(live["units"][0]["actionCosts"]["posture"]["kneelDownCanAffordWithCurrentReservation"].IsDefined(),
		"live posture reservation result retained");
	state.reset();
	expect(battle->getBattleState() == 0, "destroyed state detached");
	expect(battle->getBattleGame() == 0, "destroyed battle engine unavailable");
	expect(battle->getGeoscapeSave() == campaign, "campaign context retained after teardown");
	const CompanionBattleAarCaptureCore::PhaseASnapshot phase =
		CompanionBattleAarCaptureCore::capturePhaseAData(campaign, battle, game->getMod(), game->getLanguage());
	expect(phase.captured, "terminal Phase A captured after real teardown");
	expect(phase.tacticalTerminalYaml["units"].IsDefined(), "terminal units captured after teardown");
	expect(phase.tacticalTerminalYaml["units"].size() == 1, "living roster soldier preserved in terminal AAR");
	const YAML::Node costs = phase.tacticalTerminalYaml["units"][0]["actionCosts"];
	expect(costs["posture"]["kneelDownTu"].as<int>() == 4, "terminal posture cost retained");
	expect(!costs["posture"]["kneelDownCanAffordWithCurrentReservation"].IsDefined(),
		"unavailable battle-engine advice omitted after teardown");
}

static YAML::Node benchmarkNodeFromParsedJson(const YAML::Node &source)
{
	if (!source.IsDefined() || source.IsNull())
		return YAML::Node(YAML::NodeType::Null);
	if (source.IsScalar())
		return YAML::Node(source.Scalar());
	if (source.IsSequence())
	{
		YAML::Node result(YAML::NodeType::Sequence);
		for (YAML::const_iterator i = source.begin(); i != source.end(); ++i)
			result.push_back(benchmarkNodeFromParsedJson(*i));
		return result;
	}
	YAML::Node result(YAML::NodeType::Map);
	for (YAML::const_iterator i = source.begin(); i != source.end(); ++i)
		result[i->first.as<std::string>()] = benchmarkNodeFromParsedJson(i->second);
	return result;
}

static int runAarSerializationBenchmark(const char *path, int iterations, const char *outputPath)
{
	const YAML::Node document = YAML::LoadFile(path);
	const YAML::Node terminal = benchmarkNodeFromParsedJson(document["tactical_terminal"]["terminal_payload"]);
	if (!terminal.IsDefined() || terminal.IsNull() || iterations < 1)
		return 2;
	for (int i = 0; i < iterations; ++i)
	{
		std::ostringstream json;
		const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
		const bool ok = CompanionBattleAarCaptureCore::appendYamlNodeAsJson(json, terminal);
		const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now();
		if (!ok)
			return 3;
		const double ms = std::chrono::duration<double, std::milli>(end - start).count();
		std::cout << "aar_serialization iteration=" << i << " ms=" << ms
			<< " bytes=" << json.str().size() << std::endl;
		if (i == 0 && outputPath != 0)
		{
			std::ofstream out(outputPath, std::ios::binary | std::ios::trunc);
			out << json.str();
			if (!out)
				return 4;
		}
	}
	return 0;
}

static int runAarWriteBenchmark(const char *sourcePath, int iterations, const char *outputPath)
{
	std::ifstream input(sourcePath, std::ios::binary);
	if (!input || iterations < 1)
		return 2;
	const std::string contents((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
	for (int i = 0; i < iterations; ++i)
	{
		const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
		const bool ok = CompanionSnapshotExportCore::writeUtf8FileAtomically(outputPath, contents);
		const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now();
		if (!ok)
			return 3;
		std::cout << "aar_atomic_write iteration=" << i << " ms="
			<< std::chrono::duration<double, std::milli>(end - start).count()
			<< " bytes=" << contents.size() << std::endl;
	}
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 4 && std::string(argv[1]) == "--aar-benchmark")
		return runAarSerializationBenchmark(argv[2], std::atoi(argv[3]), argc >= 5 ? argv[4] : 0);
	if (argc >= 5 && std::string(argv[1]) == "--aar-write-benchmark")
		return runAarWriteBenchmark(argv[2], std::atoi(argv[3]), argv[4]);
	testYamlToJsonRoundTrip();
	testReportId();
	testBuildFinalizedMatchesDebriefStats();
	testRankKeys();
	testPhaseAAfterRealBattlescapeDestruction(argc > 0 ? argv[0] : "companion_battle_aar_capture_test");

	if (g_failures != 0)
	{
		std::cerr << g_failures << " test(s) failed." << std::endl;
		return 1;
	}
	std::cout << "companion_battle_aar_capture_test: all passed." << std::endl;
	return 0;
}
