/*
 * Open X-Com Companion — local command file polling and results (M1-19).
 */
#include "CompanionCommandRuntime.h"
#include "CompanionCommandCore.h"
#include "CompanionCommandRuntimeSupport.h"
#include "CompanionDropGroundPlacementCore.h"
#include "CompanionRelayPublicationFreshnessCore.h"
#include "CompanionCommandJournalCore.h"
#include "CompanionCommandDurabilityCore.h"
#include "CompanionCommandClaimLog.h"
#include "CompanionPersistenceWorker.h"
#include "CompanionJsonLite.h"
#include "CompanionCampaignOwnershipCore.h"
#include "CompanionTacticalAuthorityCore.h"
#include "CompanionSnapshot.h"
#include "CompanionCommandCasualtySettlement.h"
#include "CompanionCommandCasualtySettlementCore.h"
#include "CompanionSoldierOwnershipCore.h"
#include "CompanionBriefingTestSupport.h"
#include "../Savegame/SavedGame.h"
#include "../Savegame/SavedBattleGame.h"
#include "../Savegame/BattleUnit.h"
#include "../Savegame/BattleItem.h"
#include "../Savegame/Tile.h"
#include <vector>
#include <algorithm>
#include "../Mod/Mod.h"
#include "../Mod/RuleItem.h"
#include "../Mod/RuleInventory.h"
#include "../Savegame/Soldier.h"
#include "../Battlescape/BattlescapeGame.h"
#include "../Battlescape/ProjectileFlyBState.h"
#include "CompanionGroundInventoryCore.h"
#include "CompanionMeleeExecutionCore.h"
#include "CompanionTuVisibilityCore.h"
#include "CompanionTacticalHwpAuthorityCore.h"
#include "CompanionTacticalHwpMoveExecutionCore.h"
#include "CompanionTacticalMcHostileAuthorityCore.h"
#include "CompanionTacticalMcHostileMoveExecutionCore.h"
#include "CompanionTacticalMcHostilePostureExecutionCore.h"
#include "CompanionTacticalMcHostileFireExecutionCore.h"
#include "CompanionTacticalMcHostileEquipmentExecutionCore.h"
#include "CompanionHwpTurnExecutionCore.h"
#include "CompanionHwpFireExecutionCore.h"
#include "CompanionHwpGuidedLaunchExecutionCore.h"
#include "Logger.h"
#include <map>
#include "CrossPlatform.h"
#include "Options.h"
#include <chrono>
#include <cstdio>
#include <deque>
#include <memory>
#include <fstream>
#include <sstream>
#include <set>
#include <string>
#include <sys/stat.h>

namespace OpenXcom
{

namespace CompanionCommandRuntime
{

namespace
{

const char *SNAPSHOT_ENV = "OPENXCOM_COMPANION_SNAPSHOT_PATH";

	struct ActiveCommand
	{
		enum Kind
		{
			KIND_NONE,
			KIND_MOVE,
			KIND_HWP_MOVE,
			KIND_MC_MOVE,
			KIND_MC_TURN,
			KIND_MC_KNEEL,
			KIND_MC_SNAP_SHOT,
			KIND_MC_AUTO_SHOT,
			KIND_MC_AIMED_SHOT,
			KIND_HWP_FIRE,
			KIND_HWP_GUIDED_LAUNCH,
			KIND_SNAP_SHOT,
			KIND_AUTO_SHOT,
			KIND_AIMED_SHOT,
			KIND_THROW,
			KIND_MC_THROW,
			KIND_GUIDED_LAUNCH,
			KIND_MELEE
		};

		bool inFlight;
		Kind kind;
	std::string commandId;
	std::string inboxDigest;
	CompanionCommandCore::MoveCommandParsed moveParsed;
	CompanionCommandCore::SnapShotCommandParsed snapParsed;
	CompanionCommandCore::ThrowCommandParsed throwParsed;
	CompanionCommandCore::GuidedLaunchCommandParsed guidedLaunchParsed;
	CompanionCommandCore::MeleeAttackCommandParsed meleeParsed;
	CompanionCommandCore::HwpFireCommandParsed hwpFireParsed;
	CompanionCommandCore::HwpGuidedLaunchCommandParsed hwpGuidedLaunchParsed;
	int hwpFireAmmoAtAcceptance;
	int hwpGuidedLaunchAmmoAtAcceptance;
	BattleItem *hwpFireWeaponAtAcceptance;
	BattleItem *hwpGuidedLaunchWeaponAtAcceptance;
	CompanionTacticalHwpAuthorityCore::HwpRemoteAuthorityInput hwpGuidedLaunchAuthority;
	bool meleeAttackResolved;
	bool meleeHit;
	bool targetIncapacitated;
	bool targetKilled;
	std::string meleeTargetStatus;
	std::string meleeActionResult;
	Position startPos;
	bool snapProjectileLaunched;
	std::string snapActionResult;
	std::string walkActionResult;
	long long rosterCasualtyDeferStartedAtMs;
	long long inFlightAuthorityObsGen;
	long long fireBattleGeneration;
	bool dispatchAuthorityPermitted;
	bool dispatchControlPresent;
	std::string dispatchControlJson;
	int tuAtAcceptance;
	int directedFireTuCost;
	int directedFireFacingStepsEstimate;
	bool moveAcceptedWhileKneeled;
	CompanionTacticalHwpAuthorityCore::HwpRemoteAuthorityInput hwpMoveAuthority;
	CompanionTacticalHwpAuthorityCore::HwpRemoteAuthorityInput hwpFireAuthority;
	CompanionTacticalMcHostileAuthorityCore::McRemoteAuthorityInput mcMoveAuthority;
	CompanionTacticalMcHostileAuthorityCore::McRemoteAuthorityInput mcFireAuthority;
	CompanionTacticalMcHostileAuthorityCore::McRemoteAuthorityInput mcEquipmentAuthority;
	/// AUDIT-10 P03-D1: a directed-fire, THROW or launch command (roster, HWP, MC) lost AI authority in flight.
	/// Latched once per command: native cancellation is requested once, and the interruption (and whether
	/// the ownership context was unavailable) stands until the native action settles.
	bool authorityRevokedInFlight;
	bool authorityRevokedContextUnavailable;
};

ActiveCommand g_active = {};
int g_commandTickDepth = 0;
/// AUDIT-10 P03-D1: native cancellations requested for in-flight authority loss (process lifetime).
long long g_inFlightNativeCancelRequests = 0;

static void clearRosterCasualtyDeferClock();
static void beginInFlightCommand();
static bool shouldDelayInFlightTerminalCompletion(
	BattlescapeGame *game,
	SavedBattleGame *battle,
	CompanionCommandCore::CommandLifecycleStatus terminal);
std::string g_lastSnapshotSha256;
Mod *g_rulesReferenceExportMod = 0;
/// AUDIT-10 A10-04: the post-effect export a terminal result names, until that terminal is persisted.
/// A prepared digest is not published bytes; the terminal claims it only after the attempt is published.
struct TerminalSnapshotClaim
{
	std::string digest;
	CompanionSnapshot::ExportAttemptPtr attempt;
	bool requested = false;
};
TerminalSnapshotClaim g_terminalSnapshotClaim;

namespace
{

struct CommandTickDepthGuard
{
	CommandTickDepthGuard() { ++g_commandTickDepth; }
	~CommandTickDepthGuard() { --g_commandTickDepth; }
};

} // namespace

static bool isHwpFireKind(ActiveCommand::Kind kind)
{
	return kind == ActiveCommand::KIND_HWP_FIRE;
}

static bool isHwpGuidedLaunchKind(ActiveCommand::Kind kind)
{
	return kind == ActiveCommand::KIND_HWP_GUIDED_LAUNCH;
}

static bool isDirectedFireKind(ActiveCommand::Kind kind)
{
	return kind == ActiveCommand::KIND_SNAP_SHOT ||
	       kind == ActiveCommand::KIND_AUTO_SHOT ||
	       kind == ActiveCommand::KIND_AIMED_SHOT;
}

static bool isMcDirectedFireKind(ActiveCommand::Kind kind)
{
	return kind == ActiveCommand::KIND_MC_SNAP_SHOT ||
	       kind == ActiveCommand::KIND_MC_AUTO_SHOT ||
	       kind == ActiveCommand::KIND_MC_AIMED_SHOT;
}

static bool isDirectedFireOrHwpFireKind(ActiveCommand::Kind kind)
{
	return isDirectedFireKind(kind) || isHwpFireKind(kind) || isMcDirectedFireKind(kind);
}

static bool isThrowKind(ActiveCommand::Kind kind)
{
	return kind == ActiveCommand::KIND_THROW || kind == ActiveCommand::KIND_MC_THROW;
}

static bool isGuidedLaunchKind(ActiveCommand::Kind kind)
{
	return kind == ActiveCommand::KIND_GUIDED_LAUNCH;
}

static bool isMeleeKind(ActiveCommand::Kind kind)
{
	return kind == ActiveCommand::KIND_MELEE;
}

static bool isThrowOrGuidedLaunchKind(ActiveCommand::Kind kind)
{
	return isThrowKind(kind) || isGuidedLaunchKind(kind);
}

/// Roster orders whose native action carries the in-flight generation. MC and HWP variants stay untagged.
static bool isTaggedThrowOrLaunchKind(ActiveCommand::Kind kind)
{
	return kind == ActiveCommand::KIND_THROW || kind == ActiveCommand::KIND_GUIDED_LAUNCH;
}

static bool isAsyncProjectileKind(ActiveCommand::Kind kind)
{
	return isDirectedFireOrHwpFireKind(kind) || isThrowOrGuidedLaunchKind(kind);
}

static BattleActionType battleActionTypeForDirectedFireKind(ActiveCommand::Kind kind)
{
	switch (kind)
	{
	case ActiveCommand::KIND_AUTO_SHOT:
	case ActiveCommand::KIND_MC_AUTO_SHOT: return BA_AUTOSHOT;
	case ActiveCommand::KIND_AIMED_SHOT:
	case ActiveCommand::KIND_MC_AIMED_SHOT: return BA_AIMEDSHOT;
	case ActiveCommand::KIND_SNAP_SHOT:
	case ActiveCommand::KIND_MC_SNAP_SHOT:
	default: return BA_SNAPSHOT;
	}
}

static ActiveCommand::Kind directedFireKindForCommandType(const std::string &commandType)
{
	if (commandType == "AUTO_SHOT" || commandType == "MC_AUTO_SHOT")
	{
		return commandType == "MC_AUTO_SHOT"
			? ActiveCommand::KIND_MC_AUTO_SHOT
			: ActiveCommand::KIND_AUTO_SHOT;
	}
	if (commandType == "AIMED_SHOT" || commandType == "MC_AIMED_SHOT")
	{
		return commandType == "MC_AIMED_SHOT"
			? ActiveCommand::KIND_MC_AIMED_SHOT
			: ActiveCommand::KIND_AIMED_SHOT;
	}
	if (commandType == "MC_SNAP_SHOT")
	{
		return ActiveCommand::KIND_MC_SNAP_SHOT;
	}
	return ActiveCommand::KIND_SNAP_SHOT;
}

static const char *mcFireUnsupportedModeReason(const std::string &commandType)
{
	if (commandType == "MC_AUTO_SHOT")
	{
		return "Weapon does not support automatic fire.";
	}
	if (commandType == "MC_AIMED_SHOT")
	{
		return "Weapon does not support aimed shot.";
	}
	return "Weapon does not support snap shot.";
}

static const char *mcFireInsufficientTuReason(const std::string &commandType)
{
	if (commandType == "MC_AUTO_SHOT")
	{
		return "Not enough time units for automatic fire.";
	}
	if (commandType == "MC_AIMED_SHOT")
	{
		return "Not enough time units for aimed shot.";
	}
	return "Not enough time units for snap shot.";
}
int g_lastExportedStateVersion = 0;
std::string g_boundSessionId;
std::string g_boundTacticalBattleId;

time_t g_inboxCachedMtime = 0;
std::chrono::steady_clock::time_point g_inboxLastPollTime = std::chrono::steady_clock::now();

bool g_loggedExecutorEnabled = false;
bool g_loggedExecutorDisabled = false;
bool g_loggedInboxWhileDisabled = false;
std::string g_lastLoggedRejectCommandId;
std::string g_lastLoggedRejectCode;
std::string g_lastLoggedDuplicateConflictCommandId;
std::string g_lastLoggedDuplicateIdentityConflictCommandId;
std::string g_lastLoggedTerminalCommandId;
CompanionCommandCore::CommandLifecycleStatus g_lastLoggedTerminalStatus =
	CompanionCommandCore::CMD_REJECTED;

static void writeResultFile(const std::string &resultPath, const std::string &json);

bool readTextFile(const std::string &path, std::string *out)
{
	std::ifstream in(path.c_str(), std::ios::in | std::ios::binary);
	if (!in)
	{
		return false;
	}
	std::ostringstream ss;
	ss << in.rdbuf();
	*out = ss.str();
	return true;
}

bool writeTextFile(const std::string &path, const std::string &content)
{
	std::ofstream out(path.c_str(), std::ios::out | std::ios::trunc | std::ios::binary);
	if (!out)
	{
		return false;
	}
	out << content;
	return static_cast<bool>(out);
}

bool commandFileMtime(const std::string &path, time_t *mtimeOut)
{
	if (mtimeOut == 0 || !CrossPlatform::fileExists(path))
	{
		return false;
	}
	struct stat info = {};
	if (stat(path.c_str(), &info) != 0)
	{
		return false;
	}
	*mtimeOut = info.st_mtime;
	return true;
}

bool commandFileExists(const std::string &path)
{
	return CrossPlatform::fileExists(path);
}

long msSince(const std::chrono::steady_clock::time_point &since)
{
	return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - since).count());
}

void logCommandDiagnostic(const std::string &message)
{
	Log(LOG_INFO) << "Companion command: " << message;
}

void logExecutorEnvironmentOnce()
{
	const bool enabled = CompanionSoldierOwnershipCore::isExecutorEnabledFromEnvironment();
	if (enabled && !g_loggedExecutorEnabled)
	{
		logCommandDiagnostic("executor enabled");
		g_loggedExecutorEnabled = true;
		g_loggedExecutorDisabled = false;
		g_loggedInboxWhileDisabled = false;
	}
	else if (!enabled && !g_loggedExecutorDisabled)
	{
		logCommandDiagnostic("executor disabled (OPENXCOM_COMPANION_COMMAND_EXECUTOR must be exactly 1)");
		g_loggedExecutorDisabled = true;
		g_loggedExecutorEnabled = false;
	}
}

void logInboxPresentWhileDisabledOnce(const std::string &commandPath)
{
	if (g_loggedInboxWhileDisabled || !commandFileExists(commandPath))
	{
		return;
	}
	logCommandDiagnostic("inbox file present while executor disabled");
	g_loggedInboxWhileDisabled = true;
}

void logRejectOnce(const std::string &commandId, const std::string &rejectCode)
{
	if (commandId == g_lastLoggedRejectCommandId && rejectCode == g_lastLoggedRejectCode)
	{
		return;
	}
	logCommandDiagnostic("rejected command_id=" + commandId.substr(0, 8) + "... code=" + rejectCode);
	g_lastLoggedRejectCommandId = commandId;
	g_lastLoggedRejectCode = rejectCode;
}

void logDuplicatePayloadConflictOnce(const std::string &commandId)
{
	if (commandId == g_lastLoggedDuplicateConflictCommandId)
	{
		return;
	}
	logCommandDiagnostic("duplicate inbox payload conflict command_id=" + commandId.substr(0, 8) +
		"... preserving prior tactical-result.json");
	g_lastLoggedDuplicateConflictCommandId = commandId;
}

void recordDuplicatePayloadConflict(
	const std::string &conflictPath,
	const std::string &commandId,
	const std::string &priorResultStatus,
	const std::string &observedInboxDigestHex,
	const std::string &storedInboxDigestHex)
{
	const std::string json = CompanionCommandRuntimeSupport::buildDuplicatePayloadConflictJson(
		commandId, priorResultStatus, observedInboxDigestHex, storedInboxDigestHex);
	writeTextFile(conflictPath, json);
}

void logDuplicateResultIdentityConflictOnce(const std::string &commandId)
{
	if (commandId == g_lastLoggedDuplicateIdentityConflictCommandId)
	{
		return;
	}
	logCommandDiagnostic("duplicate command result identity mismatch command_id=" + commandId.substr(0, 8) +
		"... preserving prior tactical-result.json");
	g_lastLoggedDuplicateIdentityConflictCommandId = commandId;
}

void recordDuplicateResultIdentityConflict(
	const std::string &conflictPath,
	const std::string &incomingCommandId,
	const std::string &conflictKind,
	const std::string &priorResultCommandId,
	const std::string &priorResultStatus,
	const std::string &observedInboxDigestHex)
{
	const std::string json = CompanionCommandRuntimeSupport::buildDuplicateResultIdentityConflictJson(
		incomingCommandId, conflictKind, priorResultCommandId, priorResultStatus, observedInboxDigestHex);
	writeTextFile(conflictPath, json);
}

void logMoveStartedOnce(const std::string &commandId, int actorUnitId)
{
	logCommandDiagnostic("MOVE started command_id=" + commandId.substr(0, 8) + "... actor=" + std::to_string(actorUnitId));
}

void logStandStartedOnce(const std::string &commandId, int actorUnitId)
{
	logCommandDiagnostic("STAND started command_id=" + commandId.substr(0, 8) + "... actor=" + std::to_string(actorUnitId));
}

void logKneelStartedOnce(const std::string &commandId, int actorUnitId)
{
	logCommandDiagnostic("KNEEL started command_id=" + commandId.substr(0, 8) + "... actor=" + std::to_string(actorUnitId));
}

void logTurnFaceStartedOnce(const std::string &commandId, int actorUnitId)
{
	logCommandDiagnostic("TURN_FACE started command_id=" + commandId.substr(0, 8) + "... actor=" + std::to_string(actorUnitId));
}

void logSnapShotStartedOnce(const std::string &commandId, int actorUnitId)
{
	logCommandDiagnostic("SNAP_SHOT started command_id=" + commandId.substr(0, 8) + "... actor=" + std::to_string(actorUnitId));
}

void logHwpFireStartedOnce(const std::string &commandId, int actorUnitId, const std::string &fireMode)
{
	logCommandDiagnostic("HWP_FIRE started command_id=" + commandId.substr(0, 8) + "... actor=" +
		std::to_string(actorUnitId) + " mode=" + fireMode);
}

void logTerminalOnce(const std::string &commandId, CompanionCommandCore::CommandLifecycleStatus status)
{
	if (commandId == g_lastLoggedTerminalCommandId && status == g_lastLoggedTerminalStatus)
	{
		return;
	}
	logCommandDiagnostic("terminal command_id=" + commandId.substr(0, 8) + "... status=" +
		CompanionCommandCore::lifecycleStatusToString(status));
	g_lastLoggedTerminalCommandId = commandId;
	g_lastLoggedTerminalStatus = status;
}

void logInboxDetectedOnce(const std::string &commandId)
{
	static std::string lastInboxId;
	if (commandId == lastInboxId)
	{
		return;
	}
	logCommandDiagnostic("inbox command_id=" + commandId.substr(0, 8) + "...");
	lastInboxId = commandId;
}

std::string snapshotDirectory()
{
	const char *snapshotPath = std::getenv(SNAPSHOT_ENV);
	if (snapshotPath == 0 || snapshotPath[0] == '\0')
	{
		return std::string();
	}
	return CompanionBriefingTestSupport::parentDirectoryOfSnapshotPath(snapshotPath);
}

std::string joinPath(const std::string &dir, const char *name)
{
#ifdef _WIN32
	const char sep = '\\';
#else
	const char sep = '/';
#endif
	if (dir.empty())
	{
		return std::string(name);
	}
	return dir + sep + name;
}

std::string buildResultJson(const std::string &commandType,
	const std::string &commandId,
	const std::string &sessionId,
	int turn,
	int actorUnitId,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	Position startPos,
	Position finalPos,
	int remainingTu,
	bool kneeled,
	bool destinationReached,
	const std::string &snapshotSha256,
	const std::string &inboxSha256)
{
	std::ostringstream json;
	json << "{\n"
	     << "  \"schema_version\": 1,\n"
	     << "  \"command_id\": \"" << commandId << "\",\n"
	     << "  \"command_type\": \"" << commandType << "\",\n"
	     << "  \"status\": \"" << CompanionCommandCore::lifecycleStatusToString(status) << "\",\n"
	     << "  \"session_id\": \"" << sessionId << "\",\n"
	     << "  \"turn\": " << turn << ",\n"
	     << "  \"actor_unit_id\": " << actorUnitId << ",\n";
	if (!publicReason.empty())
	{
		json << "  \"public_reason\": \"" << publicReason << "\",\n";
	}
	if (status == CompanionCommandCore::CMD_EXECUTING ||
	    status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"starting_position\": { \"x\": " << startPos.x
		     << ", \"y\": " << startPos.y << ", \"z\": " << startPos.z << " },\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"final_position\": { \"x\": " << finalPos.x
		     << ", \"y\": " << finalPos.y << ", \"z\": " << finalPos.z << " },\n"
	     << "  \"remaining_tu\": " << remainingTu << ",\n"
	     << "  \"kneeled\": " << (kneeled ? "true" : "false") << ",\n"
	     << "  \"destination_reached\": " << (destinationReached ? "true" : "false") << ",\n";
	}
	if (!snapshotSha256.empty())
	{
		json << "  \"snapshot_sha256\": \"" << snapshotSha256 << "\",\n";
	}
	if (!inboxSha256.empty())
	{
		json << "  \"inbox_sha256\": \"" << inboxSha256 << "\",\n";
	}
	json << "  \"completed_at\": \"engine-local\"\n"
	     << "}\n";
	return json.str();
}

static std::string applyResultJsonExtensions(
	std::string json,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &machineRejectCode,
	const CompanionTuVisibilityCore::TuAccountingFields *tuFields)
{
	if (status == CompanionCommandCore::CMD_REJECTED && !machineRejectCode.empty())
	{
		const std::string::size_type insertAt = json.rfind("  \"completed_at\"");
		if (insertAt != std::string::npos)
		{
			std::ostringstream extra;
			extra << "  \"reject_code\": \"" << machineRejectCode << "\",\n";
			json = json.substr(0, insertAt) + extra.str() + json.substr(insertAt);
		}
	}
	if (tuFields != 0)
	{
		CompanionTuVisibilityCore::insertTuAccountingIntoResultJson(json, *tuFields);
	}
	return json;
}

static CompanionTuVisibilityCore::TuAccountingFields tuFieldsForInsufficientReject(
	BattleUnit *actor,
	BattlescapeGame *game,
	int actionTuCost,
	const std::string &rejectCode)
{
	CompanionTuVisibilityCore::TuAccountingFields fields;
	if (rejectCode != "INSUFFICIENT_TU")
	{
		return fields;
	}
	if (actor != 0)
	{
		fields.timeUnitsAtValidation = actor->getTimeUnits();
	}
	if (actionTuCost >= 0)
	{
		fields.actionTuCost = actionTuCost;
	}
	fields.outcomeClass = CompanionTuVisibilityCore::classifyTuOutcome(actor, game, actionTuCost);
	fields.rejectionPhase = "preflight_validation";
	return fields;
}

static std::string insertMoveDiagnosticsFields(
	const std::string &baseJson,
	const CompanionCommandCore::WalkStopDiagnostics &diag,
	int remainingTu,
	int tuAtAcceptance,
	bool kneeledAtAccept,
	bool stillKneeled,
	bool noMovementProgress)
{
	std::string json = baseJson;
	const std::string::size_type insertAt = json.rfind("  \"completed_at\"");
	if (insertAt != std::string::npos && !diag.movementStopReason.empty())
	{
		std::ostringstream extra;
		extra << "  \"movement_stop_reason\": \"" << diag.movementStopReason << "\",\n";
		if (!diag.engineActionResult.empty())
		{
			extra << "  \"engine_action_result\": \"" << diag.engineActionResult << "\",\n";
		}
		json = json.substr(0, insertAt) + extra.str() + json.substr(insertAt);
	}
	if (diag.movementStopReason == "insufficient_time_units")
	{
		CompanionTuVisibilityCore::TuAccountingFields tu;
		if (remainingTu >= 0)
		{
			tu.timeUnitsRemaining = remainingTu;
		}
		if (tuAtAcceptance >= 0)
		{
			tu.timeUnitsAtAcceptance = tuAtAcceptance;
		}
		tu.rejectionPhase = "movement_complete";
		if (kneeledAtAccept && stillKneeled && noMovementProgress)
		{
			tu.standUpTuBeforeWalk = 8;
			tu.outcomeClass = "stand_before_move_insufficient";
			tu.observationNote =
				"MOVE accepted while kneeling; engine could not spend stand-up TU (8) before walking.";
		}
		else
		{
			tu.outcomeClass = "movement_exhaustion";
			tu.observationNote =
				"MOVE was accepted; TU ran out during walk animation. Not an INSUFFICIENT_TU preflight reject.";
		}
		CompanionTuVisibilityCore::insertTuAccountingIntoResultJson(json, tu);
	}
	return json;
}

static std::string insertHwpMoveFinalDirectionField(
	const std::string &json,
	const std::string &commandType,
	CompanionCommandCore::CommandLifecycleStatus status,
	int engineObservedDirection)
{
	if (commandType != "HWP_MOVE")
	{
		return json;
	}
	if (status != CompanionCommandCore::CMD_COMPLETED &&
	    status != CompanionCommandCore::CMD_INTERRUPTED)
	{
		return json;
	}
	if (engineObservedDirection < 0 || engineObservedDirection >= 8)
	{
		return json;
	}
	const std::string::size_type insertAt = json.rfind("  \"completed_at\"");
	if (insertAt == std::string::npos)
	{
		return json;
	}
	std::ostringstream extra;
	extra << "  \"final_direction\": " << engineObservedDirection << ",\n";
	return json.substr(0, insertAt) + extra.str() + json.substr(insertAt);
}

std::string buildMoveResultJson(const CompanionCommandCore::MoveCommandParsed &cmd,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	Position startPos,
	Position finalPos,
	int remainingTu,
	bool kneeled,
	bool destinationReached,
	const std::string &snapshotSha256,
	const std::string &inboxSha256,
	const CompanionCommandCore::WalkStopDiagnostics *stopDiagnostics = 0,
	int tuAtAcceptance = -1,
	bool kneeledAtAccept = false,
	bool noMovementProgress = false,
	int engineObservedDirection = -1)
{
	const std::string base = buildResultJson(cmd.commandType, cmd.commandId, cmd.sessionId, cmd.turn, cmd.actorUnitId,
		status, publicReason, startPos, finalPos, remainingTu, kneeled, destinationReached,
		snapshotSha256, inboxSha256);
	std::string json = stopDiagnostics == 0
		? base
		: insertMoveDiagnosticsFields(
			base, *stopDiagnostics, remainingTu, tuAtAcceptance, kneeledAtAccept, kneeled, noMovementProgress);
	return insertHwpMoveFinalDirectionField(json, cmd.commandType, status, engineObservedDirection);
}

std::string buildKneelResultJson(const CompanionCommandCore::KneelCommandParsed &cmd,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	Position pos,
	int remainingTu,
	bool kneeled,
	const std::string &snapshotSha256,
	const std::string &inboxSha256)
{
	return buildResultJson(cmd.commandType, cmd.commandId, cmd.sessionId, cmd.turn, cmd.actorUnitId,
		status, publicReason, pos, pos, remainingTu, kneeled, false, snapshotSha256, inboxSha256);
}

std::string buildTurnFaceResultJson(const CompanionCommandCore::TurnFaceCommandParsed &cmd,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	Position pos,
	int remainingTu,
	bool kneeled,
	const std::string &snapshotSha256,
	const std::string &inboxSha256,
	int tuSpent,
	int finalDirection)
{
	std::ostringstream json;
	const std::string resultCommandType = cmd.commandType.empty() ? "TURN_FACE" : cmd.commandType;
	json << "{\n"
	     << "  \"schema_version\": 1,\n"
	     << "  \"command_id\": \"" << cmd.commandId << "\",\n"
	     << "  \"command_type\": \"" << resultCommandType << "\",\n"
	     << "  \"status\": \"" << CompanionCommandCore::lifecycleStatusToString(status) << "\",\n"
	     << "  \"session_id\": \"" << cmd.sessionId << "\",\n"
	     << "  \"turn\": " << cmd.turn << ",\n"
	     << "  \"actor_unit_id\": " << cmd.actorUnitId << ",\n"
	     << "  \"target\": { \"x\": " << cmd.targetX << ", \"y\": " << cmd.targetY
	     << ", \"z\": " << cmd.targetZ << " },\n";
	if (!publicReason.empty())
	{
		json << "  \"public_reason\": \"" << publicReason << "\",\n";
	}
	if (status == CompanionCommandCore::CMD_EXECUTING ||
	    status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"starting_position\": { \"x\": " << pos.x
		     << ", \"y\": " << pos.y << ", \"z\": " << pos.z << " },\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"final_position\": { \"x\": " << pos.x
		     << ", \"y\": " << pos.y << ", \"z\": " << pos.z << " },\n"
		     << "  \"remaining_tu\": " << remainingTu << ",\n"
	     << "  \"kneeled\": " << (kneeled ? "true" : "false") << ",\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED && tuSpent >= 0)
	{
		json << "  \"tu_spent\": " << tuSpent << ",\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED && finalDirection >= 0 && finalDirection < 8)
	{
		json << "  \"final_direction\": " << finalDirection << ",\n";
	}
	if (!snapshotSha256.empty())
	{
		json << "  \"snapshot_sha256\": \"" << snapshotSha256 << "\",\n";
	}
	if (!inboxSha256.empty())
	{
		json << "  \"inbox_sha256\": \"" << inboxSha256 << "\",\n";
	}
	json << "  \"completed_at\": \"engine-local\"\n"
	     << "}\n";
	return json.str();
}

static void appendHwpTurnObservedFields(
	std::ostringstream &json,
	const Position &startPos,
	BattleUnit *actor,
	int tuSpent)
{
	if (actor == 0)
	{
		return;
	}
	const Position finalPos = actor->getPosition();
	json << "  \"starting_position\": { \"x\": " << startPos.x << ", \"y\": " << startPos.y
	     << ", \"z\": " << startPos.z << " },\n"
	     << "  \"final_position\": { \"x\": " << finalPos.x << ", \"y\": " << finalPos.y
	     << ", \"z\": " << finalPos.z << " },\n"
	     << "  \"remaining_tu\": " << actor->getTimeUnits() << ",\n";
	if (tuSpent >= 0)
	{
		json << "  \"tu_spent\": " << tuSpent << ",\n";
	}
	else
	{
		(void)tuSpent;
	}
	const int hullDir = actor->getDirection();
	if (hullDir >= 0 && hullDir < 8)
	{
		json << "  \"final_direction\": " << hullDir << ",\n";
	}
	if (actor->getTurretType() >= 0)
	{
		const int turretDir = actor->getTurretDirection();
		if (turretDir >= 0 && turretDir < 8)
		{
			json << "  \"final_turret_direction\": " << turretDir << ",\n";
		}
	}
}

std::string buildHwpTurnResultJson(
	const CompanionCommandCore::HwpTurnCommandParsed &cmd,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	const Position &startPos,
	BattleUnit *actor,
	int tuSpent,
	const std::string &snapshotSha256,
	const std::string &inboxSha256)
{
	std::ostringstream json;
	json << "{\n"
	     << "  \"schema_version\": 1,\n"
	     << "  \"command_id\": \"" << cmd.commandId << "\",\n"
	     << "  \"command_type\": \"HWP_TURN\",\n"
	     << "  \"status\": \"" << CompanionCommandCore::lifecycleStatusToString(status) << "\",\n"
	     << "  \"session_id\": \"" << cmd.sessionId << "\",\n"
	     << "  \"turn\": " << cmd.turn << ",\n"
	     << "  \"actor_unit_id\": " << cmd.actorUnitId << ",\n"
	     << "  \"turn_part\": \"" << cmd.turnPart << "\",\n"
	     << "  \"target\": { \"x\": " << cmd.targetX << ", \"y\": " << cmd.targetY
	     << ", \"z\": " << cmd.targetZ << " },\n";
	if (!publicReason.empty())
	{
		json << "  \"public_reason\": \"" << publicReason << "\",\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED ||
	    (status == CompanionCommandCore::CMD_REJECTED && actor != 0))
	{
		appendHwpTurnObservedFields(json, startPos, actor,
			tuSpent >= 0 ? tuSpent : -1);
	}
	if (!snapshotSha256.empty())
	{
		json << "  \"snapshot_sha256\": \"" << snapshotSha256 << "\",\n";
	}
	if (!inboxSha256.empty())
	{
		json << "  \"inbox_sha256\": \"" << inboxSha256 << "\",\n";
	}
	json << "  \"completed_at\": \"engine-local\"\n"
	     << "}\n";
	return json.str();
}

static void appendHwpFireAmmoFields(std::ostringstream &json, BattleItem *weapon, int ammoAtAcceptance)
{
	if (weapon == 0)
	{
		return;
	}
	if (!weapon->needsAmmo())
	{
		json << "  \"ammo_model\": \"energy\",\n";
		return;
	}
	const BattleItem *ammo = weapon->getAmmoItem();
	const int remaining = ammo != 0 ? ammo->getAmmoQuantity() : 0;
	json << "  \"ammo_model\": \"magazine\",\n"
	     << "  \"ammo_remaining\": " << remaining << ",\n";
	if (ammoAtAcceptance >= 0)
	{
		json << "  \"ammo_spent\": " << (ammoAtAcceptance - remaining) << ",\n";
	}
}

static void appendHwpFireObservedFields(
	std::ostringstream &json,
	const Position &startPos,
	BattleUnit *actor,
	BattleItem *weapon,
	int ammoAtAcceptance,
	int tuAtAcceptance,
	bool includeProjectileFlag,
	bool projectileLaunched)
{
	if (actor == 0)
	{
		return;
	}
	const Position finalPos = actor->getPosition();
	json << "  \"starting_position\": { \"x\": " << startPos.x << ", \"y\": " << startPos.y
	     << ", \"z\": " << startPos.z << " },\n"
	     << "  \"final_position\": { \"x\": " << finalPos.x << ", \"y\": " << finalPos.y
	     << ", \"z\": " << finalPos.z << " },\n"
	     << "  \"remaining_tu\": " << actor->getTimeUnits() << ",\n";
	if (tuAtAcceptance >= 0)
	{
		const int spent = tuAtAcceptance - actor->getTimeUnits();
		if (spent >= 0)
		{
			json << "  \"tu_spent\": " << spent << ",\n";
		}
	}
	const int hullDir = actor->getDirection();
	if (hullDir >= 0 && hullDir < 8)
	{
		json << "  \"final_direction\": " << hullDir << ",\n";
	}
	if (actor->getTurretType() >= 0)
	{
		const int turretDir = actor->getTurretDirection();
		if (turretDir >= 0 && turretDir < 8)
		{
			json << "  \"final_turret_direction\": " << turretDir << ",\n";
		}
	}
	appendHwpFireAmmoFields(json, weapon, ammoAtAcceptance);
	if (includeProjectileFlag)
	{
		json << "  \"projectile_launched\": " << (projectileLaunched ? "true" : "false") << ",\n";
	}
}

std::string buildHwpFireResultJson(
	const CompanionCommandCore::HwpFireCommandParsed &cmd,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	const Position &startPos,
	BattleUnit *actor,
	BattleItem *weapon,
	int ammoAtAcceptance,
	int tuAtAcceptance,
	bool projectileLaunched,
	const std::string &snapshotSha256,
	const std::string &inboxSha256)
{
	std::ostringstream json;
	json << "{\n"
	     << "  \"schema_version\": 1,\n"
	     << "  \"command_id\": \"" << cmd.commandId << "\",\n"
	     << "  \"command_type\": \"HWP_FIRE\",\n"
	     << "  \"status\": \"" << CompanionCommandCore::lifecycleStatusToString(status) << "\",\n"
	     << "  \"session_id\": \"" << cmd.sessionId << "\",\n"
	     << "  \"turn\": " << cmd.turn << ",\n"
	     << "  \"actor_unit_id\": " << cmd.actorUnitId << ",\n"
	     << "  \"fire_mode\": \"" << cmd.fireMode << "\",\n"
	     << "  \"target\": { \"x\": " << cmd.targetX << ", \"y\": " << cmd.targetY
	     << ", \"z\": " << cmd.targetZ << " },\n";
	if (!publicReason.empty())
	{
		json << "  \"public_reason\": \"" << publicReason << "\",\n";
	}
	json << "  \"weapon_battle_item_id\": " << cmd.weaponBattleItemId << ",\n";
	if (status == CompanionCommandCore::CMD_EXECUTING ||
	    status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		appendHwpFireObservedFields(json, startPos, actor, weapon, ammoAtAcceptance, tuAtAcceptance,
			status != CompanionCommandCore::CMD_EXECUTING, projectileLaunched);
	}
	else if (status == CompanionCommandCore::CMD_REJECTED && actor != 0)
	{
		appendHwpFireObservedFields(json, startPos, actor, weapon, -1, tuAtAcceptance, false, false);
	}
	if (!snapshotSha256.empty())
	{
		json << "  \"snapshot_sha256\": \"" << snapshotSha256 << "\",\n";
	}
	if (!inboxSha256.empty())
	{
		json << "  \"inbox_sha256\": \"" << inboxSha256 << "\",\n";
	}
	json << "  \"completed_at\": \"engine-local\"\n"
	     << "}\n";
	return json.str();
}

void rejectHwpFireCommand(
	const std::string &resultPath,
	const CompanionCommandCore::HwpFireCommandParsed &parsed,
	const std::string &reasonCode,
	const std::string &publicReason,
	const std::string &inboxSha256,
	const Position &startPos,
	BattleUnit *actor,
	BattleItem *weapon,
	int tuAtAcceptance,
	const CompanionTuVisibilityCore::TuAccountingFields *tuFields = 0)
{
	CompanionCommandCore::HwpFireCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "HWP_FIRE";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
		cmd.fireMode = "snap";
	}
	if (cmd.commandType.empty())
	{
		cmd.commandType = "HWP_FIRE";
	}
	std::string json = buildHwpFireResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, startPos, actor, weapon, -1, tuAtAcceptance,
		false, std::string(), inboxSha256);
	json = applyResultJsonExtensions(json, CompanionCommandCore::CMD_REJECTED, reasonCode, tuFields);
	writeResultFile(resultPath, json);
}

static CompanionCommandCore::GuidedLaunchCommandParsed guidedLaunchViewFromHwp(
	const CompanionCommandCore::HwpGuidedLaunchCommandParsed &hwp)
{
	CompanionCommandCore::GuidedLaunchCommandParsed view = {};
	view.commandId = hwp.commandId;
	view.commandType = hwp.commandType.empty() ? "HWP_GUIDED_LAUNCH" : hwp.commandType;
	view.actorUnitId = hwp.actorUnitId;
	view.waypoints = hwp.waypoints;
	view.activeHand = "STR_RIGHT_HAND";
	view.sessionId = hwp.sessionId;
	view.turn = hwp.turn;
	view.snapshotSha256 = hwp.snapshotSha256;
	view.stateVersion = hwp.stateVersion;
	return view;
}

std::string buildHwpGuidedLaunchResultJson(
	const CompanionCommandCore::HwpGuidedLaunchCommandParsed &cmd,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	const Position &startPos,
	BattleUnit *actor,
	BattleItem *weapon,
	int ammoAtAcceptance,
	int tuAtAcceptance,
	bool projectileLaunched,
	const std::string &snapshotSha256,
	const std::string &inboxSha256)
{
	std::ostringstream json;
	json << "{\n"
	     << "  \"schema_version\": 1,\n"
	     << "  \"command_id\": \"" << cmd.commandId << "\",\n"
	     << "  \"command_type\": \"HWP_GUIDED_LAUNCH\",\n"
	     << "  \"status\": \"" << CompanionCommandCore::lifecycleStatusToString(status) << "\",\n"
	     << "  \"session_id\": \"" << cmd.sessionId << "\",\n"
	     << "  \"turn\": " << cmd.turn << ",\n"
	     << "  \"actor_unit_id\": " << cmd.actorUnitId << ",\n"
	     << "  \"waypoint_count\": " << cmd.waypoints.size() << ",\n";
	if (!publicReason.empty())
	{
		json << "  \"public_reason\": \"" << publicReason << "\",\n";
	}
	json << "  \"weapon_battle_item_id\": " << cmd.weaponBattleItemId << ",\n";
	if (status == CompanionCommandCore::CMD_EXECUTING ||
	    status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		appendHwpFireObservedFields(json, startPos, actor, weapon, ammoAtAcceptance, tuAtAcceptance,
			status != CompanionCommandCore::CMD_EXECUTING, projectileLaunched);
	}
	if (!snapshotSha256.empty())
	{
		json << "  \"snapshot_sha256\": \"" << snapshotSha256 << "\",\n";
	}
	if (!inboxSha256.empty())
	{
		json << "  \"inbox_sha256\": \"" << inboxSha256 << "\",\n";
	}
	json << "  \"completed_at\": \"engine-local\"\n"
	     << "}\n";
	return json.str();
}

void rejectHwpGuidedLaunchCommand(
	const std::string &resultPath,
	const CompanionCommandCore::HwpGuidedLaunchCommandParsed &parsed,
	const std::string &reasonCode,
	const std::string &publicReason,
	const std::string &inboxSha256,
	const Position &startPos,
	BattleUnit *actor,
	BattleItem *weapon,
	int tuAtAcceptance)
{
	CompanionCommandCore::HwpGuidedLaunchCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "HWP_GUIDED_LAUNCH";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
	}
	const std::string json = buildHwpGuidedLaunchResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, startPos, actor, weapon, -1, tuAtAcceptance,
		false, std::string(), inboxSha256);
	writeResultFile(resultPath, json);
}

std::string buildSnapShotResultJson(const CompanionCommandCore::SnapShotCommandParsed &cmd,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	Position startPos,
	Position finalPos,
	int remainingTu,
	bool kneeled,
	const std::string &snapshotSha256,
	const std::string &inboxSha256)
{
	return buildResultJson(cmd.commandType, cmd.commandId, cmd.sessionId, cmd.turn, cmd.actorUnitId,
		status, publicReason, startPos, finalPos, remainingTu, kneeled, false, snapshotSha256, inboxSha256);
}

std::string buildPrimeResultJson(const CompanionCommandCore::PrimeCommandParsed &cmd,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	Position pos,
	int remainingTu,
	bool kneeled,
	const std::string &snapshotSha256,
	const std::string &inboxSha256)
{
	return buildResultJson(cmd.commandType, cmd.commandId, cmd.sessionId, cmd.turn, cmd.actorUnitId,
		status, publicReason, pos, pos, remainingTu, kneeled, false, snapshotSha256, inboxSha256);
}

std::string buildThrowResultJson(const CompanionCommandCore::ThrowCommandParsed &cmd,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	Position startPos,
	Position finalPos,
	int remainingTu,
	bool kneeled,
	const std::string &snapshotSha256,
	const std::string &inboxSha256)
{
	return buildResultJson(cmd.commandType, cmd.commandId, cmd.sessionId, cmd.turn, cmd.actorUnitId,
		status, publicReason, startPos, finalPos, remainingTu, kneeled, false, snapshotSha256, inboxSha256);
}

std::string buildGuidedLaunchResultJson(const CompanionCommandCore::GuidedLaunchCommandParsed &cmd,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	Position startPos,
	Position finalPos,
	int remainingTu,
	bool kneeled,
	const std::string &snapshotSha256,
	const std::string &inboxSha256)
{
	return buildResultJson(cmd.commandType, cmd.commandId, cmd.sessionId, cmd.turn, cmd.actorUnitId,
		status, publicReason, startPos, finalPos, remainingTu, kneeled, false, snapshotSha256, inboxSha256);
}

std::string buildReloadResultJson(const CompanionCommandCore::ReloadCommandParsed &cmd,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	Position pos,
	int remainingTu,
	bool kneeled,
	const std::string &snapshotSha256,
	const std::string &inboxSha256,
	int tuSpent)
{
	std::ostringstream json;
	json << "{\n"
	     << "  \"schema_version\": 1,\n"
	     << "  \"command_id\": \"" << cmd.commandId << "\",\n"
	     << "  \"command_type\": \"" << cmd.commandType << "\",\n"
	     << "  \"status\": \"" << CompanionCommandCore::lifecycleStatusToString(status) << "\",\n"
	     << "  \"session_id\": \"" << cmd.sessionId << "\",\n"
	     << "  \"turn\": " << cmd.turn << ",\n"
	     << "  \"actor_unit_id\": " << cmd.actorUnitId << ",\n"
	     << "  \"weapon_battle_item_id\": " << cmd.weaponBattleItemId << ",\n"
	     << "  \"ammo_battle_item_id\": " << cmd.ammoBattleItemId << ",\n";
	if (!publicReason.empty())
	{
		json << "  \"public_reason\": \"" << publicReason << "\",\n";
	}
	if (status == CompanionCommandCore::CMD_EXECUTING ||
	    status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"starting_position\": { \"x\": " << pos.x
		     << ", \"y\": " << pos.y << ", \"z\": " << pos.z << " },\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"final_position\": { \"x\": " << pos.x
		     << ", \"y\": " << pos.y << ", \"z\": " << pos.z << " },\n"
		     << "  \"remaining_tu\": " << remainingTu << ",\n"
		     << "  \"kneeled\": " << (kneeled ? "true" : "false") << ",\n"
		     << "  \"destination_reached\": false,\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED && tuSpent >= 0)
	{
		json << "  \"tu_spent\": " << tuSpent << ",\n";
	}
	if (!snapshotSha256.empty())
	{
		json << "  \"snapshot_sha256\": \"" << snapshotSha256 << "\",\n";
	}
	if (!inboxSha256.empty())
	{
		json << "  \"inbox_sha256\": \"" << inboxSha256 << "\",\n";
	}
	json << "  \"completed_at\": \"engine-local\"\n"
	     << "}\n";
	return json.str();
}

std::string buildUnloadResultJson(const CompanionCommandCore::UnloadCommandParsed &cmd,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	Position pos,
	int remainingTu,
	bool kneeled,
	const std::string &snapshotSha256,
	const std::string &inboxSha256,
	int tuSpent)
{
	std::ostringstream json;
	json << "{\n"
	     << "  \"schema_version\": 1,\n"
	     << "  \"command_id\": \"" << cmd.commandId << "\",\n"
	     << "  \"command_type\": \"" << cmd.commandType << "\",\n"
	     << "  \"status\": \"" << CompanionCommandCore::lifecycleStatusToString(status) << "\",\n"
	     << "  \"session_id\": \"" << cmd.sessionId << "\",\n"
	     << "  \"turn\": " << cmd.turn << ",\n"
	     << "  \"actor_unit_id\": " << cmd.actorUnitId << ",\n"
	     << "  \"weapon_battle_item_id\": " << cmd.weaponBattleItemId << ",\n"
	     << "  \"loaded_ammo_battle_item_id\": " << cmd.loadedAmmoBattleItemId << ",\n";
	if (!publicReason.empty())
	{
		json << "  \"public_reason\": \"" << publicReason << "\",\n";
	}
	if (status == CompanionCommandCore::CMD_EXECUTING ||
	    status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"starting_position\": { \"x\": " << pos.x
		     << ", \"y\": " << pos.y << ", \"z\": " << pos.z << " },\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"final_position\": { \"x\": " << pos.x
		     << ", \"y\": " << pos.y << ", \"z\": " << pos.z << " },\n"
		     << "  \"remaining_tu\": " << remainingTu << ",\n"
		     << "  \"kneeled\": " << (kneeled ? "true" : "false") << ",\n"
		     << "  \"destination_reached\": false,\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED && tuSpent >= 0)
	{
		json << "  \"tu_spent\": " << tuSpent << ",\n";
	}
	if (!snapshotSha256.empty())
	{
		json << "  \"snapshot_sha256\": \"" << snapshotSha256 << "\",\n";
	}
	if (!inboxSha256.empty())
	{
		json << "  \"inbox_sha256\": \"" << inboxSha256 << "\",\n";
	}
	json << "  \"completed_at\": \"engine-local\"\n"
	     << "}\n";
	return json.str();
}

std::string buildInventoryMoveResultJson(const CompanionCommandCore::InventoryMoveCommandParsed &cmd,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	Position pos,
	int remainingTu,
	bool kneeled,
	const std::string &snapshotSha256,
	const std::string &inboxSha256,
	int tuSpent)
{
	std::ostringstream json;
	json << "{\n"
	     << "  \"schema_version\": 1,\n"
	     << "  \"command_id\": \"" << cmd.commandId << "\",\n"
	     << "  \"command_type\": \"" << cmd.commandType << "\",\n"
	     << "  \"status\": \"" << CompanionCommandCore::lifecycleStatusToString(status) << "\",\n"
	     << "  \"session_id\": \"" << cmd.sessionId << "\",\n"
	     << "  \"turn\": " << cmd.turn << ",\n"
	     << "  \"actor_unit_id\": " << cmd.actorUnitId << ",\n"
	     << "  \"item_battle_item_id\": " << cmd.itemBattleItemId << ",\n"
	     << "  \"source_slot\": \"" << cmd.sourceSlot << "\",\n"
	     << "  \"destination_slot\": \"" << cmd.destinationSlot << "\",\n"
	     << "  \"destination_x\": " << cmd.destinationX << ",\n"
	     << "  \"destination_y\": " << cmd.destinationY << ",\n";
	if (!publicReason.empty())
	{
		json << "  \"public_reason\": \"" << publicReason << "\",\n";
	}
	if (status == CompanionCommandCore::CMD_EXECUTING ||
	    status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"starting_position\": { \"x\": " << pos.x
		     << ", \"y\": " << pos.y << ", \"z\": " << pos.z << " },\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"final_position\": { \"x\": " << pos.x
		     << ", \"y\": " << pos.y << ", \"z\": " << pos.z << " },\n"
		     << "  \"remaining_tu\": " << remainingTu << ",\n"
		     << "  \"kneeled\": " << (kneeled ? "true" : "false") << ",\n"
		     << "  \"destination_reached\": false,\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED && tuSpent >= 0)
	{
		json << "  \"tu_spent\": " << tuSpent << ",\n";
	}
	if (!snapshotSha256.empty())
	{
		json << "  \"snapshot_sha256\": \"" << snapshotSha256 << "\",\n";
	}
	if (!inboxSha256.empty())
	{
		json << "  \"inbox_sha256\": \"" << inboxSha256 << "\",\n";
	}
	json << "  \"completed_at\": \"engine-local\"\n"
	     << "}\n";
	return json.str();
}

std::string buildPickupResultJson(const CompanionCommandCore::PickupCommandParsed &cmd,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	Position pos,
	int remainingTu,
	bool kneeled,
	const std::string &snapshotSha256,
	const std::string &inboxSha256,
	int tuSpent)
{
	std::ostringstream json;
	json << "{\n"
	     << "  \"schema_version\": 1,\n"
	     << "  \"command_id\": \"" << cmd.commandId << "\",\n"
	     << "  \"command_type\": \"" << cmd.commandType << "\",\n"
	     << "  \"status\": \"" << CompanionCommandCore::lifecycleStatusToString(status) << "\",\n"
	     << "  \"session_id\": \"" << cmd.sessionId << "\",\n"
	     << "  \"turn\": " << cmd.turn << ",\n"
	     << "  \"actor_unit_id\": " << cmd.actorUnitId << ",\n"
	     << "  \"item_battle_item_id\": " << cmd.itemBattleItemId << ",\n"
	     << "  \"ground_position\": { \"x\": " << cmd.groundX
	     << ", \"y\": " << cmd.groundY << ", \"z\": " << cmd.groundZ << " },\n"
	     << "  \"destination_slot\": \"" << cmd.destinationSlot << "\",\n"
	     << "  \"destination_x\": " << cmd.destinationX << ",\n"
	     << "  \"destination_y\": " << cmd.destinationY << ",\n";
	if (!publicReason.empty())
	{
		json << "  \"public_reason\": \"" << publicReason << "\",\n";
	}
	if (status == CompanionCommandCore::CMD_EXECUTING ||
	    status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"starting_position\": { \"x\": " << pos.x
		     << ", \"y\": " << pos.y << ", \"z\": " << pos.z << " },\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"final_position\": { \"x\": " << pos.x
		     << ", \"y\": " << pos.y << ", \"z\": " << pos.z << " },\n"
		     << "  \"remaining_tu\": " << remainingTu << ",\n"
		     << "  \"kneeled\": " << (kneeled ? "true" : "false") << ",\n"
		     << "  \"destination_reached\": false,\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED && tuSpent >= 0)
	{
		json << "  \"tu_spent\": " << tuSpent << ",\n";
	}
	if (!snapshotSha256.empty())
	{
		json << "  \"snapshot_sha256\": \"" << snapshotSha256 << "\",\n";
	}
	if (!inboxSha256.empty())
	{
		json << "  \"inbox_sha256\": \"" << inboxSha256 << "\",\n";
	}
	json << "  \"completed_at\": \"engine-local\"\n"
	     << "}\n";
	return json.str();
}

std::string buildDropResultJson(const CompanionCommandCore::DropCommandParsed &cmd,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	Position pos,
	int remainingTu,
	bool kneeled,
	const std::string &snapshotSha256,
	const std::string &inboxSha256,
	int tuSpent,
	const CompanionDropGroundPlacementCore::GroundPlacementEvidence *groundPlacement)
{
	std::ostringstream json;
	json << "{\n"
	     << "  \"schema_version\": 1,\n"
	     << "  \"command_id\": \"" << cmd.commandId << "\",\n"
	     << "  \"command_type\": \"" << cmd.commandType << "\",\n"
	     << "  \"status\": \"" << CompanionCommandCore::lifecycleStatusToString(status) << "\",\n"
	     << "  \"session_id\": \"" << cmd.sessionId << "\",\n"
	     << "  \"turn\": " << cmd.turn << ",\n"
	     << "  \"actor_unit_id\": " << cmd.actorUnitId << ",\n"
	     << "  \"item_battle_item_id\": " << cmd.itemBattleItemId << ",\n"
	     << "  \"source_slot\": \"" << cmd.sourceSlot << "\",\n";
	if (cmd.sourceCoordsGuard)
	{
		json << "  \"source_x\": " << cmd.sourceX << ",\n"
		     << "  \"source_y\": " << cmd.sourceY << ",\n";
	}
	if (!publicReason.empty())
	{
		json << "  \"public_reason\": \"" << publicReason << "\",\n";
	}
	if (status == CompanionCommandCore::CMD_EXECUTING ||
	    status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"starting_position\": { \"x\": " << pos.x
		     << ", \"y\": " << pos.y << ", \"z\": " << pos.z << " },\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"final_position\": { \"x\": " << pos.x
		     << ", \"y\": " << pos.y << ", \"z\": " << pos.z << " },\n"
		     << "  \"remaining_tu\": " << remainingTu << ",\n"
		     << "  \"kneeled\": " << (kneeled ? "true" : "false") << ",\n"
		     << "  \"destination_reached\": false,\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED && tuSpent >= 0)
	{
		json << "  \"tu_spent\": " << tuSpent << ",\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED
	    && groundPlacement != 0 && groundPlacement->present)
	{
		CompanionDropGroundPlacementCore::appendGroundPlacementJson(json, *groundPlacement);
	}
	if (!snapshotSha256.empty())
	{
		json << "  \"snapshot_sha256\": \"" << snapshotSha256 << "\",\n";
	}
	if (!inboxSha256.empty())
	{
		json << "  \"inbox_sha256\": \"" << inboxSha256 << "\",\n";
	}
	json << "  \"completed_at\": \"engine-local\"\n"
	     << "}\n";
	return json.str();
}

void rejectReloadCommand(const std::string &resultPath, const CompanionCommandCore::ReloadCommandParsed &parsed,
	const std::string &reasonCode, const std::string &publicReason, const std::string &inboxSha256)
{
	CompanionCommandCore::ReloadCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "RELOAD";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
		cmd.weaponBattleItemId = 0;
		cmd.ammoBattleItemId = 0;
	}
	if (cmd.commandType.empty())
	{
		cmd.commandType = "RELOAD";
	}
	std::string json = buildReloadResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, Position(0, 0, 0), 0, false,
		std::string(), inboxSha256, -1);
	json = applyResultJsonExtensions(json, CompanionCommandCore::CMD_REJECTED, reasonCode, 0);
	writeResultFile(resultPath, json);
}

void rejectUnloadCommand(const std::string &resultPath, const CompanionCommandCore::UnloadCommandParsed &parsed,
	const std::string &reasonCode, const std::string &publicReason, const std::string &inboxSha256)
{
	CompanionCommandCore::UnloadCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "UNLOAD";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
		cmd.weaponBattleItemId = 0;
		cmd.loadedAmmoBattleItemId = 0;
	}
	if (cmd.commandType.empty())
	{
		cmd.commandType = "UNLOAD";
	}
	std::string json = buildUnloadResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, Position(0, 0, 0), 0, false,
		std::string(), inboxSha256, -1);
	json = applyResultJsonExtensions(json, CompanionCommandCore::CMD_REJECTED, reasonCode, 0);
	writeResultFile(resultPath, json);
}

BattleUnit *findUnitById(SavedBattleGame *battle, int unitId)
{
	if (battle == 0)
	{
		return 0;
	}
	for (std::vector<BattleUnit*>::iterator i = battle->getUnits()->begin(); i != battle->getUnits()->end(); ++i)
	{
		if ((*i)->getId() == unitId)
		{
			return *i;
		}
	}
	return 0;
}

bool journalContainsCommandId(const std::string &journalJson, const std::string &commandId)
{
	return CompanionCommandJournalCore::journalJsonContainsCommandId(journalJson, commandId);
}

/// Stage 4 revision 4: the claim log records every consumed id when it is claimed. The legacy
/// journal is no longer rewritten per command (it stays the migration source and rollback target).
void appendJournalEntry(const std::string &journalPath, const std::string &commandId)
{
	(void)journalPath;
	(void)commandId;
}

void rejectCommand(const std::string &resultPath, const CompanionCommandCore::MoveCommandParsed &parsed,
	const std::string &reasonCode, const std::string &publicReason, const std::string &inboxSha256,
	const CompanionTuVisibilityCore::TuAccountingFields *tuFields = 0)
{
	CompanionCommandCore::MoveCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "MOVE";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
	}
	if (cmd.commandType.empty())
	{
		cmd.commandType = "MOVE";
	}
	std::string json = buildMoveResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, Position(0, 0, 0), Position(0, 0, 0), 0, false, false, std::string(), inboxSha256);
	json = applyResultJsonExtensions(json, CompanionCommandCore::CMD_REJECTED, reasonCode, tuFields);
	writeResultFile(resultPath, json);
}

void rejectStandCommand(const std::string &resultPath, const CompanionCommandCore::StandCommandParsed &parsed,
	const std::string &reasonCode, const std::string &publicReason, const std::string &inboxSha256,
	const CompanionTuVisibilityCore::TuAccountingFields *tuFields = 0)
{
	CompanionCommandCore::StandCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "STAND";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
	}
	if (cmd.commandType.empty())
	{
		cmd.commandType = "STAND";
	}
	std::string json = buildKneelResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, Position(0, 0, 0), 0, false, std::string(), inboxSha256);
	json = applyResultJsonExtensions(json, CompanionCommandCore::CMD_REJECTED, reasonCode, tuFields);
	writeResultFile(resultPath, json);
}

void rejectHwpTurnCommand(
	const std::string &resultPath,
	const CompanionCommandCore::HwpTurnCommandParsed &parsed,
	const std::string &reasonCode,
	const std::string &publicReason,
	const std::string &inboxSha256,
	const Position &startPos,
	BattleUnit *actor,
	int tuSpentObserved,
	const CompanionTuVisibilityCore::TuAccountingFields *tuFields = 0)
{
	CompanionCommandCore::HwpTurnCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "HWP_TURN";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
		cmd.turnPart = "body";
	}
	if (cmd.commandType.empty())
	{
		cmd.commandType = "HWP_TURN";
	}
	std::string json = buildHwpTurnResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, startPos, actor, tuSpentObserved, std::string(), inboxSha256);
	json = applyResultJsonExtensions(json, CompanionCommandCore::CMD_REJECTED, reasonCode, tuFields);
	writeResultFile(resultPath, json);
}

void rejectTurnFaceCommand(const std::string &resultPath, const CompanionCommandCore::TurnFaceCommandParsed &parsed,
	const std::string &reasonCode, const std::string &publicReason, const std::string &inboxSha256,
	const CompanionTuVisibilityCore::TuAccountingFields *tuFields = 0)
{
	CompanionCommandCore::TurnFaceCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "TURN_FACE";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
	}
	if (cmd.commandType.empty())
	{
		cmd.commandType = "TURN_FACE";
	}
	std::string json = buildTurnFaceResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, Position(0, 0, 0), 0, false,
		std::string(), inboxSha256, -1, -1);
	json = applyResultJsonExtensions(json, CompanionCommandCore::CMD_REJECTED, reasonCode, tuFields);
	writeResultFile(resultPath, json);
}

void rejectKneelCommand(const std::string &resultPath, const CompanionCommandCore::KneelCommandParsed &parsed,
	const std::string &reasonCode, const std::string &publicReason, const std::string &inboxSha256,
	const CompanionTuVisibilityCore::TuAccountingFields *tuFields = 0)
{
	CompanionCommandCore::KneelCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "KNEEL";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
	}
	if (cmd.commandType.empty())
	{
		cmd.commandType = "KNEEL";
	}
	std::string json = buildKneelResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, Position(0, 0, 0), 0, false, std::string(), inboxSha256);
	json = applyResultJsonExtensions(json, CompanionCommandCore::CMD_REJECTED, reasonCode, tuFields);
	writeResultFile(resultPath, json);
}

void rejectSnapShotCommand(const std::string &resultPath, const CompanionCommandCore::SnapShotCommandParsed &parsed,
	const std::string &reasonCode, const std::string &publicReason, const std::string &inboxSha256,
	const CompanionTuVisibilityCore::TuAccountingFields *tuFields = 0)
{
	CompanionCommandCore::SnapShotCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "SNAP_SHOT";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
	}
	if (cmd.commandType.empty())
	{
		cmd.commandType = "SNAP_SHOT";
	}
	std::string json = buildSnapShotResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, Position(0, 0, 0), Position(0, 0, 0), 0, false,
		std::string(), inboxSha256);
	json = applyResultJsonExtensions(json, CompanionCommandCore::CMD_REJECTED, reasonCode, tuFields);
	writeResultFile(resultPath, json);
}

void rejectPrimeCommand(const std::string &resultPath, const CompanionCommandCore::PrimeCommandParsed &parsed,
	const std::string &reasonCode, const std::string &publicReason, const std::string &inboxSha256,
	const CompanionTuVisibilityCore::TuAccountingFields *tuFields = 0)
{
	CompanionCommandCore::PrimeCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "PRIME";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
	}
	if (cmd.commandType.empty())
	{
		cmd.commandType = "PRIME";
	}
	std::string json = buildPrimeResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, Position(0, 0, 0), 0, false,
		std::string(), inboxSha256);
	json = applyResultJsonExtensions(json, CompanionCommandCore::CMD_REJECTED, reasonCode, tuFields);
	writeResultFile(resultPath, json);
}

void rejectThrowCommand(const std::string &resultPath, const CompanionCommandCore::ThrowCommandParsed &parsed,
	const std::string &reasonCode, const std::string &publicReason, const std::string &inboxSha256)
{
	CompanionCommandCore::ThrowCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "THROW";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
	}
	if (cmd.commandType.empty())
	{
		cmd.commandType = "THROW";
	}
	const std::string json = buildThrowResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, Position(0, 0, 0), Position(0, 0, 0), 0, false,
		std::string(), inboxSha256);
	writeResultFile(resultPath, json);
}

void rejectGuidedLaunchCommand(const std::string &resultPath,
	const CompanionCommandCore::GuidedLaunchCommandParsed &parsed,
	const std::string &reasonCode,
	const std::string &publicReason,
	const std::string &inboxSha256)
{
	CompanionCommandCore::GuidedLaunchCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "GUIDED_LAUNCH";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
	}
	if (cmd.commandType.empty())
	{
		cmd.commandType = "GUIDED_LAUNCH";
	}
	const std::string json = buildGuidedLaunchResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, Position(0, 0, 0), Position(0, 0, 0), 0, false,
		std::string(), inboxSha256);
	writeResultFile(resultPath, json);
}

void rejectInventoryMoveCommand(const std::string &resultPath,
	const CompanionCommandCore::InventoryMoveCommandParsed &parsed,
	const std::string &reasonCode, const std::string &publicReason, const std::string &inboxSha256)
{
	CompanionCommandCore::InventoryMoveCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "INVENTORY_MOVE";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
		cmd.itemBattleItemId = 0;
		cmd.sourceSlot.clear();
		cmd.destinationSlot.clear();
		cmd.destinationX = 0;
		cmd.destinationY = 0;
	}
	if (cmd.commandType.empty())
	{
		cmd.commandType = "INVENTORY_MOVE";
	}
	const std::string json = buildInventoryMoveResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, Position(0, 0, 0), 0, false,
		std::string(), inboxSha256, -1);
	writeResultFile(resultPath, json);
}

void rejectPickupCommand(const std::string &resultPath,
	const CompanionCommandCore::PickupCommandParsed &parsed,
	const std::string &reasonCode, const std::string &publicReason, const std::string &inboxSha256)
{
	CompanionCommandCore::PickupCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "PICKUP";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
		cmd.itemBattleItemId = 0;
		cmd.destinationSlot.clear();
		cmd.destinationX = 0;
		cmd.destinationY = 0;
		cmd.groundX = 0;
		cmd.groundY = 0;
		cmd.groundZ = 0;
	}
	if (cmd.commandType.empty())
	{
		cmd.commandType = "PICKUP";
	}
	const std::string json = buildPickupResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, Position(0, 0, 0), 0, false,
		std::string(), inboxSha256, -1);
	writeResultFile(resultPath, json);
}

std::string buildMedikitResultJson(const CompanionCommandCore::MedikitCommandParsed &cmd,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	Position pos,
	int remainingTu,
	bool kneeled,
	const std::string &snapshotSha256,
	const std::string &inboxSha256,
	int tuSpent,
	bool includeTargetRevived,
	bool targetRevived)
{
	std::ostringstream json;
	json << "{\n"
	     << "  \"schema_version\": 1,\n"
	     << "  \"command_id\": \"" << cmd.commandId << "\",\n"
	     << "  \"command_type\": \"" << cmd.commandType << "\",\n"
	     << "  \"status\": \"" << CompanionCommandCore::lifecycleStatusToString(status) << "\",\n"
	     << "  \"session_id\": \"" << cmd.sessionId << "\",\n"
	     << "  \"turn\": " << cmd.turn << ",\n"
	     << "  \"actor_unit_id\": " << cmd.actorUnitId << ",\n"
	     << "  \"medikit_battle_item_id\": " << cmd.medikitBattleItemId << ",\n"
	     << "  \"active_hand\": \"" << cmd.activeHand << "\",\n"
	     << "  \"target_unit_id\": " << cmd.targetUnitId << ",\n";
	if (cmd.commandType == "HEAL" && cmd.bodyPart >= 0)
	{
		json << "  \"body_part\": " << cmd.bodyPart << ",\n";
	}
	if (!publicReason.empty())
	{
		json << "  \"public_reason\": \"" << publicReason << "\",\n";
	}
	if (status == CompanionCommandCore::CMD_EXECUTING ||
	    status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"starting_position\": { \"x\": " << pos.x
		     << ", \"y\": " << pos.y << ", \"z\": " << pos.z << " },\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"final_position\": { \"x\": " << pos.x
		     << ", \"y\": " << pos.y << ", \"z\": " << pos.z << " },\n"
		     << "  \"remaining_tu\": " << remainingTu << ",\n"
		     << "  \"kneeled\": " << (kneeled ? "true" : "false") << ",\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED && tuSpent >= 0)
	{
		json << "  \"tu_spent\": " << tuSpent << ",\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED && includeTargetRevived)
	{
		json << "  \"target_revived\": " << (targetRevived ? "true" : "false") << ",\n";
	}
	if (!snapshotSha256.empty())
	{
		json << "  \"snapshot_sha256\": \"" << snapshotSha256 << "\",\n";
	}
	if (!inboxSha256.empty())
	{
		json << "  \"inbox_sha256\": \"" << inboxSha256 << "\",\n";
	}
	json << "  \"completed_at\": \"engine-local\"\n"
	     << "}\n";
	return json.str();
}

void rejectMedikitCommand(const std::string &resultPath, const CompanionCommandCore::MedikitCommandParsed &parsed,
	const std::string &reasonCode, const std::string &publicReason, const std::string &inboxSha256)
{
	CompanionCommandCore::MedikitCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "HEAL";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
		cmd.medikitBattleItemId = 0;
		cmd.targetUnitId = 0;
		cmd.activeHand = "STR_RIGHT_HAND";
		cmd.bodyPart = -1;
	}
	if (cmd.commandType.empty())
	{
		cmd.commandType = "HEAL";
	}
	const std::string json = buildMedikitResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, Position(0, 0, 0), 0, false,
		std::string(), inboxSha256, -1, false, false);
	writeResultFile(resultPath, json);
}

std::string buildPsiPanicResultJson(const CompanionCommandCore::PsiPanicCommandParsed &cmd,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	Position pos,
	int remainingTu,
	bool kneeled,
	const std::string &snapshotSha256,
	const std::string &inboxSha256,
	int tuSpent)
{
	std::ostringstream json;
	json << "{\n"
	     << "  \"schema_version\": 1,\n"
	     << "  \"command_id\": \"" << cmd.commandId << "\",\n"
	     << "  \"command_type\": \"PSI_PANIC\",\n"
	     << "  \"status\": \"" << CompanionCommandCore::lifecycleStatusToString(status) << "\",\n"
	     << "  \"session_id\": \"" << cmd.sessionId << "\",\n"
	     << "  \"turn\": " << cmd.turn << ",\n"
	     << "  \"actor_unit_id\": " << cmd.actorUnitId << ",\n"
	     << "  \"psi_amp_battle_item_id\": " << cmd.psiAmpBattleItemId << ",\n"
	     << "  \"active_hand\": \"" << cmd.activeHand << "\",\n"
	     << "  \"target_unit_id\": " << cmd.targetUnitId << ",\n";
	if (!publicReason.empty())
	{
		json << "  \"public_reason\": \"" << publicReason << "\",\n";
	}
	if (status == CompanionCommandCore::CMD_EXECUTING ||
	    status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"starting_position\": { \"x\": " << pos.x
		     << ", \"y\": " << pos.y << ", \"z\": " << pos.z << " },\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"final_position\": { \"x\": " << pos.x
		     << ", \"y\": " << pos.y << ", \"z\": " << pos.z << " },\n"
		     << "  \"remaining_tu\": " << remainingTu << ",\n"
	     << "  \"kneeled\": " << (kneeled ? "true" : "false") << ",\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED && tuSpent >= 0)
	{
		json << "  \"tu_spent\": " << tuSpent << ",\n";
	}
	if (!snapshotSha256.empty())
	{
		json << "  \"snapshot_sha256\": \"" << snapshotSha256 << "\",\n";
	}
	if (!inboxSha256.empty())
	{
		json << "  \"inbox_sha256\": \"" << inboxSha256 << "\",\n";
	}
	json << "  \"completed_at\": \"engine-local\"\n"
	     << "}\n";
	return json.str();
}

void rejectPsiPanicCommand(const std::string &resultPath, const CompanionCommandCore::PsiPanicCommandParsed &parsed,
	const std::string &reasonCode, const std::string &publicReason, const std::string &inboxSha256)
{
	CompanionCommandCore::PsiPanicCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "PSI_PANIC";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
		cmd.psiAmpBattleItemId = 0;
		cmd.targetUnitId = 0;
		cmd.activeHand = "STR_RIGHT_HAND";
	}
	if (cmd.commandType.empty())
	{
		cmd.commandType = "PSI_PANIC";
	}
	const std::string json = buildPsiPanicResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, Position(0, 0, 0), 0, false,
		std::string(), inboxSha256, -1);
	writeResultFile(resultPath, json);
}

std::string buildPsiMindControlResultJson(const CompanionCommandCore::PsiMindControlCommandParsed &cmd,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	Position pos,
	int remainingTu,
	bool kneeled,
	const std::string &snapshotSha256,
	const std::string &inboxSha256,
	int tuSpent)
{
	std::ostringstream json;
	json << "{\n"
	     << "  \"schema_version\": 1,\n"
	     << "  \"command_id\": \"" << cmd.commandId << "\",\n"
	     << "  \"command_type\": \"PSI_MIND_CONTROL\",\n"
	     << "  \"status\": \"" << CompanionCommandCore::lifecycleStatusToString(status) << "\",\n"
	     << "  \"session_id\": \"" << cmd.sessionId << "\",\n"
	     << "  \"turn\": " << cmd.turn << ",\n"
	     << "  \"actor_unit_id\": " << cmd.actorUnitId << ",\n"
	     << "  \"psi_amp_battle_item_id\": " << cmd.psiAmpBattleItemId << ",\n"
	     << "  \"active_hand\": \"" << cmd.activeHand << "\",\n"
	     << "  \"target_unit_id\": " << cmd.targetUnitId << ",\n";
	if (!publicReason.empty())
	{
		json << "  \"public_reason\": \"" << publicReason << "\",\n";
	}
	if (status == CompanionCommandCore::CMD_EXECUTING ||
	    status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"starting_position\": { \"x\": " << pos.x
		     << ", \"y\": " << pos.y << ", \"z\": " << pos.z << " },\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"final_position\": { \"x\": " << pos.x
		     << ", \"y\": " << pos.y << ", \"z\": " << pos.z << " },\n"
		     << "  \"remaining_tu\": " << remainingTu << ",\n"
	     << "  \"kneeled\": " << (kneeled ? "true" : "false") << ",\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED && tuSpent >= 0)
	{
		json << "  \"tu_spent\": " << tuSpent << ",\n";
	}
	if (!snapshotSha256.empty())
	{
		json << "  \"snapshot_sha256\": \"" << snapshotSha256 << "\",\n";
	}
	if (!inboxSha256.empty())
	{
		json << "  \"inbox_sha256\": \"" << inboxSha256 << "\",\n";
	}
	json << "  \"completed_at\": \"engine-local\"\n"
	     << "}\n";
	return json.str();
}

void rejectPsiMindControlCommand(const std::string &resultPath,
	const CompanionCommandCore::PsiMindControlCommandParsed &parsed,
	const std::string &reasonCode, const std::string &publicReason, const std::string &inboxSha256)
{
	CompanionCommandCore::PsiMindControlCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "PSI_MIND_CONTROL";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
		cmd.psiAmpBattleItemId = 0;
		cmd.targetUnitId = 0;
		cmd.activeHand = "STR_RIGHT_HAND";
	}
	if (cmd.commandType.empty())
	{
		cmd.commandType = "PSI_MIND_CONTROL";
	}
	const std::string json = buildPsiMindControlResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, Position(0, 0, 0), 0, false,
		std::string(), inboxSha256, -1);
	writeResultFile(resultPath, json);
}

std::string buildMindProbeUseResultJson(const CompanionCommandCore::MindProbeUseCommandParsed &cmd,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	Position pos,
	int remainingTu,
	bool kneeled,
	const std::string &snapshotSha256,
	const std::string &inboxSha256,
	int tuSpent)
{
	std::ostringstream json;
	json << "{\n"
	     << "  \"schema_version\": 1,\n"
	     << "  \"command_id\": \"" << cmd.commandId << "\",\n"
	     << "  \"command_type\": \"MIND_PROBE_USE\",\n"
	     << "  \"status\": \"" << CompanionCommandCore::lifecycleStatusToString(status) << "\",\n"
	     << "  \"session_id\": \"" << cmd.sessionId << "\",\n"
	     << "  \"turn\": " << cmd.turn << ",\n"
	     << "  \"actor_unit_id\": " << cmd.actorUnitId << ",\n"
	     << "  \"mind_probe_battle_item_id\": " << cmd.mindProbeBattleItemId << ",\n"
	     << "  \"active_hand\": \"" << cmd.activeHand << "\",\n"
	     << "  \"target_unit_id\": " << cmd.targetUnitId << ",\n";
	if (!publicReason.empty())
	{
		json << "  \"public_reason\": \"" << publicReason << "\",\n";
	}
	if (status == CompanionCommandCore::CMD_EXECUTING ||
	    status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"starting_position\": { \"x\": " << pos.x
		     << ", \"y\": " << pos.y << ", \"z\": " << pos.z << " },\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"final_position\": { \"x\": " << pos.x
		     << ", \"y\": " << pos.y << ", \"z\": " << pos.z << " },\n"
		     << "  \"remaining_tu\": " << remainingTu << ",\n"
	     << "  \"kneeled\": " << (kneeled ? "true" : "false") << ",\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED && tuSpent >= 0)
	{
		json << "  \"tu_spent\": " << tuSpent << ",\n";
	}
	if (!snapshotSha256.empty())
	{
		json << "  \"snapshot_sha256\": \"" << snapshotSha256 << "\",\n";
	}
	if (!inboxSha256.empty())
	{
		json << "  \"inbox_sha256\": \"" << inboxSha256 << "\",\n";
	}
	json << "  \"completed_at\": \"engine-local\"\n"
	     << "}\n";
	return json.str();
}

void rejectMindProbeUseCommand(const std::string &resultPath, const CompanionCommandCore::MindProbeUseCommandParsed &parsed,
	const std::string &reasonCode, const std::string &publicReason, const std::string &inboxSha256)
{
	CompanionCommandCore::MindProbeUseCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "MIND_PROBE_USE";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
		cmd.mindProbeBattleItemId = 0;
		cmd.targetUnitId = 0;
		cmd.activeHand = "STR_RIGHT_HAND";
	}
	if (cmd.commandType.empty())
	{
		cmd.commandType = "MIND_PROBE_USE";
	}
	const std::string json = buildMindProbeUseResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, Position(0, 0, 0), 0, false,
		std::string(), inboxSha256, -1);
	writeResultFile(resultPath, json);
}

std::string buildMeleeAttackResultJson(const CompanionCommandCore::MeleeAttackCommandParsed &cmd,
	CompanionCommandCore::CommandLifecycleStatus status,
	const std::string &publicReason,
	Position startPos,
	Position finalPos,
	int remainingTu,
	bool kneeled,
	const std::string &snapshotSha256,
	const std::string &inboxSha256,
	int tuSpent,
	bool includeMeleeOutcome,
	bool meleeHit,
	bool targetIncapacitated,
	bool targetKilled,
	const std::string &targetStatus)
{
	std::ostringstream json;
	json << "{\n"
	     << "  \"schema_version\": 1,\n"
	     << "  \"command_id\": \"" << cmd.commandId << "\",\n"
	     << "  \"command_type\": \"MELEE_ATTACK\",\n"
	     << "  \"status\": \"" << CompanionCommandCore::lifecycleStatusToString(status) << "\",\n"
	     << "  \"session_id\": \"" << cmd.sessionId << "\",\n"
	     << "  \"turn\": " << cmd.turn << ",\n"
	     << "  \"actor_unit_id\": " << cmd.actorUnitId << ",\n"
	     << "  \"melee_weapon_battle_item_id\": " << cmd.meleeWeaponBattleItemId << ",\n"
	     << "  \"active_hand\": \"" << cmd.activeHand << "\",\n"
	     << "  \"target_unit_id\": " << cmd.targetUnitId << ",\n";
	if (!publicReason.empty())
	{
		json << "  \"public_reason\": \"" << publicReason << "\",\n";
	}
	if (status == CompanionCommandCore::CMD_EXECUTING ||
	    status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"starting_position\": { \"x\": " << startPos.x
		     << ", \"y\": " << startPos.y << ", \"z\": " << startPos.z << " },\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED ||
	    status == CompanionCommandCore::CMD_INTERRUPTED ||
	    status == CompanionCommandCore::CMD_FAILED)
	{
		json << "  \"final_position\": { \"x\": " << finalPos.x
		     << ", \"y\": " << finalPos.y << ", \"z\": " << finalPos.z << " },\n"
		     << "  \"remaining_tu\": " << remainingTu << ",\n"
	     << "  \"kneeled\": " << (kneeled ? "true" : "false") << ",\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED && tuSpent >= 0)
	{
		json << "  \"tu_spent\": " << tuSpent << ",\n";
	}
	if (status == CompanionCommandCore::CMD_COMPLETED && includeMeleeOutcome)
	{
		json << "  \"melee_hit\": " << (meleeHit ? "true" : "false") << ",\n"
		     << "  \"target_incapacitated\": " << (targetIncapacitated ? "true" : "false") << ",\n"
		     << "  \"target_killed\": " << (targetKilled ? "true" : "false") << ",\n";
		if (!targetStatus.empty())
		{
			json << "  \"target_status\": \"" << targetStatus << "\",\n";
		}
	}
	if (!snapshotSha256.empty())
	{
		json << "  \"snapshot_sha256\": \"" << snapshotSha256 << "\",\n";
	}
	if (!inboxSha256.empty())
	{
		json << "  \"inbox_sha256\": \"" << inboxSha256 << "\",\n";
	}
	json << "  \"completed_at\": \"engine-local\"\n"
	     << "}\n";
	return json.str();
}

void rejectMeleeAttackCommand(const std::string &resultPath,
	const CompanionCommandCore::MeleeAttackCommandParsed &parsed,
	const std::string &reasonCode, const std::string &publicReason, const std::string &inboxSha256)
{
	CompanionCommandCore::MeleeAttackCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "MELEE_ATTACK";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
		cmd.meleeWeaponBattleItemId = 0;
		cmd.targetUnitId = 0;
		cmd.activeHand = "STR_RIGHT_HAND";
	}
	if (cmd.commandType.empty())
	{
		cmd.commandType = "MELEE_ATTACK";
	}
	const std::string json = buildMeleeAttackResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, Position(0, 0, 0), Position(0, 0, 0), 0, false,
		std::string(), inboxSha256, -1, false, false, false, false, std::string());
	writeResultFile(resultPath, json);
}

void rejectDropCommand(const std::string &resultPath,
	const CompanionCommandCore::DropCommandParsed &parsed,
	const std::string &reasonCode, const std::string &publicReason, const std::string &inboxSha256)
{
	CompanionCommandCore::DropCommandParsed cmd = parsed;
	if (cmd.commandId.empty())
	{
		cmd.commandId = "unknown";
		cmd.commandType = "DROP";
		cmd.sessionId = "00000000000000000000000000000000";
		cmd.turn = 1;
		cmd.itemBattleItemId = 0;
		cmd.sourceSlot.clear();
	}
	if (cmd.commandType.empty())
	{
		cmd.commandType = "DROP";
	}
	const std::string json = buildDropResultJson(cmd, CompanionCommandCore::CMD_REJECTED,
		publicReason.empty() ? reasonCode : publicReason, Position(0, 0, 0), 0, false,
		std::string(), inboxSha256, -1, 0);
	writeResultFile(resultPath, json);
}

bool applyDuplicateInboxDecision(
	CompanionCommandRuntimeSupport::DuplicateInboxDecision duplicateDecision,
	const std::string &commandId,
	const std::string &inboxDigest,
	const std::string &resultPath,
	const std::string &conflictPath,
	const std::string &existingResultJson,
	const CompanionCommandCore::MoveCommandParsed *moveRejectTemplate,
	const CompanionCommandCore::KneelCommandParsed *kneelRejectTemplate,
	const CompanionCommandCore::SnapShotCommandParsed *snapRejectTemplate,
	const CompanionCommandCore::PrimeCommandParsed *primeRejectTemplate,
	const CompanionCommandCore::ThrowCommandParsed *throwRejectTemplate,
	const CompanionCommandCore::GuidedLaunchCommandParsed *guidedLaunchRejectTemplate,
	const CompanionCommandCore::ReloadCommandParsed *reloadRejectTemplate,
	const CompanionCommandCore::UnloadCommandParsed *unloadRejectTemplate,
	const CompanionCommandCore::InventoryMoveCommandParsed *inventoryMoveRejectTemplate,
	const CompanionCommandCore::PickupCommandParsed *pickupRejectTemplate,
	const CompanionCommandCore::DropCommandParsed *dropRejectTemplate,
	const CompanionCommandCore::MedikitCommandParsed *medikitRejectTemplate,
	const CompanionCommandCore::PsiPanicCommandParsed *psiPanicRejectTemplate = 0,
	const CompanionCommandCore::PsiMindControlCommandParsed *psiMindControlRejectTemplate = 0,
	const CompanionCommandCore::MeleeAttackCommandParsed *meleeRejectTemplate = 0,
	const CompanionCommandCore::TurnFaceCommandParsed *turnFaceRejectTemplate = 0,
	const CompanionCommandCore::HwpTurnCommandParsed *hwpTurnRejectTemplate = 0,
	const CompanionCommandCore::HwpFireCommandParsed *hwpFireRejectTemplate = 0,
	const CompanionCommandCore::HwpGuidedLaunchCommandParsed *hwpGuidedLaunchRejectTemplate = 0,
	const CompanionCommandCore::MindProbeUseCommandParsed *mindProbeRejectTemplate = 0)
{
	switch (duplicateDecision)
	{
	case CompanionCommandRuntimeSupport::DUPLICATE_INBOX_NO_OP:
		return true;
	case CompanionCommandRuntimeSupport::DUPLICATE_INBOX_CONFLICT_PRESERVE:
	{
		std::string priorStatus;
		std::string storedInboxDigest;
		CompanionCommandRuntimeSupport::parseTacticalResultBinding(
			existingResultJson, 0, &priorStatus, &storedInboxDigest);
		recordDuplicatePayloadConflict(
			conflictPath, commandId, priorStatus, inboxDigest, storedInboxDigest);
		logDuplicatePayloadConflictOnce(commandId);
		logRejectOnce(commandId, "DUPLICATE_COMMAND_ID");
		return true;
	}
	case CompanionCommandRuntimeSupport::DUPLICATE_INBOX_IDENTITY_MISMATCH:
	{
		std::string priorCommandId;
		std::string priorStatus;
		const bool parsedPrior = CompanionCommandRuntimeSupport::parseTacticalResultBinding(
			existingResultJson, &priorCommandId, &priorStatus, 0);
		const std::string conflictKind = !parsedPrior
			? "result_binding_unparseable"
			: "result_command_id_mismatch";
		recordDuplicateResultIdentityConflict(
			conflictPath,
			commandId,
			conflictKind,
			priorCommandId,
			priorStatus,
			inboxDigest);
		logDuplicateResultIdentityConflictOnce(commandId);
		return true;
	}
	case CompanionCommandRuntimeSupport::DUPLICATE_INBOX_REJECT:
		if (meleeRejectTemplate != 0)
		{
			rejectMeleeAttackCommand(resultPath, *meleeRejectTemplate, "DUPLICATE_COMMAND_ID", "Command ID already used.", inboxDigest);
		}
		else if (psiMindControlRejectTemplate != 0)
		{
			rejectPsiMindControlCommand(resultPath, *psiMindControlRejectTemplate, "DUPLICATE_COMMAND_ID", "Command ID already used.", inboxDigest);
		}
		else if (psiPanicRejectTemplate != 0)
		{
			rejectPsiPanicCommand(resultPath, *psiPanicRejectTemplate, "DUPLICATE_COMMAND_ID", "Command ID already used.", inboxDigest);
		}
		else if (medikitRejectTemplate != 0)
		{
			rejectMedikitCommand(resultPath, *medikitRejectTemplate, "DUPLICATE_COMMAND_ID", "Command ID already used.", inboxDigest);
		}
		else if (reloadRejectTemplate != 0)
		{
			rejectReloadCommand(resultPath, *reloadRejectTemplate, "DUPLICATE_COMMAND_ID", "Command ID already used.", inboxDigest);
		}
		else if (unloadRejectTemplate != 0)
		{
			rejectUnloadCommand(resultPath, *unloadRejectTemplate, "DUPLICATE_COMMAND_ID", "Command ID already used.", inboxDigest);
		}
		else if (inventoryMoveRejectTemplate != 0)
		{
			rejectInventoryMoveCommand(resultPath, *inventoryMoveRejectTemplate, "DUPLICATE_COMMAND_ID", "Command ID already used.", inboxDigest);
		}
		else if (pickupRejectTemplate != 0)
		{
			rejectPickupCommand(resultPath, *pickupRejectTemplate, "DUPLICATE_COMMAND_ID", "Command ID already used.", inboxDigest);
		}
		else if (dropRejectTemplate != 0)
		{
			rejectDropCommand(resultPath, *dropRejectTemplate, "DUPLICATE_COMMAND_ID", "Command ID already used.", inboxDigest);
		}
		else if (throwRejectTemplate != 0)
		{
			rejectThrowCommand(resultPath, *throwRejectTemplate, "DUPLICATE_COMMAND_ID", "Command ID already used.", inboxDigest);
		}
		else if (guidedLaunchRejectTemplate != 0)
		{
			rejectGuidedLaunchCommand(resultPath, *guidedLaunchRejectTemplate, "DUPLICATE_COMMAND_ID",
				"Command ID already used.", inboxDigest);
		}
		else if (primeRejectTemplate != 0)
		{
			rejectPrimeCommand(resultPath, *primeRejectTemplate, "DUPLICATE_COMMAND_ID", "Command ID already used.", inboxDigest);
		}
		else if (snapRejectTemplate != 0)
		{
			rejectSnapShotCommand(resultPath, *snapRejectTemplate, "DUPLICATE_COMMAND_ID", "Command ID already used.", inboxDigest);
		}
		else if (kneelRejectTemplate != 0)
		{
			rejectKneelCommand(resultPath, *kneelRejectTemplate, "DUPLICATE_COMMAND_ID", "Command ID already used.", inboxDigest);
		}
		else if (turnFaceRejectTemplate != 0)
		{
			rejectTurnFaceCommand(resultPath, *turnFaceRejectTemplate, "DUPLICATE_COMMAND_ID", "Command ID already used.", inboxDigest);
		}
		else if (hwpTurnRejectTemplate != 0)
		{
			rejectHwpTurnCommand(resultPath, *hwpTurnRejectTemplate, "DUPLICATE_COMMAND_ID",
				"Command ID already used.", inboxDigest, Position(0, 0, 0), 0, -1);
		}
		else if (hwpFireRejectTemplate != 0)
		{
			rejectHwpFireCommand(resultPath, *hwpFireRejectTemplate, "DUPLICATE_COMMAND_ID",
				"Command ID already used.", inboxDigest, Position(0, 0, 0), 0, 0, -1);
		}
		else if (hwpGuidedLaunchRejectTemplate != 0)
		{
			rejectHwpGuidedLaunchCommand(resultPath, *hwpGuidedLaunchRejectTemplate, "DUPLICATE_COMMAND_ID",
				"Command ID already used.", inboxDigest, Position(0, 0, 0), 0, 0, -1);
		}
		else if (mindProbeRejectTemplate != 0)
		{
			rejectMindProbeUseCommand(resultPath, *mindProbeRejectTemplate, "DUPLICATE_COMMAND_ID",
				"Command ID already used.", inboxDigest);
		}
		else if (moveRejectTemplate != 0)
		{
			rejectCommand(resultPath, *moveRejectTemplate, "DUPLICATE_COMMAND_ID", "Command ID already used.", inboxDigest);
		}
		logRejectOnce(commandId, "DUPLICATE_COMMAND_ID");
		return true;
	default:
		return false;
	}
}

// =============================================================================================
// REMEDIATION-P0 Stage 4 (R03): durable pre-effect claim, checked result promotion with
// receipt precedence, restart resolution. Design: companion/docs/
// REMEDIATION-P0-STAGE4-DURABILITY-DESIGN.md §6.3, §6.4, §18.4.
// =============================================================================================

namespace Durable = CompanionCommandDurabilityCore;
namespace ClaimLog = CompanionCommandClaimLog;
namespace Worker = CompanionPersistenceWorker;

// ---------------------------------------------------------------------------------------------
// Stage 4 revision 4 (§19.2–§19.3): the append-only claim log is the authority for claims,
// tombstones, session refusals and terminal receipts. Its index lives on the game thread; all
// file-system work runs on the persistence worker. The game thread submits jobs and observes their
// completion on later ticks (immediately in inline mode); it never waits for storage.
// ---------------------------------------------------------------------------------------------

struct ClaimGateContext
{
	std::string commandId;
	std::string inboxDigest;
	std::string commandSessionId;
	std::string commandType;
	int turn;
	std::string liveSessionId;
	bool battleInitialized;
	std::string resultPath;
	std::string conflictPath;
	long long battleGeneration;
	ClaimGateContext() : turn(0), battleInitialized(false), battleGeneration(0) {}
};

struct DurableClaimState
{
	bool claimActive;
	bool handed;           ///< given to its handler: effects may have started
	bool terminalPending;  ///< the terminal append is in flight or awaiting retry
	int unhandedServices;
	std::string commandId;
	std::string inboxDigest;
	std::string sessionId;
	std::string commandType;
	int turn;
	std::string liveSessionId;
	long long battleGeneration;
	std::string resultPath;
	long long claimSeq;
	bool pinned;           ///< terminal append failed: retried, never re-executed
	std::string pinnedJson;
	long long nextPinnedRetryMs;
	std::set<std::string> withheldIds; ///< uncertain claim appends: never executed in this process
	std::string lastEngineStateKey;
	std::set<std::string> loggedKeys;
};

DurableClaimState g_durable = {};

/// Withdraw handshake (§6.6.2, §18.5): the last request serviced and its acknowledgement.
struct WithdrawServiceState
{
	std::string lastNonce;
	std::string lastDisposition;
	long long ackSeq;
	std::string lastAckJson;
};

WithdrawServiceState g_withdraw = {};

struct WithdrawRequest
{
	std::string commandId;
	std::string inboxSha256;
	std::string sessionId;
	long long enginePid;
	long long engineCreationMs;
	std::string nonce;
	std::string requestedAt;
	WithdrawRequest() : enginePid(0), engineCreationMs(0) {}
};

/// Bumped whenever the battle the runtime serves changes (session/tactical context, save load).
long long g_battleGeneration = 0;
const SavedBattleGame *g_battleGenerationBattle = 0;
/// Last inbox bytes the tick read (withdraw uses them for the tombstone's type and turn).
std::string g_lastInboxBytes;
/// Test harness only (AUDIT-10 Package 01): count of inbox reads the tick has acted on. Never read
/// by production logic; it only lets a harness prove command pickup instead of inferring it.
long long g_inboxObservationCountForTestHarness = 0;

// ---- worker jobs ------------------------------------------------------------------------------

struct OpenLogJob : Worker::Job
{
	Durable::CommandDirectory dir;
	std::string nowIso;
	std::string instance;
	ClaimLog::OpenOutcome outcome;
	bool resultPresent;
	std::string resultJson;
	OpenLogJob() : resultPresent(false) {}
	void run()
	{
		outcome = ClaimLog::openClaimLog(dir, nowIso, instance);
		resultPresent = Durable::readFileBytes(dir.resultPath, &resultJson);
	}
};

struct AppendJob : Worker::Job
{
	std::shared_ptr<ClaimLog::OwnedLog> ownedLog;
	unsigned long long offset;
	std::string line;
	bool reclassify;
	std::string evidenceBackupsDir;
	std::string evidenceId;
	bool evidenceFound;
	ClaimLog::AppendOutcome outcome;
	AppendJob() : offset(0), reclassify(false), evidenceFound(false), outcome(ClaimLog::APPEND_FAILED) {}
	void run()
	{
		if (!evidenceId.empty() && ClaimLog::targetedBackupEvidence(evidenceBackupsDir, evidenceId))
		{
			evidenceFound = true;
			outcome = ClaimLog::APPEND_FAILED;
			return;
		}
		outcome = ownedLog ? ClaimLog::appendOwnedLog(*ownedLog, offset, line, reclassify)
			: ClaimLog::APPEND_RECOVERY_REQUIRED;
	}
};

struct ProjectionJob : Worker::Job
{
	std::string dir;  ///< claim-log directory the projection belongs to (fence; AUDIT-10 Package 02)
	std::string path;
	std::string json;
	std::string protectedId;
	std::string protectedDigest;
	ClaimLog::ProjectionOutcome outcome;
	unsigned long osError; ///< platform error of a PROJECTION_FAILED write (diagnostics only)
	ProjectionJob() : outcome(ClaimLog::PROJECTION_FAILED), osError(0) {}
	void run() { outcome = ClaimLog::projectResultFile(path, json, protectedId, protectedDigest, &osError); }
};

struct AdvisoryWriteJob : Worker::Job
{
	std::string path;
	std::string content;
	bool ok;
	AdvisoryWriteJob() : ok(false) {}
	void run() { ok = ClaimLog::writeAdvisoryFile(path, content, 0, true); }
};

struct InboxQuarantineJob : Worker::Job
{
	std::string commandPath;
	std::string backupsDir;
	std::string prefix;
	std::string commandId;
	std::string digest;
	bool ok;
	InboxQuarantineJob() : ok(false) {}
	void run() { ok = ClaimLog::quarantineInboxPlain(commandPath, backupsDir, prefix, commandId, digest); }
};

struct ReadFileJob : Worker::Job
{
	std::string path;
	bool present;
	std::string bytes;
	ReadFileJob() : present(false) {}
	void run() { present = Durable::readFileBytes(path, &bytes); }
};

struct InboxPollJob : ReadFileJob
{
	long long battleGeneration;
	std::string session;
	InboxPollJob() : battleGeneration(0) {}
};

/// Worker-mediated ownership observation for in-flight commands (AUDIT-09 / Stage 4).
	struct InFlightAuthorityObsJob : Worker::Job
{
	std::string path;
	bool present;
	std::string bytes;
	long long battleGeneration;
	std::string sessionId;
	std::string commandId;
	int actorUnitId;
	long long commandObsGeneration;
	long long pollSeq;
	long long acquiredAtMs;
	InFlightAuthorityObsJob()
		: present(false), battleGeneration(0), actorUnitId(0), commandObsGeneration(0), pollSeq(0), acquiredAtMs(0) {}
	void run()
	{
		present = Durable::readFileBytes(path, &bytes);
		acquiredAtMs = Worker::monotonicMs();
	}
};

struct ValidatedInFlightAuthority
{
	long long commandObsGeneration;
	long long pollSeq;
	long long receivedAtMs;
	bool controlPresent;
	std::string controlJson;
	ValidatedInFlightAuthority()
		: commandObsGeneration(0), pollSeq(0), receivedAtMs(0), controlPresent(false) {}
};

static ValidatedInFlightAuthority g_validatedInFlightAuthority = {};

/// Scheduling cadence for worker reads (not a freshness SLA).
static const long long IN_FLIGHT_AUTHORITY_POLL_INTERVAL_MS = 250;
/// Maximum age of a worker observation before additional authority-dependent effects stop.
static const long long IN_FLIGHT_AUTHORITY_MAX_OBSERVATION_AGE_MS = 1000;
/// Initial window to obtain the first worker observation after in-flight start.
static const long long IN_FLIGHT_AUTHORITY_INITIAL_OBSERVATION_MAX_MS = 1000;
/// Worker/job stall without any applicable observation (fail-closed).
static const long long IN_FLIGHT_AUTHORITY_WORKER_STALL_MAX_MS = 10000;

enum InFlightAuthorityResolveState
{
	IF_AUTH_RESOLVE_UNAVAILABLE,
	IF_AUTH_RESOLVE_REVOKED,
	IF_AUTH_RESOLVE_PERMITTED,
	/// Still authorized; worker refresh outstanding; defer terminal only.
	IF_AUTH_RESOLVE_PERMITTED_DEFER_TERMINAL
};

struct InFlightAuthorityResolveResult
{
	InFlightAuthorityResolveState state;
	bool aiCommandPermitted;
	InFlightAuthorityResolveResult()
		: state(IF_AUTH_RESOLVE_UNAVAILABLE), aiCommandPermitted(false) {}
};

struct ClaimInputsJob : Worker::Job
{
	Durable::CommandDirectory dir;
	std::string controlPath;
	long long claimSeq;
	long long battleGeneration;
	bool inboxPresent;
	bool controlPresent;
	std::string inbox;
	std::string control;
	std::string withdraw;
	ClaimInputsJob() : claimSeq(0), battleGeneration(0), inboxPresent(false), controlPresent(false) {}
	void run()
	{
		inboxPresent = Durable::readFileBytes(dir.commandPath, &inbox);
		controlPresent = Durable::readFileBytes(controlPath, &control);
		Durable::readFileBytes(dir.withdrawPath, &withdraw);
	}
};

enum AppendPurpose
{
	PURPOSE_NONE,
	PURPOSE_CLAIM,
	PURPOSE_TERMINAL,
	PURPOSE_TOMBSTONE,
	PURPOSE_SESSION_REJECTION
};

struct ClaimLogRuntime
{
	std::string dir;
	bool ready;
	std::shared_ptr<OpenLogJob> openJob;
	long long nextOpenAttemptMs;
	std::string blockedReason;
	bool blockedRetryable;
	bool integrityBlocked;
	std::shared_ptr<ClaimLog::OwnedLog> ownedLog;
	ClaimLog::LogIndex index;
	unsigned long long bytes;
	// One authoritative append at a time (no overtaking).
	std::shared_ptr<AppendJob> append;
	std::shared_ptr<ClaimInputsJob> claimInputs;
	long long revalidatedClaimSeq;
	std::shared_ptr<InboxPollJob> inboxPoll;
	long long nextInboxPollMs;
	std::shared_ptr<InFlightAuthorityObsJob> inFlightAuthorityObs;
	long long nextInFlightAuthorityPollMs;
	long long inFlightAuthorityPollSeq;
	long long inFlightAuthorityObsStartedMs;
	long long inFlightAuthorityInFlightSinceMs;
	AppendPurpose purpose;
	ClaimLog::LogRecord record;
	std::string recordLine;
	unsigned long long recordOffset;
	bool appendUncertain;
	long long nextReclassifyMs;
	ClaimGateContext context;      ///< claim / session refusal / tombstone context
	bool withdrawDuringClaim;      ///< withdraw arrived while the claim was persisting
	WithdrawRequest withdrawRequest; ///< tombstone in flight for this request
	std::string pendingResultJson; ///< receipt projected once the record is acknowledged
	// The result this process has decided the file should hold (the intended view, set when its
	// projection is admitted). Gate decisions use it; it is NOT evidence that the bytes reached disk
	// (AUDIT-10 A10-03): publishedResultJson is.
	std::string knownResultJson;
	// Withdraw request polling.
	std::shared_ptr<ReadFileJob> withdrawRead;
	long long lastWithdrawPollMs;
	/// The current intended projection (deduplication key). Only the retry scheduler re-submits it.
	std::string lastProjectionSubmitted;
	/// Intended projection refused admission (queue full): re-offered every tick (reserved slot).
	std::shared_ptr<ProjectionJob> pendingProjection;
	// ---- result projection acknowledgment and recovery (AUDIT-10 A10-03, Package 02) ----
	/// Latest admitted projection whose outcome has not been observed yet.
	std::shared_ptr<ProjectionJob> projectionInFlight;
	/// Bytes a completed projection established on disk (written or already identical).
	std::string publishedResultJson;
	/// Failed intended projection awaiting its bounded retry (template; a fresh job is submitted).
	std::shared_ptr<ProjectionJob> projectionRetry;
	long long projectionNextRetryMs;
	int projectionConsecutiveFailures;
	bool projectionRecoveryRequired;
	unsigned long projectionLastOsError;
	long long projectionAttempts;      ///< completed projection jobs observed (monotonic, per directory)
	long long projectionFailures;      ///< PROJECTION_FAILED outcomes observed (monotonic, per directory)
	long long projectionRetries;       ///< retry submissions (monotonic, per directory)
	std::string startupResultDecision; ///< result-file reconciliation at the last log open
	bool stallReported;
	ClaimLogRuntime()
		: ready(false), nextOpenAttemptMs(0), blockedRetryable(false), integrityBlocked(false), bytes(0), revalidatedClaimSeq(0), nextInboxPollMs(0), nextInFlightAuthorityPollMs(0),
		  inFlightAuthorityPollSeq(0), inFlightAuthorityObsStartedMs(0), inFlightAuthorityInFlightSinceMs(0), purpose(PURPOSE_NONE),
		  recordOffset(0), appendUncertain(false), nextReclassifyMs(0), withdrawDuringClaim(false),
		  lastWithdrawPollMs(0), projectionNextRetryMs(0), projectionConsecutiveFailures(0), projectionRecoveryRequired(false),
		  projectionLastOsError(0), projectionAttempts(0), projectionFailures(0), projectionRetries(0), stallReported(false) {}
};

ClaimLogRuntime g_log;

static Durable::CommandDirectory durableDirectory()
{
	return Durable::commandDirectoryFor(snapshotDirectory());
}

static long long durableEpochMillis()
{
	return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::system_clock::now().time_since_epoch()).count());
}

static void logDurableOnce(const std::string &key, const std::string &message)
{
	if (g_durable.loggedKeys.insert(key).second)
	{
		logCommandDiagnostic(message);
	}
}

static std::string shortId(const std::string &commandId)
{
	return commandId.substr(0, 8) + "...";
}

static bool jobDone(const Worker::JobPtr &job)
{
	return job && job->done.load(std::memory_order_acquire);
}

// Reserve room for the result projection, inbox maintenance and status that follow a
// durable append. Ordinary producers retry from their original state when admission fails.
static bool submitOrdered(const Worker::JobPtr &job, bool followup = false)
{
	const std::size_t followupReserve = 4;
	const std::size_t limit = followup ? Worker::QUEUE_CAPACITY - 1 : Worker::QUEUE_CAPACITY - followupReserve;
	return Worker::pending() < limit && Worker::submit(job);
}

/// Liveness and quiescence signal (§6.3.1). Advisory: written by the worker, only when it changes.
static void writeEngineState(
	const std::string &state, const std::string &reason, const std::string &commandId,
	const std::string &inboxDigest, const std::string &sessionId)
{
	const std::string key = state + "|" + reason + "|" + commandId + "|" + inboxDigest + "|" + sessionId + "|" +
		g_withdraw.lastAckJson;
	if (key == g_durable.lastEngineStateKey)
	{
		return;
	}
	const Durable::CommandDirectory d = durableDirectory();
	if (d.dir.empty())
	{
		return;
	}
	Durable::EngineStateRecord record;
	record.sessionId = sessionId;
	record.commandId = commandId;
	record.inboxSha256 = inboxDigest;
	record.state = state;
	record.reason = reason;
	record.withdrawAckJson = g_withdraw.lastAckJson; // kept in every write until the next request
	record.updatedAt = Durable::nowIsoUtc();
	std::shared_ptr<AdvisoryWriteJob> job(new AdvisoryWriteJob());
	job->path = d.engineStatePath;
	job->content = Durable::serializeEngineState(Durable::currentEngineProcessIdentity(), record);
	if (submitOrdered(job, true))
	{
		g_durable.lastEngineStateKey = key;
	}
}

static std::string insertTopLevelStringField(const std::string &json, const std::string &key, const std::string &value)
{
	const std::string::size_type open = json.find('{');
	if (open == std::string::npos)
	{
		return json;
	}
	return json.substr(0, open + 1) + "\n  \"" + key + "\": \"" + value + "\"," + json.substr(open + 1);
}

static void clearDurableClaim()
{
	std::set<std::string> withheld = std::move(g_durable.withheldIds);
	const std::string key = g_durable.lastEngineStateKey;
	std::set<std::string> logged = std::move(g_durable.loggedKeys);
	g_durable = DurableClaimState();
	g_durable.withheldIds = std::move(withheld);
	g_durable.lastEngineStateKey = key;
	g_durable.loggedKeys = std::move(logged);
}

// ---- result projection acknowledgment and recovery (AUDIT-10 A10-03, Package 02) ---------------
//
// The result file is an advisory projection of the authoritative outcome (the witnessed log receipt
// for claimed commands; the runtime's own decision for claim-free rejections and EXECUTING). Five
// states are kept apart:
//   1. outcome known          the runtime decided the result (claim-free) or the log acknowledged it;
//   2. receipt acknowledged   claimed commands only: the terminal record is witnessed (§19.3 step 5);
//   3. projection submitted   lastProjectionSubmitted / knownResultJson (intended view);
//   4. projection published   publishedResultJson, set only from a completed job's outcome;
//   5. projection failed      projectionRetry (bounded retry) or projectionRecoveryRequired.
// Submission is never treated as publication. At most one intended projection exists; a newer one
// supersedes any older retry, so an older result can never be re-written over a newer one (the FIFO
// worker additionally orders admitted jobs). A retry re-writes the same bytes: it never re-runs a
// handler and never touches game state.
static const long long PROJECTION_RETRY_BASE_MS = 250;
static const long long PROJECTION_RETRY_CAP_MS = 4000;
/// Failed attempts of one intended result before it becomes recovery-required (no further automatic
/// retries in this process; worst case about 24 s of retries). Recovery then comes from a newer
/// result, restart reconciliation (serviceClaimLogOpen) or the withdraw service's log receipt.
static const int PROJECTION_MAX_CONSECUTIVE_FAILURES = 10;

static long long projectionRetryDelayMs(int consecutiveFailures)
{
	long long delay = PROJECTION_RETRY_BASE_MS;
	for (int i = 1; i < consecutiveFailures && delay < PROJECTION_RETRY_CAP_MS; ++i)
	{
		delay *= 2;
	}
	return delay < PROJECTION_RETRY_CAP_MS ? delay : PROJECTION_RETRY_CAP_MS;
}

static std::shared_ptr<ProjectionJob> cloneProjectionJob(const ProjectionJob &from)
{
	std::shared_ptr<ProjectionJob> job(new ProjectionJob());
	job->dir = from.dir;
	job->path = from.path;
	job->json = from.json;
	job->protectedId = from.protectedId;
	job->protectedDigest = from.protectedDigest;
	return job;
}

static void submitProjection(const std::string &resultPath, const std::string &json, const std::string &protectedId,
	const std::string &protectedDigest)
{
	if (json == g_log.lastProjectionSubmitted)
	{
		return; // already the intended projection: its outcome (and any retry) is tracked
	}
	std::shared_ptr<ProjectionJob> job(new ProjectionJob());
	job->dir = g_log.dir;
	job->path = resultPath;
	job->json = json;
	job->protectedId = protectedId;
	job->protectedDigest = protectedDigest;
	// A newer intended result supersedes an older retry, recovery-required state or unadmitted job.
	g_log.lastProjectionSubmitted = json;
	g_log.projectionRetry.reset();
	g_log.projectionConsecutiveFailures = 0;
	g_log.projectionRecoveryRequired = false;
	g_log.pendingProjection.reset();
	if (submitOrdered(job, true))
	{
		g_log.knownResultJson = json;
		g_log.projectionInFlight = job;
	}
	else
	{
		g_log.pendingProjection = job; // reserved slot: re-offered each tick by serviceClaimLog
	}
}

static std::string projectionStatusOf(const std::string &json, std::string *commandId, std::string *digest)
{
	const Durable::ResultEvidence e = Durable::readResultEvidence(json);
	*commandId = e.parsed ? e.commandId : std::string();
	*digest = e.parsed ? e.inboxSha256 : std::string();
	return e.parsed ? e.status : std::string();
}

/// Reports a projection condition in the engine state only while no command owns the slot (the
/// slot's own state takes precedence). `idle` keeps Node's delivery and quiescence rules unchanged;
/// the reason carries the condition.
static void reportProjectionCondition(const std::string &reason, const std::string &json, const std::string &sessionId)
{
	if (g_durable.claimActive || g_active.inFlight || g_log.append || g_log.appendUncertain)
	{
		return;
	}
	std::string id;
	std::string digest;
	projectionStatusOf(json, &id, &digest);
	writeEngineState("idle", reason, id, digest, sessionId);
}

/// Game thread, each serviceClaimLog: observes completed projection jobs and runs the bounded retry.
static void serviceResultProjection(const std::string &sessionId)
{
	if (jobDone(g_log.projectionInFlight))
	{
		const std::shared_ptr<ProjectionJob> job = g_log.projectionInFlight;
		g_log.projectionInFlight.reset();
		++g_log.projectionAttempts;
		const bool current = job->dir == g_log.dir && job->json == g_log.lastProjectionSubmitted;
		std::string id;
		std::string digest;
		const std::string status = projectionStatusOf(job->json, &id, &digest);
		switch (job->outcome)
		{
		case ClaimLog::PROJECTION_WRITTEN:
		case ClaimLog::PROJECTION_IDENTICAL:
			g_log.publishedResultJson = job->json;
			if (current && g_log.projectionConsecutiveFailures > 0)
			{
				logCommandDiagnostic("result projection recovered after " +
					std::to_string(g_log.projectionConsecutiveFailures) + " failed attempt(s) command_id=" + shortId(id) +
					" status=" + status);
				reportProjectionCondition("result_projection_recovered", job->json, sessionId);
			}
			if (current)
			{
				g_log.projectionConsecutiveFailures = 0;
				g_log.projectionRetry.reset();
				g_log.projectionRecoveryRequired = false;
			}
			break;
		case ClaimLog::PROJECTION_REFUSED_RECEIPT:
			// The file already holds the verified terminal for this id and digest; it takes precedence
			// over the (advisory) bytes this job carried. Settled: nothing to retry.
			if (current)
			{
				g_log.projectionConsecutiveFailures = 0;
				g_log.projectionRetry.reset();
				g_log.projectionRecoveryRequired = false;
			}
			break;
		case ClaimLog::PROJECTION_FAILED:
		default:
			++g_log.projectionFailures;
			g_log.projectionLastOsError = job->osError;
			if (!current)
			{
				break; // superseded by a newer intended result (or another directory): never retried
			}
			++g_log.projectionConsecutiveFailures;
			if (g_log.projectionConsecutiveFailures >= PROJECTION_MAX_CONSECUTIVE_FAILURES)
			{
				g_log.projectionRetry.reset();
				g_log.projectionRecoveryRequired = true;
				logCommandDiagnostic("result projection failed " + std::to_string(g_log.projectionConsecutiveFailures) +
					" times (os_error=" + std::to_string(job->osError) + "); recovery required, no further automatic retries command_id=" +
					shortId(id) + " status=" + status);
				reportProjectionCondition("result_projection_recovery_required", job->json, sessionId);
			}
			else
			{
				g_log.projectionRetry = job;
				g_log.projectionNextRetryMs = Worker::monotonicMs() + projectionRetryDelayMs(g_log.projectionConsecutiveFailures);
				logCommandDiagnostic("result projection failed (os_error=" + std::to_string(job->osError) + ", attempt " +
					std::to_string(g_log.projectionConsecutiveFailures) + "/" + std::to_string(PROJECTION_MAX_CONSECUTIVE_FAILURES) +
					"); retrying command_id=" + shortId(id) + " status=" + status);
				reportProjectionCondition("result_projection_retrying", job->json, sessionId);
			}
			break;
		}
	}
	if (g_log.projectionRetry && !g_log.projectionInFlight && !g_log.pendingProjection &&
	    Worker::monotonicMs() >= g_log.projectionNextRetryMs)
	{
		if (g_log.projectionRetry->dir != g_log.dir || g_log.projectionRetry->json != g_log.lastProjectionSubmitted)
		{
			g_log.projectionRetry.reset(); // fenced: superseded or another directory
			return;
		}
		const std::shared_ptr<ProjectionJob> retry = cloneProjectionJob(*g_log.projectionRetry);
		if (submitOrdered(retry, true))
		{
			++g_log.projectionRetries;
			g_log.projectionInFlight = retry;
			g_log.projectionRetry.reset();
		}
		else
		{
			// Queue full: one held retry, re-offered after the base delay (no backlog, no tight loop).
			g_log.projectionNextRetryMs = Worker::monotonicMs() + PROJECTION_RETRY_BASE_MS;
		}
	}
}

static void submitInboxQuarantine(const std::string &commandId, const std::string &digest, const char *prefix)
{
	const Durable::CommandDirectory d = durableDirectory();
	std::shared_ptr<InboxQuarantineJob> job(new InboxQuarantineJob());
	job->commandPath = d.commandPath;
	job->backupsDir = d.backupsDir;
	job->prefix = prefix;
	job->commandId = commandId;
	job->digest = digest;
	submitOrdered(job, true);
	g_inboxCachedMtime = 0;
}

/// Validates the record against the index, then submits its append. Returns false (nothing
/// submitted) when the record is inconsistent with the log or another append is in flight.
static bool submitAppend(AppendPurpose purpose, ClaimLog::LogRecord record, bool evidenceCheck)
{
	if (!g_log.ready || g_log.append || g_log.appendUncertain || g_log.pendingProjection)
	{
		return false;
	}
	record.seq = g_log.index.lastSeq + 1;
	record.logInstance = g_log.index.instance;
	std::string reason;
	if (!ClaimLog::validateNextRecord(g_log.index, record, &reason))
	{
		logDurableOnce("append-invalid:" + reason + ":" + record.id,
			"claim log record refused before writing (" + reason + ") command_id=" + shortId(record.id));
		return false;
	}
	const Durable::CommandDirectory d = durableDirectory();
	std::shared_ptr<AppendJob> job(new AppendJob());
	job->ownedLog = g_log.ownedLog;
	job->offset = g_log.bytes;
	job->line = ClaimLog::frameRecordLine(ClaimLog::serializeRecordJson(record));
	if (evidenceCheck)
	{
		job->evidenceBackupsDir = d.backupsDir;
		job->evidenceId = record.id;
	}
	if (!submitOrdered(job))
	{
		return false;
	}
	g_log.purpose = purpose;
	g_log.record = record;
	g_log.recordLine = job->line;
	g_log.recordOffset = job->offset;
	g_log.append = job;
	return true;
}

static void serviceAuthoritativeAppend();

/// Every result write goes through here. A terminal for the active claim becomes an authoritative
/// log record first; the result file is only ever a projection of acknowledged records.
enum TerminalSnapshotResolution
{
	TERMINAL_SNAPSHOT_READY,  ///< no claim to check, or its export is published: the json is final
	TERMINAL_SNAPSHOT_WAIT    ///< its export is still pending on the worker
};

/// Field line the result builders emit for a non-empty digest.
static std::string snapshotFieldLine(const std::string &digest)
{
	return "  \"snapshot_sha256\": \"" + digest + "\",\n";
}

/**
 * AUDIT-10 A10-04. A terminal may name a post-effect snapshot digest only when that snapshot was
 * published. When the export was refused admission or its write failed, the digest is removed and
 * `snapshot_publication: "unavailable"` with `snapshot_unavailable_reason` is added instead: the
 * command outcome stays as it is (the effect happened; the receipt records it), only the snapshot
 * reference is withdrawn. Nothing is retried and no command is repeated to obtain a snapshot.
 * `wait_allowed` false (claim-free terminals, which cannot be pinned) treats a pending export as
 * unavailable rather than claiming it.
 */
static TerminalSnapshotResolution resolveTerminalSnapshotClaim(std::string *json, bool waitAllowed)
{
	if (!g_terminalSnapshotClaim.requested)
	{
		return TERMINAL_SNAPSHOT_READY;
	}
	const CompanionSnapshot::ExportPublication publication =
		CompanionSnapshot::exportPublication(g_terminalSnapshotClaim.attempt);
	if (publication == CompanionSnapshot::EXPORT_NOT_PREPARED)
	{
		*json = insertTopLevelStringField(*json, "snapshot_unavailable_reason", "export_preparation_refused");
		*json = insertTopLevelStringField(*json, "snapshot_publication", "unavailable");
		g_terminalSnapshotClaim = TerminalSnapshotClaim();
		return TERMINAL_SNAPSHOT_READY;
	}
	const std::string line = snapshotFieldLine(g_terminalSnapshotClaim.digest);
	const std::string::size_type at = json->find(line);
	if (at == std::string::npos)
	{
		return TERMINAL_SNAPSHOT_READY; // this result does not name the tracked export
	}
	if (publication == CompanionSnapshot::EXPORT_PENDING && waitAllowed)
	{
		return TERMINAL_SNAPSHOT_WAIT;
	}
	if (publication != CompanionSnapshot::EXPORT_PUBLISHED)
	{
		const char *reason = publication == CompanionSnapshot::EXPORT_PENDING ? "export_unconfirmed"
			: publication == CompanionSnapshot::EXPORT_ADMISSION_REFUSED ? "export_admission_refused"
			: "export_write_failed";
		json->replace(at, line.size(), std::string());
		*json = insertTopLevelStringField(*json, "snapshot_unavailable_reason", reason);
		*json = insertTopLevelStringField(*json, "snapshot_publication", "unavailable");
		logCommandDiagnostic(std::string("terminal snapshot unavailable (") + reason + "): digest " +
			g_terminalSnapshotClaim.digest.substr(0, 12) + "... withdrawn from the result");
	}
	g_terminalSnapshotClaim = TerminalSnapshotClaim();
	return TERMINAL_SNAPSHOT_READY;
}

static void submitClaimTerminal(const std::string &json);

static void writeResultFile(const std::string &resultPath, const std::string &json)
{
	const Durable::ResultEvidence e = Durable::readResultEvidence(json);
	const bool terminal = e.parsed && Durable::isTerminalResultStatus(e.status);
	std::string out = terminal ? Durable::withVerifiedCertainty(json) : json;
	if (terminal && g_durable.claimActive && e.commandId == g_durable.commandId &&
	    (e.inboxSha256 == g_durable.inboxDigest || e.inboxSha256.empty()))
	{
		submitClaimTerminal(out);
		return;
	}
	if (terminal)
	{
		resolveTerminalSnapshotClaim(&out, false); // claim-free terminal: cannot wait (A10-04)
	}
	if (terminal && g_log.ready)
	{
		const ClaimLog::TerminalReceipt *receipt = g_log.index.receiptFor(e.commandId);
		if (receipt != 0 && receipt->inboxSha256 == e.inboxSha256 && receipt->resultJson != out)
		{
			logDurableOnce("receipt:" + e.commandId + ":" + e.status,
				"receipt preserved: refused to replace the verified result of command_id=" + shortId(e.commandId) +
				" with status " + e.status);
			return;
		}
	}
	submitProjection(resultPath, out, e.parsed ? e.commandId : std::string(), e.parsed ? e.inboxSha256 : std::string());
}

static void submitClaimTerminal(const std::string &jsonIn)
{
	std::string json = jsonIn;
	if (resolveTerminalSnapshotClaim(&json, true) == TERMINAL_SNAPSHOT_WAIT)
	{
		// Held like a pinned terminal (no new claim, withdraw answers `persisting`), re-offered each
		// tick by serviceDurableCommandState until the export's outcome is observed. No game-thread wait.
		g_durable.terminalPending = true;
		g_durable.pinned = true;
		g_durable.pinnedJson = jsonIn;
		g_durable.nextPinnedRetryMs = 0;
		writeEngineState("terminal_pinned", "terminal_waiting_for_snapshot", g_durable.commandId, g_durable.inboxDigest, g_durable.sessionId);
		return;
	}
	if (g_durable.terminalPending && g_durable.pinnedJson == json && (g_log.append || g_log.appendUncertain))
	{
		return; // this terminal is already persisting
	}
	g_durable.terminalPending = true;
	g_durable.pinnedJson = json;
	ClaimLog::LogRecord r;
	r.kind = "terminal";
	r.id = g_durable.commandId;
	r.inboxSha256 = g_durable.inboxDigest;
	const Durable::ResultEvidence e = Durable::readResultEvidence(json);
	r.status = e.status;
	r.certainty = json.find("\"EXECUTION_OUTCOME_UNCERTAIN\"") != std::string::npos ? "uncertain" : "verified";
	r.resultJson = json;
	r.resultSha256 = Durable::sha256HexOf(json);
	r.at = Durable::nowIsoUtc();
	if (!submitAppend(PURPOSE_TERMINAL, r, false))
	{
		// Another append is in flight (or the log is blocked): retried by serviceDurableCommandState.
		g_durable.pinned = true;
		writeEngineState("terminal_pinned", "terminal_waiting_for_log", g_durable.commandId, g_durable.inboxDigest, g_durable.sessionId);
		return;
	}
	g_durable.pinned = false;
	writeEngineState("receipt_pending", "terminal_persisting", g_durable.commandId, g_durable.inboxDigest, g_durable.sessionId);
	serviceAuthoritativeAppend();
}

static std::string buildRejectedJson(const ClaimGateContext &c, const std::string &code, const std::string &publicReason,
	const char *durability)
{
	CompanionCommandCore::MoveCommandParsed t = {};
	t.commandId = c.commandId;
	t.commandType = c.commandType;
	t.sessionId = c.commandSessionId;
	t.turn = c.turn;
	std::string json = buildMoveResultJson(t, CompanionCommandCore::CMD_REJECTED, publicReason,
		Position(0, 0, 0), Position(0, 0, 0), 0, false, false, std::string(), c.inboxDigest);
	json = applyResultJsonExtensions(json, CompanionCommandCore::CMD_REJECTED, code, 0);
	json = insertTopLevelStringField(json, "rejection_durability", durability);
	return Durable::withVerifiedCertainty(json);
}

static void rejectUnclaimedGeneric(
	const ClaimGateContext &c, const std::string &code, const std::string &publicReason, const char *durability)
{
	writeResultFile(c.resultPath, buildRejectedJson(c, code, publicReason, durability));
	logRejectOnce(c.commandId, code);
}

/// An acknowledged claim that was never handed to its handler: nothing executed, the id stays
/// consumed, and the terminal says so with certainty (§19.3).
static void releaseClaimNotExecuted(const std::string &why)
{
	if (!g_durable.claimActive || g_durable.handed || g_durable.terminalPending)
	{
		return;
	}
	logDurableOnce("release:" + g_durable.commandId + ":" + why,
		"claim released without execution (" + why + ") command_id=" + shortId(g_durable.commandId));
	ClaimGateContext c;
	c.commandId = g_durable.commandId;
	c.inboxDigest = g_durable.inboxDigest;
	c.commandSessionId = g_durable.sessionId;
	c.commandType = g_durable.commandType;
	c.turn = g_durable.turn;
	c.resultPath = g_durable.resultPath;
	const bool unverified = why == "claim_unverified";
	submitClaimTerminal(buildRejectedJson(c, unverified ? "CLAIM_UNVERIFIED" : "CLAIM_RELEASED_NOT_EXECUTED",
		unverified ? "The order could not be recorded reliably and was not carried out."
			: "The order was recorded but not carried out (" + why + ").",
		"consumed"));
}

static std::string withdrawDispositionForReceipt(const std::string &receipt)
{
	if (receipt.find("\"WITHDRAWN_BEFORE_EXECUTION\"") != std::string::npos)
	{
		return "not_executed_tombstoned";
	}
	return receipt.find("\"EXECUTION_OUTCOME_UNCERTAIN\"") != std::string::npos ? "terminal_uncertain" : "terminal";
}

static void writeWithdrawAck(const WithdrawRequest &r, const std::string &disposition, const std::string &receiptJson,
	const std::string &state);

static void onAppendAcknowledged()
{
	const AppendPurpose purpose = g_log.purpose;
	const ClaimLog::LogRecord record = g_log.record;
	std::string reason;
	if (!ClaimLog::applyRecord(&g_log.index, record, &reason))
	{
		// Validated before writing; a mismatch now means the log changed under this process.
		g_log.ready = false;
		g_log.integrityBlocked = true;
		g_log.blockedReason = "log_index_diverged";
		g_log.blockedRetryable = false;
		writeEngineState("recovery_required", "log_index_diverged", record.id, record.inboxSha256, g_durable.sessionId);
		return;
	}
	g_log.bytes = g_log.recordOffset + g_log.recordLine.size();
	g_log.purpose = PURPOSE_NONE;
	switch (purpose)
	{
	case PURPOSE_CLAIM:
	{
		const ClaimGateContext &c = g_log.context;
		clearDurableClaim();
		g_durable.claimActive = true;
		g_durable.commandId = c.commandId;
		g_durable.inboxDigest = c.inboxDigest;
		g_durable.sessionId = c.commandSessionId;
		g_durable.commandType = c.commandType;
		g_durable.turn = c.turn;
		g_durable.liveSessionId = c.liveSessionId;
		g_durable.battleGeneration = c.battleGeneration;
		g_durable.resultPath = c.resultPath;
		g_durable.claimSeq = record.seq;
		g_terminalSnapshotClaim = TerminalSnapshotClaim(); // a new command never inherits an older export
		g_log.claimInputs.reset();
		g_log.revalidatedClaimSeq = 0;
		g_inboxCachedMtime = 0; // the handler re-reads the inbox and takes the claim
		COMPANION_FAULT_KILL("kill_after_claim_ack");
		if (g_durable.withheldIds.count(c.commandId) != 0)
		{
			releaseClaimNotExecuted("claim_unverified");
		}
		else if (g_log.withdrawDuringClaim)
		{
			releaseClaimNotExecuted("withdrawn_during_claim_persistence");
		}
		else
		{
			writeEngineState("claim_acknowledged", "claim_acquired", c.commandId, c.inboxDigest, c.liveSessionId);
		}
		g_log.withdrawDuringClaim = false;
		return;
	}
	case PURPOSE_TERMINAL:
	{
		const std::string resultPath = g_durable.resultPath.empty() ? durableDirectory().resultPath : g_durable.resultPath;
		submitProjection(resultPath, record.resultJson, record.id, record.inboxSha256);
		submitInboxQuarantine(record.id, record.inboxSha256, "consumed-");
		const std::string phase = record.certainty == "uncertain" ? "terminal_uncertain_promoted" : "terminal_promoted";
		const std::string sessionId = g_durable.sessionId;
		clearDurableClaim();
		writeEngineState("idle", phase, record.id, record.inboxSha256, sessionId);
		return;
	}
	case PURPOSE_TOMBSTONE:
	{
		const Durable::CommandDirectory d = durableDirectory();
		submitInboxQuarantine(record.id, record.inboxSha256, "withdrawn-");
		submitProjection(d.resultPath, record.resultJson, record.id, record.inboxSha256);
		COMPANION_FAULT_KILL("kill_after_withdraw_tombstone");
		writeWithdrawAck(g_log.withdrawRequest, "not_executed_tombstoned", record.resultJson, "tombstoned_not_executed");
		return;
	}
	case PURPOSE_SESSION_REJECTION:
	{
		const ClaimGateContext &c = g_log.context;
		submitInboxQuarantine(c.commandId, c.inboxDigest, "foreign-session-");
		writeResultFile(c.resultPath, g_log.pendingResultJson);
		logRejectOnce(c.commandId, "STALE_SESSION");
		return;
	}
	case PURPOSE_NONE:
	default:
		return;
	}
}

static void onAppendNotWritten(bool uncertain)
{
	const AppendPurpose purpose = g_log.purpose;
	const ClaimLog::LogRecord &record = g_log.record;
	switch (purpose)
	{
	case PURPOSE_CLAIM:
		if (uncertain)
		{
			g_durable.withheldIds.insert(record.id);
			writeEngineState("claim_uncertain", "claim_write_uncertain", record.id, record.inboxSha256, g_log.context.liveSessionId);
		}
		else
		{
			// Non-terminal (§6.3.3): no effect, no result; retried while the inbox remains.
			g_inboxCachedMtime = 0;
			writeEngineState("deferred_storage", "claim_write_failed", record.id, record.inboxSha256, g_log.context.liveSessionId);
		}
		break;
	case PURPOSE_TERMINAL:
		g_durable.pinned = true;
		g_durable.nextPinnedRetryMs = Worker::monotonicMs() + 250;
		writeEngineState("terminal_pinned", uncertain ? "terminal_append_uncertain" : "terminal_append_failed",
			record.id, record.inboxSha256, g_durable.sessionId);
		break;
	case PURPOSE_TOMBSTONE:
		if (uncertain)
		{
			g_durable.withheldIds.insert(record.id);
			writeWithdrawAck(g_log.withdrawRequest, "persisting", std::string(), "persisting");
		}
		else
		{
			writeWithdrawAck(g_log.withdrawRequest, "withdraw_blocked_storage", std::string(), "deferred_storage");
		}
		break;
	case PURPOSE_SESSION_REJECTION:
		g_inboxCachedMtime = 0;
		writeEngineState("deferred_storage", "session_rejection_write_failed", record.id, record.inboxSha256, g_log.context.liveSessionId);
		break;
	case PURPOSE_NONE:
	default:
		break;
	}
	if (!uncertain)
	{
		g_log.purpose = PURPOSE_NONE;
	}
}

static void serviceAuthoritativeAppend()
{
	if (g_log.appendUncertain && !g_log.append && Worker::monotonicMs() >= g_log.nextReclassifyMs)
	{
		std::shared_ptr<AppendJob> job(new AppendJob());
		job->ownedLog = g_log.ownedLog;
		job->offset = g_log.recordOffset;
		job->line = g_log.recordLine;
		job->reclassify = true;
		if (submitOrdered(job))
		{
			g_log.append = job;
		}
	}
	if (!jobDone(g_log.append))
	{
		return;
	}
	const std::shared_ptr<AppendJob> job = g_log.append;
	g_log.append.reset();
	if (job->evidenceFound)
	{
		// §18.4.1: evidence that this id already ran, without a claim. Never executed.
		const ClaimLog::LogRecord &r = g_log.record;
		g_log.purpose = PURPOSE_NONE;
		g_durable.withheldIds.insert(r.id);
		logDurableOnce("evidence:" + r.id,
			"execution evidence without a claim; command will not execute command_id=" + shortId(r.id));
		writeEngineState("recovery_required", "execution_evidence_without_claim", r.id, r.inboxSha256, g_log.context.liveSessionId);
		return;
	}
	switch (job->outcome)
	{
	case ClaimLog::APPEND_ACKNOWLEDGED:
		g_log.appendUncertain = false;
		onAppendAcknowledged();
		return;
	case ClaimLog::APPEND_RECOVERY_REQUIRED:
		g_log.ready = false;
		g_log.integrityBlocked = true;
		g_log.blockedRetryable = false;
		g_log.blockedReason = "log_authority_uncertain";
		g_log.appendUncertain = false;
		writeEngineState("recovery_required", g_log.blockedReason, g_log.record.id,
			g_log.record.inboxSha256, g_log.context.liveSessionId);
		return;
	case ClaimLog::APPEND_UNCERTAIN:
		if (!g_log.appendUncertain)
		{
			g_log.appendUncertain = true;
			onAppendNotWritten(true);
		}
		g_log.nextReclassifyMs = Worker::monotonicMs() + 1000;
		return;
	case ClaimLog::APPEND_FAILED:
	default:
		if (g_log.appendUncertain && g_log.purpose == PURPOSE_CLAIM)
		{
			// The uncertain claim is verified absent: still never executed in this process.
			g_log.appendUncertain = false;
			g_log.purpose = PURPOSE_NONE;
			writeEngineState("deferred_until_restart", "claim_uncertain_not_applied", g_log.record.id,
				g_log.record.inboxSha256, g_log.context.liveSessionId);
			return;
		}
		g_log.appendUncertain = false;
		onAppendNotWritten(false);
		return;
	}
}

static void resetClaimLogRuntime()
{
	g_log = ClaimLogRuntime();
}

static bool resultBytesStructurallyComplete(const std::string &json)
{
	std::string::size_type first = json.find_first_not_of(" \t\r\n");
	std::string::size_type last = json.find_last_not_of(" \t\r\n");
	return first != std::string::npos && json[first] == '{' && json[last] == '}';
}

/**
 * Startup result-file reconciliation (AUDIT-10 A10-03). The latest receipt-bearing record (the last
 * claim's terminal or a tombstone) is re-projected only when the file is missing, malformed, the
 * matching advisory EXECUTING, a non-terminal for the same command, or an older command's result.
 * A newer or unordered result (a claim-free rejection or session refusal written after the receipt,
 * which the log cannot order) and any identity conflict are preserved and reported: the receipt stays
 * authoritative in the log and the withdraw service answers from it. Never re-runs a handler.
 * Returns the decision token recorded for diagnostics and tests.
 */
static std::string reconcileResultFileAtOpen(const OpenLogJob &job)
{
	const ClaimLog::LastClaimView &last = g_log.index.lastClaim;
	const ClaimLog::TerminalReceipt *receipt = last.present ? g_log.index.receiptFor(last.commandId) : 0;
	if (receipt == 0)
	{
		return last.present ? "no_receipt_for_last_claim" : "no_receipt";
	}
	std::string decision;
	bool project = false;
	if (!job.resultPresent)
	{
		decision = "missing_reprojected";
		project = true;
	}
	else
	{
		const Durable::ResultEvidence disk = Durable::readResultEvidence(job.resultJson);
		if (!disk.parsed || disk.commandId.empty() || !resultBytesStructurallyComplete(job.resultJson))
		{
			decision = "malformed_reprojected";
			project = true;
		}
		else if (disk.commandId == last.commandId)
		{
			if (disk.inboxSha256 != receipt->inboxSha256)
			{
				decision = "identity_conflict_preserved";
			}
			else if (job.resultJson == receipt->resultJson)
			{
				decision = "matching_receipt";
			}
			else if (!Durable::isTerminalResultStatus(disk.status))
			{
				decision = disk.status == "EXECUTING" ? "matching_executing_reprojected" : "matching_nonterminal_reprojected";
				project = true;
			}
			else
			{
				decision = "matching_terminal_differs_preserved"; // receipt precedence (projectResultFile)
			}
		}
		else
		{
			const ClaimLog::TerminalReceipt *diskReceipt = g_log.index.receiptFor(disk.commandId);
			if (diskReceipt != 0 && diskReceipt->seq < receipt->seq)
			{
				decision = "older_result_reprojected";
				project = true;
			}
			else if (diskReceipt == 0 && g_log.index.importedFromJournal.count(disk.commandId) != 0)
			{
				decision = "older_imported_result_reprojected"; // imported history precedes every log record
				project = true;
			}
			else if (diskReceipt != 0)
			{
				decision = "newer_result_preserved";
			}
			else
			{
				decision = "unordered_result_preserved";
			}
		}
	}
	if (project)
	{
		submitProjection(job.dir.resultPath, receipt->resultJson, last.commandId, receipt->inboxSha256);
	}
	if (decision != "matching_receipt")
	{
		logDurableOnce("startup-result:" + decision + ":" + last.commandId,
			"result file at startup: " + decision + " (last receipt command_id=" + shortId(last.commandId) + ")");
	}
	return decision;
}

static void serviceClaimLogOpen(const std::string &sessionId)
{
	const std::string dir = snapshotDirectory();
	if (dir.empty())
	{
		return;
	}
	if (g_log.dir != dir)
	{
		if (!g_log.dir.empty() && (g_log.append || g_log.openJob))
		{
			return; // finish the old directory's work first
		}
		resetClaimLogRuntime();
		g_log.dir = dir;
	}
	if (g_log.ready || g_log.integrityBlocked)
	{
		return;
	}
	if (!g_log.openJob && Worker::monotonicMs() >= g_log.nextOpenAttemptMs)
	{
		std::shared_ptr<OpenLogJob> job(new OpenLogJob());
		job->dir = durableDirectory();
		job->nowIso = Durable::nowIsoUtc();
		job->instance = Durable::newJournalInstanceId();
		if (submitOrdered(job))
		{
			g_log.openJob = job;
		}
	}
	if (!jobDone(g_log.openJob))
	{
		return;
	}
	const std::shared_ptr<OpenLogJob> job = g_log.openJob;
	g_log.openJob.reset();
	if (job->outcome.ready)
	{
		g_log.ready = true;
		g_log.ownedLog = job->outcome.ownedLog;
		g_log.index = std::move(job->outcome.load.index);
		g_log.bytes = job->outcome.load.validBytes;
		g_log.blockedReason.clear();
		g_log.knownResultJson = job->resultPresent ? job->resultJson : std::string();
		g_log.publishedResultJson = g_log.knownResultJson; // read from disk by the open job
		g_log.startupResultDecision = reconcileResultFileAtOpen(*job);
		logDurableOnce(std::string("log-open:") + ClaimLog::startupDecisionToken(job->outcome.decision) + ":" + dir,
			std::string("command claim log ready (") + ClaimLog::startupDecisionToken(job->outcome.decision) + ", " +
			job->outcome.reason + ")");
		return;
	}
	g_log.knownResultJson = job->resultPresent ? job->resultJson : std::string();
	g_log.blockedReason = job->outcome.reason;
	g_log.blockedRetryable = job->outcome.retryable;
	g_log.integrityBlocked = !job->outcome.retryable;
	g_log.nextOpenAttemptMs = Worker::monotonicMs() + (job->outcome.retryable ? 1000 : 5000);
	logDurableOnce("log-blocked:" + job->outcome.reason,
		"command claim log " + std::string(job->outcome.retryable ? "unavailable" : "integrity: recovery required") +
		" (" + job->outcome.reason + "); no command will execute");
	writeEngineState(job->outcome.retryable ? "deferred_storage" : "recovery_required", job->outcome.reason,
		std::string(), std::string(), sessionId);
}

/// Worker bookkeeping each tick and each Geoscape/Basescape frame.
static void serviceClaimLog(const std::string &sessionId)
{
	serviceClaimLogOpen(sessionId);
	if (g_log.pendingProjection && submitOrdered(g_log.pendingProjection, true))
	{
		g_log.knownResultJson = g_log.pendingProjection->json;
		g_log.lastProjectionSubmitted = g_log.pendingProjection->json;
		g_log.projectionInFlight = g_log.pendingProjection;
		g_log.pendingProjection.reset();
	}
	serviceResultProjection(sessionId);
	if (g_log.ready)
	{
		serviceAuthoritativeAppend();
	}
	if (!g_log.integrityBlocked && Worker::stalled())
	{
		if (!g_log.stallReported)
		{
			g_log.stallReported = true;
			logDurableOnce("worker-stall", "persistence worker stalled (storage not responding)");
			writeEngineState("persisting_stalled", "storage_not_responding", g_durable.commandId, g_durable.inboxDigest, sessionId);
		}
	}
	else
	{
		g_log.stallReported = false;
	}
}

static bool claimContextMatches(const ClaimGateContext &c)
{
	return c.commandId == g_durable.commandId && c.inboxDigest == g_durable.inboxDigest &&
		c.commandSessionId == g_durable.sessionId && c.turn == g_durable.turn &&
		c.liveSessionId == g_durable.liveSessionId && c.battleInitialized &&
		c.battleGeneration == g_durable.battleGeneration;
}

static void submitResolutionTerminal(const std::string &json)
{
	submitClaimTerminal(json);
}

/// §6.3.7: an unresolved claim this process does not own is resolved from the log alone.
static void resolveUnresolvedClaim(const std::string &resultPath, const std::string &liveSessionId)
{
	if (!g_log.ready || g_log.append || g_log.appendUncertain || g_log.pendingProjection)
	{
		return;
	}
	const ClaimLog::LastClaimView &c = g_log.index.lastClaim;
	if (!c.present || !Durable::isUnresolvedClaimPhase(c.phase))
	{
		return;
	}
	if (g_durable.claimActive && g_durable.commandId == c.commandId)
	{
		return;
	}
	clearDurableClaim();
	g_durable.claimActive = true;
	g_durable.handed = true; // a previous process may have started the effect
	g_durable.commandId = c.commandId;
	g_durable.inboxDigest = c.inboxSha256;
	g_durable.sessionId = c.sessionId;
	g_durable.commandType = c.commandType;
	g_durable.turn = c.turn;
	g_durable.claimSeq = c.seq;
	g_durable.resultPath = resultPath;
	g_durable.liveSessionId = liveSessionId;
	if (g_active.inFlight && g_active.commandId == c.commandId)
	{
		// Orphan rehydration (melee, directed fire) resumed it; its terminal resolves the claim.
		return;
	}
	const Durable::ResultEvidence e = Durable::readResultEvidence(g_log.knownResultJson);
	if (e.parsed && e.commandId == c.commandId && Durable::isTerminalResultStatus(e.status) &&
	    (e.inboxSha256 == c.inboxSha256 || e.inboxSha256.empty()))
	{
		// The previous runtime's receipt survived; only its log record was lost (legacy import).
		submitResolutionTerminal(g_log.knownResultJson);
		return;
	}
	logDurableOnce("uncertain:" + c.commandId,
		"unresolved claim after restart: recording an uncertain outcome command_id=" + shortId(c.commandId));
	submitResolutionTerminal(Durable::buildUncertainTerminalJson(
		c.commandId, c.commandType, c.sessionId, c.inboxSha256, c.sessionId != liveSessionId));
}

/// Unhanded acknowledged claims never execute later (§19.3): released when the handler did not
/// take them promptly, or when the battle they were made for is gone.
static void serviceUnhandedClaim(const std::string &liveSessionId, bool battleInitialized)
{
	if (!g_durable.claimActive || g_durable.handed || g_durable.terminalPending)
	{
		return;
	}
	if (!battleInitialized || liveSessionId != g_durable.liveSessionId || g_battleGeneration != g_durable.battleGeneration)
	{
		releaseClaimNotExecuted("battle_context_changed");
		return;
	}
	if (!Worker::asyncEnabled() && ++g_durable.unhandedServices > 3)
	{
		releaseClaimNotExecuted("claim_not_taken");
	}
}

/// Start of each tick: log bookkeeping, pinned terminal retry, unhanded and abandoned claims,
/// restart resolution.
static void serviceDurableCommandState(const std::string &resultPath, const std::string &liveSessionId, bool battleInitialized)
{
	serviceClaimLog(liveSessionId);
	if (!g_log.ready)
	{
		return;
	}
	if (g_durable.claimActive && g_durable.pinned && !g_log.append && !g_log.appendUncertain &&
	    Worker::monotonicMs() >= g_durable.nextPinnedRetryMs)
	{
		submitClaimTerminal(g_durable.pinnedJson);
		return;
	}
	if (g_durable.claimActive && !g_durable.handed)
	{
		serviceUnhandedClaim(liveSessionId, battleInitialized);
		return;
	}
	if (g_durable.claimActive && !g_durable.terminalPending && !g_active.inFlight)
	{
		// A handler returned after the claim without a terminal: never leave the claim open.
		logDurableOnce("abandoned:" + g_durable.commandId,
			"claim ended without a terminal result; recording an uncertain outcome command_id=" + shortId(g_durable.commandId));
		submitClaimTerminal(Durable::buildUncertainTerminalJson(
			g_durable.commandId, g_durable.commandType, g_durable.sessionId, g_durable.inboxDigest,
			g_durable.sessionId != liveSessionId));
		return;
	}
	if (battleInitialized && !liveSessionId.empty())
	{
		resolveUnresolvedClaim(resultPath, liveSessionId);
	}
}

/// G5 refusal (§6.3.4, §18.4.5): the session refusal is recorded first, then the inbox is
/// quarantined and the terminal projected. Unclaimed: the id stays free for its own session.
static void refuseForeignSessionCommand(const ClaimGateContext &c)
{
	ClaimLog::LogRecord r;
	r.kind = "session_rejection";
	r.id = c.commandId;
	r.sessionId = c.commandSessionId;
	r.inboxSha256 = c.inboxDigest;
	r.reason = "STALE_SESSION";
	r.at = Durable::nowIsoUtc();
	g_log.context = c;
	g_log.pendingResultJson = buildRejectedJson(c, "STALE_SESSION", "Command session does not match the live battle session.",
		"inbox_quarantined");
	if (!submitAppend(PURPOSE_SESSION_REJECTION, r, false))
	{
		return;
	}
	serviceAuthoritativeAppend();
}

static Durable::ResultEvidence knownEvidenceFor(const std::string &commandId, std::string *json)
{
	const ClaimLog::TerminalReceipt *receipt = g_log.index.receiptFor(commandId);
	if (receipt != 0)
	{
		*json = receipt->resultJson;
		return Durable::readResultEvidence(*json);
	}
	*json = g_log.knownResultJson;
	return Durable::readResultEvidence(*json);
}

/**
 * The single pre-effect gate (§6.3.2–6.3.3, §18.4.1, §19.3). Returns true only when this process
 * holds an acknowledged claim for the command and the handler's context still matches it; every
 * game-state mutation follows. A claim being persisted makes the handler wait (return false) and
 * re-run on a later tick, where its own validation runs again on the game thread.
 */
static bool acquireCommandClaim(const ClaimGateContext &gateIn)
{
	ClaimGateContext c = gateIn;
	c.battleGeneration = g_battleGeneration;
	if (durableDirectory().dir.empty())
	{
		return false;
	}
	serviceClaimLog(c.liveSessionId);
	if (!g_log.ready)
	{
		writeEngineState(g_log.blockedReason.empty() ? "persisting" : (g_log.blockedRetryable ? "deferred_storage" : "recovery_required"),
			g_log.blockedReason.empty() ? "claim_log_opening" : g_log.blockedReason, c.commandId, c.inboxDigest, c.liveSessionId);
		return false;
	}
	if (g_durable.withheldIds.count(c.commandId) != 0)
	{
		return false;
	}
	if (g_durable.claimActive && !g_durable.handed && g_durable.commandId == c.commandId && !g_durable.terminalPending)
	{
		if (Worker::asyncEnabled() && g_log.revalidatedClaimSeq != g_durable.claimSeq)
		{
			return false;
		}
		if (claimContextMatches(c))
		{
			g_durable.handed = true;
			writeEngineState("claimed", "claim_acquired", c.commandId, c.inboxDigest, c.liveSessionId);
			COMPANION_FAULT_KILL("kill_after_claim");
			return true;
		}
		releaseClaimNotExecuted("claim_context_changed");
		return false;
	}
	if (g_log.append || g_log.appendUncertain)
	{
		if (g_log.purpose == PURPOSE_CLAIM && g_log.context.commandId == c.commandId)
		{
			writeEngineState(g_log.appendUncertain ? "claim_uncertain" : "claim_pending",
				g_log.appendUncertain ? "claim_write_uncertain" : "claim_persisting", c.commandId, c.inboxDigest, c.liveSessionId);
		}
		return false;
	}
	if (g_durable.pinned)
	{
		return false;
	}

	std::string existingResultJson;
	Durable::ClaimGateInput in;
	in.commandId = c.commandId;
	in.inboxSha256 = c.inboxDigest;
	in.sessionId = c.commandSessionId;
	in.commandType = c.commandType;
	in.journaled = g_log.index.isConsumed(c.commandId);
	in.lastClaimPresent = g_log.index.lastClaim.present;
	in.lastClaimCommandId = g_log.index.lastClaim.commandId;
	in.lastClaimPhase = g_log.index.lastClaim.phase;
	in.pinnedTerminalForId = g_durable.pinned && g_durable.commandId == c.commandId;
	in.inFlightForId = g_active.inFlight && g_active.commandId == c.commandId;
	in.result = knownEvidenceFor(c.commandId, &existingResultJson);
	in.backupEvidenceForId = false; // looked up by the worker before the claim is written
	in.sessionRejectedForId = g_log.index.sessionRejected(c.commandSessionId, c.commandId);
	in.engineStateTombstonedForId = false; // tombstones are log records

	const Durable::ClaimGateDecision decision = Durable::evaluateClaimGate(in);
	switch (decision)
	{
	case Durable::CLAIM_GATE_PROCEED:
		break;
	case Durable::CLAIM_GATE_CONFLICT_PRESERVE:
		applyDuplicateInboxDecision(CompanionCommandRuntimeSupport::DUPLICATE_INBOX_CONFLICT_PRESERVE,
			c.commandId, c.inboxDigest, c.resultPath, c.conflictPath, existingResultJson,
			0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
		return false;
	case Durable::CLAIM_GATE_CONSUMED_NOTE:
	{
		std::string priorCommandId;
		std::string priorStatus;
		CompanionCommandRuntimeSupport::parseTacticalResultBinding(existingResultJson, &priorCommandId, &priorStatus, 0);
		if (g_durable.loggedKeys.insert("consumed-note:" + c.commandId).second)
		{
			recordDuplicateResultIdentityConflict(c.conflictPath, c.commandId, "consumed_receipt_superseded",
				priorCommandId, priorStatus, c.inboxDigest);
		}
		return false;
	}
	case Durable::CLAIM_GATE_RESOLVE_LAST_CLAIM:
		if (c.battleInitialized && !c.liveSessionId.empty())
		{
			resolveUnresolvedClaim(c.resultPath, c.liveSessionId);
		}
		return false;
	case Durable::CLAIM_GATE_REPROMOTE_PINNED:
		return false; // serviceDurableCommandState retries the pinned terminal
	case Durable::CLAIM_GATE_RECOVERY_REQUIRED:
		logDurableOnce("evidence:" + c.commandId,
			"execution evidence without a claim; command will not execute command_id=" + shortId(c.commandId));
		writeEngineState("recovery_required", "execution_evidence_without_claim", c.commandId, c.inboxDigest, c.liveSessionId);
		return false;
	case Durable::CLAIM_GATE_NO_OP:
		if (g_log.knownResultJson.empty())
		{
			submitProjection(c.resultPath, existingResultJson, c.commandId, c.inboxDigest);
		}
		return false;
	case Durable::CLAIM_GATE_SESSION_REJECTED:
	case Durable::CLAIM_GATE_WAIT_IN_FLIGHT:
	case Durable::CLAIM_GATE_WAIT_OTHER_CLAIM:
	default:
		logDurableOnce(std::string("gate:") + Durable::claimGateDecisionToken(decision) + ":" + c.commandId,
			std::string("claim gate ") + Durable::claimGateDecisionToken(decision) + " command_id=" + shortId(c.commandId));
		return false;
	}

	// G5: session binding, before the id can enter the namespace.
	if (!c.battleInitialized || c.liveSessionId.empty())
	{
		writeEngineState("waiting_for_battle", "battle_not_initialized", c.commandId, c.inboxDigest, c.liveSessionId);
		return false;
	}
	if (c.commandSessionId != c.liveSessionId)
	{
		refuseForeignSessionCommand(c);
		return false;
	}

	ClaimLog::LogRecord r;
	r.kind = "claim";
	r.id = c.commandId;
	r.sessionId = c.commandSessionId;
	r.commandType = c.commandType;
	r.turn = c.turn;
	r.inboxSha256 = c.inboxDigest;
	r.at = Durable::nowIsoUtc();
	g_log.context = c;
	g_log.withdrawDuringClaim = false;
	if (!submitAppend(PURPOSE_CLAIM, r, true))
	{
		return false;
	}
	serviceAuthoritativeAppend();
	if (!Worker::asyncEnabled() && g_durable.claimActive && !g_durable.handed && !g_durable.terminalPending &&
	    g_durable.commandId == c.commandId && claimContextMatches(c))
	{
		g_durable.handed = true; // inline completion: same tick
		writeEngineState("claimed", "claim_acquired", c.commandId, c.inboxDigest, c.liveSessionId);
		COMPANION_FAULT_KILL("kill_after_claim");
		return true;
	}
	if (g_log.append)
	{
		writeEngineState("claim_pending", "claim_persisting", c.commandId, c.inboxDigest, c.liveSessionId);
	}
	return false;
}

// ---------------------------------------------------------------------------------------------
// Withdraw handshake (§6.6.2 corrected by §18.5, §19.3). Serviced on the main thread between
// command ticks: in Battlescape from tick(), in Geoscape/Basescape from serviceWithdrawOutsideBattle().
// It never performs or interrupts gameplay; it acts only on commands that are not executing. The
// request file is read by the worker; acknowledgements are advisory and follow the durable record.
// ---------------------------------------------------------------------------------------------

const long long WITHDRAW_PID_CREATION_TOLERANCE_MS = 2000; // Node PID_CREATION_BIND_TOLERANCE_MS
const std::string::size_type WITHDRAW_RECEIPT_MAX_BYTES = 16 * 1024;

static bool parseWithdrawRequest(const std::string &json, WithdrawRequest *out)
{
	*out = WithdrawRequest();
	return CompanionJsonLite::extractJsonStringField(json, "command_id", &out->commandId) &&
		CompanionCommandCore::isValidCommandIdFormat(out->commandId) &&
		CompanionJsonLite::extractJsonStringField(json, "inbox_sha256", &out->inboxSha256) &&
		CompanionJsonLite::extractJsonStringField(json, "session_id", &out->sessionId) &&
		CompanionJsonLite::extractJsonInt64Field(json, "engine_pid", &out->enginePid) &&
		CompanionJsonLite::extractJsonInt64Field(json, "engine_creation_ms", &out->engineCreationMs) &&
		CompanionJsonLite::extractJsonStringField(json, "nonce", &out->nonce) && !out->nonce.empty() &&
		CompanionJsonLite::extractJsonStringField(json, "requested_at", &out->requestedAt);
}

static bool isFinalWithdrawDisposition(const std::string &disposition)
{
	static const std::string blocked = "withdraw_blocked";
	return disposition != "executing" && disposition != "persisting" && disposition.compare(0, blocked.size(), blocked) != 0;
}

static void writeWithdrawAck(const WithdrawRequest &r, const std::string &disposition, const std::string &receiptJson,
	const std::string &state)
{
	const Durable::EngineProcessIdentity me = Durable::currentEngineProcessIdentity();
	std::string receipt = "null";
	if (!receiptJson.empty() && receiptJson.size() <= WITHDRAW_RECEIPT_MAX_BYTES && receiptJson.find('{') != std::string::npos)
	{
		receipt = receiptJson;
		while (!receipt.empty() && (receipt[receipt.size() - 1] == '\n' || receipt[receipt.size() - 1] == '\r'))
		{
			receipt.erase(receipt.size() - 1);
		}
	}
	if (g_withdraw.lastNonce != r.nonce || g_withdraw.lastDisposition != disposition)
	{
		++g_withdraw.ackSeq;
	}
	std::ostringstream ack;
	ack << "{\"command_id\": \"" << Durable::escapeJsonString(r.commandId) << "\""
	    << ", \"inbox_sha256\": \"" << Durable::escapeJsonString(r.inboxSha256) << "\""
	    << ", \"session_id\": \"" << Durable::escapeJsonString(r.sessionId) << "\""
	    << ", \"engine_pid\": " << r.enginePid
	    << ", \"engine_creation_ms\": " << r.engineCreationMs
	    << ", \"nonce\": \"" << Durable::escapeJsonString(r.nonce) << "\""
	    << ", \"requested_at\": \"" << Durable::escapeJsonString(r.requestedAt) << "\""
	    << ", \"disposition\": \"" << disposition << "\""
	    << ", \"ack_seq\": " << g_withdraw.ackSeq
	    << ", \"acked_by_engine_pid\": " << me.pid
	    << ", \"acked_by_engine_creation_ms\": " << me.creationMs
	    << ", \"acked_at\": \"" << Durable::nowIsoUtc() << "\""
	    << ", \"receipt\": " << receipt << "}";
	g_withdraw.lastNonce = r.nonce;
	g_withdraw.lastDisposition = disposition;
	g_withdraw.lastAckJson = ack.str();
	writeEngineState(state, "withdraw_" + disposition, r.commandId, r.inboxSha256, r.sessionId);
	logDurableOnce("withdraw:" + r.nonce + ":" + disposition,
		"withdraw request command_id=" + shortId(r.commandId) + " disposition=" + disposition);
}

/// The durable receipt for the id: the log first, then (legacy) the result file as last known.
static std::string receiptFor(const std::string &commandId, const std::string &digest)
{
	const ClaimLog::TerminalReceipt *receipt = g_log.index.receiptFor(commandId);
	if (receipt != 0)
	{
		return receipt->inboxSha256 == digest ? receipt->resultJson : std::string();
	}
	if (g_log.index.isConsumed(commandId))
	{
		// Imported from the legacy journal: the receipt (if any) is the result file of that era.
		const Durable::ResultEvidence e = Durable::readResultEvidence(g_log.knownResultJson);
		if (e.parsed && e.commandId == commandId && Durable::isTerminalResultStatus(e.status) &&
		    (e.inboxSha256 == digest || e.inboxSha256.empty()))
		{
			return g_log.knownResultJson;
		}
	}
	return std::string();
}

static void processWithdrawRequest(const std::string &requestJson, const std::string &liveSessionId, bool inBattle)
{
	WithdrawRequest r;
	if (!parseWithdrawRequest(requestJson, &r))
	{
		logDurableOnce("withdraw-malformed", "withdraw request malformed; ignored");
		return;
	}
	if (r.nonce == g_withdraw.lastNonce && isFinalWithdrawDisposition(g_withdraw.lastDisposition))
	{
		return; // already answered; the ack stays in the engine state
	}
	// §18.5.1: service only a request bound to this engine incarnation.
	const Durable::EngineProcessIdentity me = Durable::currentEngineProcessIdentity();
	const long long skew = r.engineCreationMs > me.creationMs ? r.engineCreationMs - me.creationMs : me.creationMs - r.engineCreationMs;
	if (r.enginePid != static_cast<long long>(me.pid) || skew > WITHDRAW_PID_CREATION_TOLERANCE_MS)
	{
		writeWithdrawAck(r, "identity_mismatch", std::string(), "idle");
		return;
	}
	if (!g_log.ready)
	{
		// A terminal receipt in the result file is an answer that needs no claim log (§18.4.1).
		const Durable::ResultEvidence e = Durable::readResultEvidence(g_log.knownResultJson);
		if (e.parsed && e.commandId == r.commandId && Durable::isTerminalResultStatus(e.status) &&
		    (e.inboxSha256 == r.inboxSha256 || e.inboxSha256.empty()))
		{
			writeWithdrawAck(r, withdrawDispositionForReceipt(g_log.knownResultJson), g_log.knownResultJson, "idle");
			return;
		}
		if (!g_log.blockedReason.empty() && !g_log.blockedRetryable)
		{
			writeWithdrawAck(r, "withdraw_blocked_recovery_required", std::string(), "recovery_required");
		}
		else
		{
			writeWithdrawAck(r, "persisting", std::string(), "persisting");
		}
		return;
	}

	// Executing in this process: wait for it, never interrupt (§18.5.3).
	if (g_active.inFlight && g_active.commandId == r.commandId)
	{
		writeWithdrawAck(r, "executing", std::string(), "executing");
		return;
	}
	// A record for this id is being persisted: answer once it is durable (§19.3 `persisting`).
	if ((g_log.append || g_log.appendUncertain) && g_log.record.id == r.commandId)
	{
		if (g_log.purpose == PURPOSE_CLAIM)
		{
			g_log.withdrawDuringClaim = true;
		}
		writeWithdrawAck(r, "persisting", std::string(), "persisting");
		return;
	}
	if (g_durable.claimActive && g_durable.commandId == r.commandId)
	{
		if (!g_durable.handed && !g_durable.terminalPending)
		{
			releaseClaimNotExecuted("withdrawn_before_handover");
			writeWithdrawAck(r, "persisting", std::string(), "persisting");
			return;
		}
		if (g_durable.terminalPending || g_durable.pinned)
		{
			writeWithdrawAck(r, "persisting", std::string(), "persisting");
			return;
		}
		writeWithdrawAck(r, "executing", std::string(), "executing");
		return;
	}

	// A durable terminal receipt for the id is the answer (§18.4.1).
	const std::string receipt = receiptFor(r.commandId, r.inboxSha256);
	if (!receipt.empty())
	{
		const std::string disposition = withdrawDispositionForReceipt(receipt);
		if (disposition == "not_executed_tombstoned")
		{
			submitInboxQuarantine(r.commandId, r.inboxSha256, "withdrawn-");
		}
		writeWithdrawAck(r, disposition, receipt, "idle");
		return;
	}

	if (g_log.index.isConsumed(r.commandId))
	{
		const ClaimLog::LastClaimView &lc = g_log.index.lastClaim;
		if (lc.present && lc.commandId == r.commandId && Durable::isUnresolvedClaimPhase(lc.phase))
		{
			// Claimed with no outcome (restart): §6.3.7, answered once its terminal is durable.
			if (inBattle && liveSessionId.empty())
			{
				writeWithdrawAck(r, "withdraw_blocked_waiting_for_battle", std::string(), "waiting_for_battle");
				return;
			}
			resolveUnresolvedClaim(durableDirectory().resultPath, liveSessionId);
			const std::string resolved = receiptFor(r.commandId, r.inboxSha256);
			if (!resolved.empty())
			{
				writeWithdrawAck(r, withdrawDispositionForReceipt(resolved), resolved, "idle");
				return;
			}
			writeWithdrawAck(r, "persisting", std::string(), "persisting");
			return;
		}
		// Consumed earlier and its receipt is gone (legacy import): it can never execute again,
		// but this engine cannot say what happened. The embedded uncertain outcome is not promoted.
		writeWithdrawAck(r, "terminal_uncertain",
			Durable::buildUncertainTerminalJson(r.commandId, std::string(), r.sessionId, r.inboxSha256, r.sessionId != liveSessionId),
			"idle");
		return;
	}

	// Not claimed and not executing: the tombstone (with its complete receipt) is the record.
	if (!g_log.index.slotFree())
	{
		writeWithdrawAck(r, "withdraw_blocked_other_claim", std::string(), "claimed");
		return;
	}
	if (g_log.append || g_log.appendUncertain || g_durable.withheldIds.count(r.commandId) != 0)
	{
		writeWithdrawAck(r, "persisting", std::string(), "persisting");
		return;
	}
	ClaimGateContext c;
	c.commandId = r.commandId;
	c.inboxDigest = r.inboxSha256;
	c.commandSessionId = r.sessionId;
	c.commandType = "UNKNOWN";
	c.liveSessionId = liveSessionId;
	c.battleInitialized = inBattle;
	c.resultPath = durableDirectory().resultPath;
	std::string inboxDigest;
	if (!g_lastInboxBytes.empty() && CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(g_lastInboxBytes, &inboxDigest) &&
	    inboxDigest == r.inboxSha256)
	{
		CompanionJsonLite::extractJsonStringField(g_lastInboxBytes, "command_type", &c.commandType);
		CompanionJsonLite::tryExtractJsonIntField(g_lastInboxBytes, "turn", &c.turn);
	}
	const std::string json = buildRejectedJson(c, "WITHDRAWN_BEFORE_EXECUTION",
		"The order was withdrawn before it was carried out.", "consumed");
	ClaimLog::LogRecord t;
	t.kind = "tombstone";
	t.id = r.commandId;
	t.sessionId = r.sessionId;
	t.commandType = c.commandType;
	t.turn = c.turn;
	t.inboxSha256 = r.inboxSha256;
	t.reason = "withdrawn_by_node";
	t.resultJson = json;
	t.resultSha256 = Durable::sha256HexOf(json);
	t.at = Durable::nowIsoUtc();
	g_log.context = c;
	g_log.withdrawRequest = r;
	if (!submitAppend(PURPOSE_TOMBSTONE, t, false))
	{
		writeWithdrawAck(r, "persisting", std::string(), "persisting");
		return;
	}
	serviceAuthoritativeAppend();
	if (g_log.append)
	{
		writeWithdrawAck(r, "persisting", std::string(), "persisting");
	}
}

static void serviceWithdrawRequest(const std::string &liveSessionId, bool inBattle)
{
	if (jobDone(g_log.withdrawRead))
	{
		const std::shared_ptr<ReadFileJob> job = g_log.withdrawRead;
		g_log.withdrawRead.reset();
		if (job->present)
		{
			processWithdrawRequest(job->bytes, liveSessionId, inBattle);
		}
	}
	if (g_log.withdrawRead)
	{
		return;
	}
	// Called every frame from Geoscape/Basescape and every command tick in battle: look for a
	// request at most every 250 ms (well inside Node's 30 s acknowledgement wait).
	const long long now = Worker::monotonicMs();
	if (g_log.lastWithdrawPollMs != 0 && now - g_log.lastWithdrawPollMs < 250)
	{
		return;
	}
	g_log.lastWithdrawPollMs = now;
	const Durable::CommandDirectory d = durableDirectory();
	if (d.dir.empty())
	{
		return;
	}
	std::shared_ptr<ReadFileJob> job(new ReadFileJob());
	job->path = d.withdrawPath;
	if (!submitOrdered(job))
	{
		return;
	}
	g_log.withdrawRead = job;
	if (jobDone(g_log.withdrawRead))
	{
		g_log.withdrawRead.reset();
		if (job->present)
		{
			processWithdrawRequest(job->bytes, liveSessionId, inBattle);
		}
	}
}

/// Consumed-id membership from the claim log index (no journal reads on the tick path).
static bool commandIdConsumed(const std::string &commandId)
{
	return g_log.ready && g_log.index.isConsumed(commandId);
}


void fillBindingValidationInput(
	CompanionCommandCore::TacticalCommandBindingValidationInput *input,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	bool battleInitialized,
	const std::string &sessionId,
	const std::string &commandSnapshotSha256,
	const std::string &commandSessionId,
	int commandTurn,
	int commandStateVersion,
	int actorUnitId,
	bool actorIsPlayerSoldier,
	bool actorAlive,
	bool actorAiControlled,
	bool humanOverrideRevoked)
{
	input->executorEnabled = true;
	input->playerTurn = battle->getSide() == FACTION_PLAYER;
	input->battleBusy = game->isBusy();
	input->battleInitialized = battleInitialized;
	input->debugMode = battle->getDebugMode();
	input->unitsFalling = battle->getUnitsFalling();
	input->sessionId = sessionId;
	input->turn = battle->getTurn();
	input->lastSnapshotSha256 = g_lastSnapshotSha256;
	input->commandSnapshotSha256 = commandSnapshotSha256;
	input->commandSessionId = commandSessionId;
	input->commandTurn = commandTurn;
	input->commandStateVersion = commandStateVersion;
	input->lastExportedStateVersion = g_lastExportedStateVersion;
	input->actorUnitId = actorUnitId;
	input->actorIsPlayerSoldier = actorIsPlayerSoldier;
	input->actorAlive = actorAlive;
	input->actorAiControlled = actorAiControlled;
	input->duplicateCommandId = false;
	input->priorCommandNonTerminal = g_active.inFlight;
	input->humanOverrideRevoked = humanOverrideRevoked;
}

static void fillHwpRemoteAuthorityInput(
	CompanionTacticalHwpAuthorityCore::HwpRemoteAuthorityInput *out,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &controlJson,
	bool controlReadOk,
	const std::string &sessionId,
	const CompanionCommandCore::HwpTurnCommandParsed &parsed,
	BattleUnit *actor)
{
	if (out == 0)
	{
		return;
	}
	*out = {};
	out->campaign = campaign;
	out->battle = battle;
	out->actorUnitId = parsed.actorUnitId;
	out->controlFileJson = controlJson;
	out->controlFileReadOk = controlReadOk;
	out->battleSessionId = sessionId;
	out->relayCampaignId = campaign != 0 ? campaign->getCompanionCampaignId() : std::string();
	out->relayTacticalBattleId = battle != 0 ? battle->getCompanionTacticalBattleId() : std::string();
	out->commandSnapshotSha256 = parsed.snapshotSha256;
	out->lastSnapshotSha256 = g_lastSnapshotSha256;
	out->commandSessionId = parsed.sessionId;
	out->commandTurn = parsed.turn;
	out->turn = battle != 0 ? battle->getTurn() : 0;
	out->commandStateVersion = parsed.stateVersion;
	out->lastExportedStateVersion = g_lastExportedStateVersion;
	out->battleInitialized = battleInitialized;
	out->playerTurn = battle != 0 && battle->getSide() == FACTION_PLAYER;
	out->battleBusy = game != 0 && game->isBusy();
	out->unitsFalling = battle != 0 && battle->getUnitsFalling();
	out->requireBindingFreshness = true;
	out->actorNativeActionInProgress = false;
	if (actor != 0 && game != 0)
	{
		const int status = actor->getStatus();
		out->actorNativeActionInProgress = game->isBusy() &&
			(status == STATUS_WALKING || status == STATUS_TURNING);
	}
}

static void fillHwpRemoteAuthorityInput(
	CompanionTacticalHwpAuthorityCore::HwpRemoteAuthorityInput *out,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &controlJson,
	bool controlReadOk,
	const std::string &sessionId,
	const CompanionCommandCore::HwpFireCommandParsed &parsed,
	BattleUnit *actor)
{
	if (out == 0)
	{
		return;
	}
	*out = {};
	out->campaign = campaign;
	out->battle = battle;
	out->actorUnitId = parsed.actorUnitId;
	out->controlFileJson = controlJson;
	out->controlFileReadOk = controlReadOk;
	out->battleSessionId = sessionId;
	out->relayCampaignId = campaign != 0 ? campaign->getCompanionCampaignId() : std::string();
	out->relayTacticalBattleId = battle != 0 ? battle->getCompanionTacticalBattleId() : std::string();
	out->commandSnapshotSha256 = parsed.snapshotSha256;
	out->lastSnapshotSha256 = g_lastSnapshotSha256;
	out->commandSessionId = parsed.sessionId;
	out->commandTurn = parsed.turn;
	out->turn = battle != 0 ? battle->getTurn() : 0;
	out->commandStateVersion = parsed.stateVersion;
	out->lastExportedStateVersion = g_lastExportedStateVersion;
	out->battleInitialized = battleInitialized;
	out->playerTurn = battle != 0 && battle->getSide() == FACTION_PLAYER;
	out->battleBusy = game != 0 && game->isBusy();
	out->unitsFalling = battle != 0 && battle->getUnitsFalling();
	out->requireBindingFreshness = true;
	out->actorNativeActionInProgress = false;
	if (actor != 0 && game != 0)
	{
		const int status = actor->getStatus();
		out->actorNativeActionInProgress = game->isBusy() &&
			(status == STATUS_WALKING || status == STATUS_TURNING);
	}
}

static void fillHwpRemoteAuthorityInput(
	CompanionTacticalHwpAuthorityCore::HwpRemoteAuthorityInput *out,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &controlJson,
	bool controlReadOk,
	const std::string &sessionId,
	const CompanionCommandCore::HwpGuidedLaunchCommandParsed &parsed,
	BattleUnit *actor)
{
	if (out == 0)
	{
		return;
	}
	*out = {};
	out->campaign = campaign;
	out->battle = battle;
	out->actorUnitId = parsed.actorUnitId;
	out->controlFileJson = controlJson;
	out->controlFileReadOk = controlReadOk;
	out->battleSessionId = sessionId;
	out->relayCampaignId = campaign != 0 ? campaign->getCompanionCampaignId() : std::string();
	out->relayTacticalBattleId = battle != 0 ? battle->getCompanionTacticalBattleId() : std::string();
	out->commandSnapshotSha256 = parsed.snapshotSha256;
	out->lastSnapshotSha256 = g_lastSnapshotSha256;
	out->commandSessionId = parsed.sessionId;
	out->commandTurn = parsed.turn;
	out->turn = battle != 0 ? battle->getTurn() : 0;
	out->commandStateVersion = parsed.stateVersion;
	out->lastExportedStateVersion = g_lastExportedStateVersion;
	out->battleInitialized = battleInitialized;
	out->playerTurn = battle != 0 && battle->getSide() == FACTION_PLAYER;
	out->battleBusy = game != 0 && game->isBusy();
	out->unitsFalling = battle != 0 && battle->getUnitsFalling();
	out->requireBindingFreshness = true;
	out->actorNativeActionInProgress = false;
	if (actor != 0 && game != 0)
	{
		const int status = actor->getStatus();
		out->actorNativeActionInProgress = game->isBusy() &&
			(status == STATUS_WALKING || status == STATUS_TURNING);
	}
}

static void fillHwpRemoteAuthorityInput(
	CompanionTacticalHwpAuthorityCore::HwpRemoteAuthorityInput *out,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &controlJson,
	bool controlReadOk,
	const std::string &sessionId,
	const CompanionCommandCore::MoveCommandParsed &parsed,
	BattleUnit *actor)
{
	if (out == 0)
	{
		return;
	}
	*out = {};
	out->campaign = campaign;
	out->battle = battle;
	out->actorUnitId = parsed.actorUnitId;
	out->controlFileJson = controlJson;
	out->controlFileReadOk = controlReadOk;
	out->battleSessionId = sessionId;
	out->relayCampaignId = campaign != 0 ? campaign->getCompanionCampaignId() : std::string();
	out->relayTacticalBattleId = battle != 0 ? battle->getCompanionTacticalBattleId() : std::string();
	out->commandSnapshotSha256 = parsed.snapshotSha256;
	out->lastSnapshotSha256 = g_lastSnapshotSha256;
	out->commandSessionId = parsed.sessionId;
	out->commandTurn = parsed.turn;
	out->turn = battle != 0 ? battle->getTurn() : 0;
	out->commandStateVersion = parsed.stateVersion;
	out->lastExportedStateVersion = g_lastExportedStateVersion;
	out->battleInitialized = battleInitialized;
	out->playerTurn = battle != 0 && battle->getSide() == FACTION_PLAYER;
	out->battleBusy = game != 0 && game->isBusy();
	out->unitsFalling = battle != 0 && battle->getUnitsFalling();
	out->requireBindingFreshness = true;
	out->actorNativeActionInProgress = false;
	if (actor != 0 && game != 0)
	{
		const int status = actor->getStatus();
		out->actorNativeActionInProgress = game->isBusy() &&
			(status == STATUS_WALKING || status == STATUS_TURNING);
	}
}

static void fillMcRemoteAuthorityInput(
	CompanionTacticalMcHostileAuthorityCore::McRemoteAuthorityInput *out,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &controlJson,
	bool controlReadOk,
	const std::string &sessionId,
	int actorUnitId,
	const std::string &commandSnapshotSha256,
	const std::string &commandSessionId,
	int commandTurn,
	int commandStateVersion,
	BattleUnit *actor)
{
	if (out == 0)
	{
		return;
	}
	*out = {};
	out->campaign = campaign;
	out->battle = battle;
	out->actorUnitId = actorUnitId;
	out->controlFileJson = controlJson;
	out->controlFileReadOk = controlReadOk;
	out->battleSessionId = sessionId;
	out->relayCampaignId = campaign != 0 ? campaign->getCompanionCampaignId() : std::string();
	out->relayTacticalBattleId = battle != 0 ? battle->getCompanionTacticalBattleId() : std::string();
	out->commandSnapshotSha256 = commandSnapshotSha256;
	out->lastSnapshotSha256 = g_lastSnapshotSha256;
	out->commandSessionId = commandSessionId;
	out->commandTurn = commandTurn;
	out->turn = battle != 0 ? battle->getTurn() : 0;
	out->commandStateVersion = commandStateVersion;
	out->lastExportedStateVersion = g_lastExportedStateVersion;
	out->battleInitialized = battleInitialized;
	out->playerTurn = battle != 0 && battle->getSide() == FACTION_PLAYER;
	out->battleBusy = game != 0 && game->isBusy();
	out->unitsFalling = battle != 0 && battle->getUnitsFalling();
	out->requireBindingFreshness = true;
	out->actorNativeActionInProgress = false;
	if (actor != 0 && game != 0)
	{
		const int status = actor->getStatus();
		out->actorNativeActionInProgress = game->isBusy() &&
			(status == STATUS_WALKING || status == STATUS_TURNING);
	}
}

static void fillMcRemoteAuthorityInput(
	CompanionTacticalMcHostileAuthorityCore::McRemoteAuthorityInput *out,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &controlJson,
	bool controlReadOk,
	const std::string &sessionId,
	const CompanionCommandCore::MoveCommandParsed &parsed,
	BattleUnit *actor)
{
	fillMcRemoteAuthorityInput(
		out, game, battle, campaign, battleInitialized, controlJson, controlReadOk, sessionId,
		parsed.actorUnitId, parsed.snapshotSha256, parsed.sessionId, parsed.turn, parsed.stateVersion, actor);
}

static void fillMcRemoteAuthorityInput(
	CompanionTacticalMcHostileAuthorityCore::McRemoteAuthorityInput *out,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &controlJson,
	bool controlReadOk,
	const std::string &sessionId,
	const CompanionCommandCore::TurnFaceCommandParsed &parsed,
	BattleUnit *actor)
{
	fillMcRemoteAuthorityInput(
		out, game, battle, campaign, battleInitialized, controlJson, controlReadOk, sessionId,
		parsed.actorUnitId, parsed.snapshotSha256, parsed.sessionId, parsed.turn, parsed.stateVersion, actor);
}

static void fillMcRemoteAuthorityInput(
	CompanionTacticalMcHostileAuthorityCore::McRemoteAuthorityInput *out,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &controlJson,
	bool controlReadOk,
	const std::string &sessionId,
	const CompanionCommandCore::KneelCommandParsed &parsed,
	BattleUnit *actor)
{
	fillMcRemoteAuthorityInput(
		out, game, battle, campaign, battleInitialized, controlJson, controlReadOk, sessionId,
		parsed.actorUnitId, parsed.snapshotSha256, parsed.sessionId, parsed.turn, parsed.stateVersion, actor);
}

static void fillMcRemoteAuthorityInput(
	CompanionTacticalMcHostileAuthorityCore::McRemoteAuthorityInput *out,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &controlJson,
	bool controlReadOk,
	const std::string &sessionId,
	const CompanionCommandCore::SnapShotCommandParsed &parsed,
	BattleUnit *actor)
{
	fillMcRemoteAuthorityInput(
		out, game, battle, campaign, battleInitialized, controlJson, controlReadOk, sessionId,
		parsed.actorUnitId, parsed.snapshotSha256, parsed.sessionId, parsed.turn, parsed.stateVersion, actor);
}

static void fillMcRemoteAuthorityInput(
	CompanionTacticalMcHostileAuthorityCore::McRemoteAuthorityInput *out,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &controlJson,
	bool controlReadOk,
	const std::string &sessionId,
	const CompanionCommandCore::PrimeCommandParsed &parsed,
	BattleUnit *actor)
{
	fillMcRemoteAuthorityInput(
		out, game, battle, campaign, battleInitialized, controlJson, controlReadOk, sessionId,
		parsed.actorUnitId, parsed.snapshotSha256, parsed.sessionId, parsed.turn, parsed.stateVersion, actor);
}

static void fillMcRemoteAuthorityInput(
	CompanionTacticalMcHostileAuthorityCore::McRemoteAuthorityInput *out,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &controlJson,
	bool controlReadOk,
	const std::string &sessionId,
	const CompanionCommandCore::ThrowCommandParsed &parsed,
	BattleUnit *actor)
{
	fillMcRemoteAuthorityInput(
		out, game, battle, campaign, battleInitialized, controlJson, controlReadOk, sessionId,
		parsed.actorUnitId, parsed.snapshotSha256, parsed.sessionId, parsed.turn, parsed.stateVersion, actor);
}

static void fillMcRemoteAuthorityInput(
	CompanionTacticalMcHostileAuthorityCore::McRemoteAuthorityInput *out,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &controlJson,
	bool controlReadOk,
	const std::string &sessionId,
	const CompanionCommandCore::ReloadCommandParsed &parsed,
	BattleUnit *actor)
{
	fillMcRemoteAuthorityInput(
		out, game, battle, campaign, battleInitialized, controlJson, controlReadOk, sessionId,
		parsed.actorUnitId, parsed.snapshotSha256, parsed.sessionId, parsed.turn, parsed.stateVersion, actor);
}

static void fillMcRemoteAuthorityInput(
	CompanionTacticalMcHostileAuthorityCore::McRemoteAuthorityInput *out,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &controlJson,
	bool controlReadOk,
	const std::string &sessionId,
	const CompanionCommandCore::UnloadCommandParsed &parsed,
	BattleUnit *actor)
{
	fillMcRemoteAuthorityInput(
		out, game, battle, campaign, battleInitialized, controlJson, controlReadOk, sessionId,
		parsed.actorUnitId, parsed.snapshotSha256, parsed.sessionId, parsed.turn, parsed.stateVersion, actor);
}

static void fillMcRemoteAuthorityInput(
	CompanionTacticalMcHostileAuthorityCore::McRemoteAuthorityInput *out,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &controlJson,
	bool controlReadOk,
	const std::string &sessionId,
	const CompanionCommandCore::InventoryMoveCommandParsed &parsed,
	BattleUnit *actor)
{
	fillMcRemoteAuthorityInput(
		out, game, battle, campaign, battleInitialized, controlJson, controlReadOk, sessionId,
		parsed.actorUnitId, parsed.snapshotSha256, parsed.sessionId, parsed.turn, parsed.stateVersion, actor);
}

static void fillMcRemoteAuthorityInput(
	CompanionTacticalMcHostileAuthorityCore::McRemoteAuthorityInput *out,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &controlJson,
	bool controlReadOk,
	const std::string &sessionId,
	const CompanionCommandCore::PickupCommandParsed &parsed,
	BattleUnit *actor)
{
	fillMcRemoteAuthorityInput(
		out, game, battle, campaign, battleInitialized, controlJson, controlReadOk, sessionId,
		parsed.actorUnitId, parsed.snapshotSha256, parsed.sessionId, parsed.turn, parsed.stateVersion, actor);
}

static void fillMcRemoteAuthorityInput(
	CompanionTacticalMcHostileAuthorityCore::McRemoteAuthorityInput *out,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &controlJson,
	bool controlReadOk,
	const std::string &sessionId,
	const CompanionCommandCore::DropCommandParsed &parsed,
	BattleUnit *actor)
{
	fillMcRemoteAuthorityInput(
		out, game, battle, campaign, battleInitialized, controlJson, controlReadOk, sessionId,
		parsed.actorUnitId, parsed.snapshotSha256, parsed.sessionId, parsed.turn, parsed.stateVersion, actor);
}

static bool snapWeaponSupportsSnapShot(BattleItem *weapon)
{
	if (weapon == 0)
	{
		return false;
	}
	RuleItem *rules = weapon->getRules();
	if (rules->getBattleType() != BT_FIREARM || rules->getAccuracySnap() == 0)
	{
		return false;
	}
	if (rules->getWaypoints() != 0)
	{
		return false;
	}
	BattleItem *ammo = weapon->getAmmoItem();
	if (ammo != 0 && ammo->getRules()->getWaypoints() != 0)
	{
		return false;
	}
	return true;
}

static bool snapWeaponHasAmmo(BattleItem *weapon)
{
	if (weapon == 0 || weapon->getRules()->getBattleType() != BT_FIREARM)
	{
		return false;
	}
	if (!weapon->needsAmmo())
	{
		return true;
	}
	BattleItem *ammo = weapon->getAmmoItem();
	return ammo != 0 && ammo->getAmmoQuantity() > 0;
}

static bool snapWeaponUsable(SavedBattleGame *battle, BattleItem *weapon)
{
	if (battle == 0 || weapon == 0)
	{
		return false;
	}
	if (!battle->getItemUsable(weapon).empty())
	{
		return false;
	}
	SavedGame *geoscape = battle->getGeoscapeSave();
	if (geoscape == 0)
	{
		return true;
	}
	return geoscape->isResearched(weapon->getRules()->getRequirements());
}

static bool snapWeaponSupportsAutoShot(BattleItem *weapon)
{
	if (weapon == 0)
	{
		return false;
	}
	RuleItem *rules = weapon->getRules();
	if (rules->getBattleType() != BT_FIREARM || rules->getAccuracyAuto() == 0)
	{
		return false;
	}
	if (rules->getWaypoints() != 0)
	{
		return false;
	}
	BattleItem *ammo = weapon->getAmmoItem();
	if (ammo != 0 && ammo->getRules()->getWaypoints() != 0)
	{
		return false;
	}
	return true;
}

static bool snapWeaponSupportsAimedShot(BattleItem *weapon)
{
	if (weapon == 0)
	{
		return false;
	}
	RuleItem *rules = weapon->getRules();
	if (rules->getBattleType() != BT_FIREARM || rules->getAccuracyAimed() == 0)
	{
		return false;
	}
	if (rules->getWaypoints() != 0)
	{
		return false;
	}
	BattleItem *ammo = weapon->getAmmoItem();
	if (ammo != 0 && ammo->getRules()->getWaypoints() != 0)
	{
		return false;
	}
	return true;
}

void fillSnapShotValidationInput(
	CompanionCommandCore::SnapShotValidationInput *input,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	bool battleInitialized,
	const std::string &sessionId,
	const CompanionCommandCore::SnapShotCommandParsed &parsed,
	int actorUnitId,
	bool actorIsPlayerSoldier,
	bool actorAlive,
	bool actorAiControlled,
	bool humanOverrideRevoked,
	BattleUnit *actor)
{
	fillBindingValidationInput(
		input,
		game,
		battle,
		battleInitialized,
		sessionId,
		parsed.snapshotSha256,
		parsed.sessionId,
		parsed.turn,
		parsed.stateVersion,
		actorUnitId,
		actorIsPlayerSoldier,
		actorAlive,
		actorAiControlled,
		humanOverrideRevoked);
	input->targetX = parsed.targetX;
	input->targetY = parsed.targetY;
	input->targetZ = parsed.targetZ;
	input->mapSizeX = battle->getMapSizeX();
	input->mapSizeY = battle->getMapSizeY();
	input->mapSizeZ = battle->getMapSizeZ();
	input->activeHandValid = true;
	BattleItem *weapon = actor != 0 ? actor->getItem(parsed.activeHand) : 0;
	input->weaponPresentInHand = weapon != 0;
	BattleActionType actionType = BA_SNAPSHOT;
	if (parsed.commandType == "AUTO_SHOT")
	{
		actionType = BA_AUTOSHOT;
		input->weaponSupportsFireMode = snapWeaponSupportsAutoShot(weapon);
	}
	else if (parsed.commandType == "AIMED_SHOT")
	{
		actionType = BA_AIMEDSHOT;
		input->weaponSupportsFireMode = snapWeaponSupportsAimedShot(weapon);
	}
	else
	{
		input->weaponSupportsFireMode = snapWeaponSupportsSnapShot(weapon);
	}
	input->weaponHasAmmo = snapWeaponHasAmmo(weapon);
	input->weaponUsable = snapWeaponUsable(battle, weapon);
	const int fireTu = actor != 0 && weapon != 0 ? actor->getActionTUs(actionType, weapon) : 0;
	input->insufficientTuForFireMode = actor == 0 || weapon == 0 || fireTu <= 0 ||
		!game->checkReservedTU(actor, fireTu, true);
	input->visibleUnitTargetDefinitelyBlocked = false;
	if (actor != 0 && weapon != 0 && battle != 0 && game != 0)
	{
		const Position target(parsed.targetX, parsed.targetY, parsed.targetZ);
		if (target.x >= 0 && target.y >= 0 && target.z >= 0 &&
		    target.x < battle->getMapSizeX() && target.y < battle->getMapSizeY() && target.z < battle->getMapSizeZ())
		{
			BattleAction probe = {};
			probe.type = actionType;
			probe.actor = actor;
			probe.weapon = weapon;
			probe.target = target;
			probe.autoShotCounter = 0;
			input->visibleUnitTargetDefinitelyBlocked =
				ProjectileFlyBState::companionPreflightVisibleUnitTargetBlocked(
					probe, battle, game, actor->getPosition());
		}
	}
}

static bool companionHandGrenadeSupportsPrime(BattleItem *weapon)
{
	if (weapon == 0 || weapon->getRules()->isFixed())
	{
		return false;
	}
	const BattleType bt = weapon->getRules()->getBattleType();
	return bt == BT_GRENADE || bt == BT_PROXIMITYGRENADE;
}

static bool companionHandGrenadeSupportsThrow(BattleItem *weapon)
{
	return companionHandGrenadeSupportsPrime(weapon);
}

static bool companionGrenadeUsable(SavedBattleGame *battle, BattleItem *weapon)
{
	if (battle == 0 || weapon == 0)
	{
		return false;
	}
	if (!battle->getItemUsable(weapon).empty())
	{
		return false;
	}
	return snapWeaponUsable(battle, weapon);
}

void fillPrimeValidationInput(
	CompanionCommandCore::PrimeValidationInput *input,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	bool battleInitialized,
	const std::string &sessionId,
	const CompanionCommandCore::PrimeCommandParsed &parsed,
	int actorUnitId,
	bool actorIsPlayerSoldier,
	bool actorAlive,
	bool actorAiControlled,
	bool humanOverrideRevoked,
	BattleUnit *actor)
{
	fillBindingValidationInput(
		input,
		game,
		battle,
		battleInitialized,
		sessionId,
		parsed.snapshotSha256,
		parsed.sessionId,
		parsed.turn,
		parsed.stateVersion,
		actorUnitId,
		actorIsPlayerSoldier,
		actorAlive,
		actorAiControlled,
		humanOverrideRevoked);
	input->activeHand = parsed.activeHand;
	input->activeHandValid = true;
	BattleItem *weapon = actor != 0 ? actor->getItem(parsed.activeHand) : 0;
	input->grenadePresentInHand = weapon != 0;
	input->grenadeSupportsPrime = companionHandGrenadeSupportsPrime(weapon);
	input->grenadeAlreadyPrimed = weapon != 0 && weapon->getFuseTimer() >= 0;
	const int battleType = weapon != 0 ? static_cast<int>(weapon->getRules()->getBattleType()) : BT_NONE;
	input->invalidFuseTimer = weapon == 0 ||
		!CompanionCommandCore::isValidPrimeFuseTimerForBattleType(parsed.fuseTimer, battleType);
	input->grenadeUsable = companionGrenadeUsable(battle, weapon);
	const int primeTu = actor != 0 && weapon != 0 ? actor->getActionTUs(BA_PRIME, weapon) : 0;
	input->insufficientTuForPrime = actor == 0 || weapon == 0 || primeTu <= 0 ||
		!game->checkReservedTU(actor, primeTu, true);
}

void fillThrowValidationInput(
	CompanionCommandCore::ThrowValidationInput *input,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	bool battleInitialized,
	const std::string &sessionId,
	const CompanionCommandCore::ThrowCommandParsed &parsed,
	int actorUnitId,
	bool actorIsPlayerSoldier,
	bool actorAlive,
	bool actorAiControlled,
	bool humanOverrideRevoked,
	BattleUnit *actor)
{
	fillBindingValidationInput(
		input,
		game,
		battle,
		battleInitialized,
		sessionId,
		parsed.snapshotSha256,
		parsed.sessionId,
		parsed.turn,
		parsed.stateVersion,
		actorUnitId,
		actorIsPlayerSoldier,
		actorAlive,
		actorAiControlled,
		humanOverrideRevoked);
	input->targetX = parsed.targetX;
	input->targetY = parsed.targetY;
	input->targetZ = parsed.targetZ;
	input->mapSizeX = battle->getMapSizeX();
	input->mapSizeY = battle->getMapSizeY();
	input->mapSizeZ = battle->getMapSizeZ();
	input->activeHand = parsed.activeHand;
	input->activeHandValid = true;
	BattleItem *weapon = actor != 0 ? actor->getItem(parsed.activeHand) : 0;
	input->grenadePresentInHand = weapon != 0;
	input->grenadeSupportsThrow = companionHandGrenadeSupportsThrow(weapon);
	input->grenadeUsable = companionGrenadeUsable(battle, weapon);
	input->targetOutOfThrowRange = false;
	if (actor != 0 && weapon != 0)
	{
		const Position target(parsed.targetX, parsed.targetY, parsed.targetZ);
		if (target.x >= 0 && target.y >= 0 && target.z >= 0 &&
		    target.x < battle->getMapSizeX() && target.y < battle->getMapSizeY() && target.z < battle->getMapSizeZ())
		{
			Tile *targetTile = battle->getTile(target);
			if (targetTile != 0)
			{
				BattleAction probe = {};
				probe.type = BA_THROW;
				probe.actor = actor;
				probe.weapon = weapon;
				probe.target = target;
				input->targetOutOfThrowRange = !ProjectileFlyBState::validThrowRange(&probe, actor->getPosition(), targetTile);
			}
		}
	}
	const int throwTu = actor != 0 && weapon != 0 ? actor->getActionTUs(BA_THROW, weapon) : 0;
	input->insufficientTuForThrow = actor == 0 || weapon == 0 || throwTu <= 0 ||
		!game->checkReservedTU(actor, throwTu, true);
}

static bool companionHandWeaponSupportsGuidedLaunch(BattleItem *weapon)
{
	if (weapon == 0 || weapon->getRules()->getBattleType() != BT_FIREARM)
	{
		return false;
	}
	RuleItem *rules = weapon->getRules();
	if (rules->getWaypoints() != 0)
	{
		return true;
	}
	BattleItem *ammo = weapon->getAmmoItem();
	return ammo != 0 && ammo->getRules()->getWaypoints() != 0;
}

static int companionHandGuidedLaunchWaypointLimit(BattleItem *weapon)
{
	if (weapon == 0)
	{
		return 0;
	}
	int maxWaypoints = weapon->getRules()->getWaypoints();
	if (maxWaypoints == 0)
	{
		BattleItem *ammo = weapon->getAmmoItem();
		if (ammo != 0)
		{
			maxWaypoints = ammo->getRules()->getWaypoints();
		}
	}
	return maxWaypoints;
}

void fillGuidedLaunchValidationInput(
	CompanionCommandCore::GuidedLaunchValidationInput *input,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	bool battleInitialized,
	const std::string &sessionId,
	const CompanionCommandCore::GuidedLaunchCommandParsed &parsed,
	int actorUnitId,
	bool actorIsPlayerSoldier,
	bool actorAlive,
	bool actorAiControlled,
	bool humanOverrideRevoked,
	BattleUnit *actor)
{
	fillBindingValidationInput(
		input,
		game,
		battle,
		battleInitialized,
		sessionId,
		parsed.snapshotSha256,
		parsed.sessionId,
		parsed.turn,
		parsed.stateVersion,
		actorUnitId,
		actorIsPlayerSoldier,
		actorAlive,
		actorAiControlled,
		humanOverrideRevoked);
	input->mapSizeX = battle->getMapSizeX();
	input->mapSizeY = battle->getMapSizeY();
	input->mapSizeZ = battle->getMapSizeZ();
	input->waypoints = parsed.waypoints;
	input->activeHand = parsed.activeHand;
	input->activeHandValid = true;
	BattleItem *weapon = actor != 0 ? actor->getItem(parsed.activeHand) : 0;
	input->weaponPresentInHand = weapon != 0;
	input->weaponSupportsGuidedLaunch = companionHandWeaponSupportsGuidedLaunch(weapon);
	input->weaponHasAmmo = snapWeaponHasAmmo(weapon);
	input->weaponUsable = snapWeaponUsable(battle, weapon);
	input->waypointOutOfBounds = false;
	for (std::vector<Position>::const_iterator wp = parsed.waypoints.begin(); wp != parsed.waypoints.end(); ++wp)
	{
		if (wp->x < 0 || wp->y < 0 || wp->z < 0 ||
		    wp->x >= input->mapSizeX || wp->y >= input->mapSizeY || wp->z >= input->mapSizeZ)
		{
			input->waypointOutOfBounds = true;
			break;
		}
	}
	input->waypointCountExceedsLimit = false;
	if (!parsed.waypoints.empty() && weapon != 0 && input->weaponSupportsGuidedLaunch)
	{
		const int maxWaypoints = companionHandGuidedLaunchWaypointLimit(weapon);
		if (maxWaypoints != -1 && static_cast<int>(parsed.waypoints.size()) > maxWaypoints)
		{
			input->waypointCountExceedsLimit = true;
		}
	}
	const int launchTu = actor != 0 && weapon != 0 ? actor->getActionTUs(BA_LAUNCH, weapon) : 0;
	input->insufficientTuForLaunch = actor == 0 || weapon == 0 || launchTu <= 0 ||
		!game->checkReservedTU(actor, launchTu, true);
}

static BattleItem *findBattleItemByIdOnUnit(BattleUnit *actor, int battleItemId)
{
	// Engine battle item ids are non-negative (first SavedBattleGame item may be 0).
	if (actor == 0 || battleItemId < 0)
	{
		return 0;
	}
	for (std::vector<BattleItem*>::iterator i = actor->getInventory()->begin();
	     i != actor->getInventory()->end(); ++i)
	{
		if (*i != 0 && (*i)->getId() == battleItemId)
		{
			return *i;
		}
	}
	return 0;
}

static bool companionReloadWeaponHeldInLeftOrRightHand(BattleUnit *actor, BattleItem *weapon)
{
	if (actor == 0 || weapon == 0)
	{
		return false;
	}
	return actor->getItem("STR_RIGHT_HAND") == weapon || actor->getItem("STR_LEFT_HAND") == weapon;
}

static bool companionUnloadOtherHandClear(BattleUnit *actor, BattleItem *weapon)
{
	if (actor == 0 || weapon == 0 || weapon->getSlot() == 0)
	{
		return false;
	}
	const std::string &sid = weapon->getSlot()->getId();
	if (sid == "STR_RIGHT_HAND")
	{
		return actor->getItem("STR_LEFT_HAND") == 0;
	}
	if (sid == "STR_LEFT_HAND")
	{
		return actor->getItem("STR_RIGHT_HAND") == 0;
	}
	return false;
}

static bool companionReloadAmmoCompatible(BattleItem *weapon, BattleItem *ammo)
{
	if (weapon == 0 || ammo == 0)
	{
		return false;
	}
	RuleItem *wRules = weapon->getRules();
	RuleItem *aRules = ammo->getRules();
	if (wRules == 0 || aRules == 0)
	{
		return false;
	}
	for (std::vector<std::string>::const_iterator c = wRules->getCompatibleAmmo()->begin();
	     c != wRules->getCompatibleAmmo()->end(); ++c)
	{
		if (*c == aRules->getType())
		{
			return true;
		}
	}
	return false;
}

void fillReloadValidationInput(
	CompanionCommandCore::ReloadValidationInput *input,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &sessionId,
	const CompanionCommandCore::ReloadCommandParsed &parsed,
	int actorUnitId,
	bool actorIsPlayerSoldier,
	bool actorAlive,
	bool actorAiControlled,
	bool humanOverrideRevoked,
	BattleUnit *actor)
{
	fillBindingValidationInput(
		input,
		game,
		battle,
		battleInitialized,
		sessionId,
		parsed.snapshotSha256,
		parsed.sessionId,
		parsed.turn,
		parsed.stateVersion,
		actorUnitId,
		actorIsPlayerSoldier,
		actorAlive,
		actorAiControlled,
		humanOverrideRevoked);
	input->weaponBattleItemId = parsed.weaponBattleItemId;
	input->ammoBattleItemId = parsed.ammoBattleItemId;

	BattleItem *weapon = findBattleItemByIdOnUnit(actor, parsed.weaponBattleItemId);
	BattleItem *ammo = findBattleItemByIdOnUnit(actor, parsed.ammoBattleItemId);

	input->weaponResolved = weapon != 0;
	input->ammoResolved = ammo != 0;
	input->campaignResearchAvailable = campaign != 0;

	input->weaponBelongsToActor = weapon != 0 && weapon->getOwner() == actor;
	input->ammoBelongsToActor = ammo != 0 && ammo->getOwner() == actor;

	input->weaponInEitherHand =
		weapon != 0 &&
		weapon->getSlot() != 0 &&
		weapon->getSlot()->getType() == INV_HAND &&
		companionReloadWeaponHeldInLeftOrRightHand(actor, weapon);

	input->weaponIsFirearm = weapon != 0 && weapon->getRules() != 0 &&
		weapon->getRules()->getBattleType() == BT_FIREARM;
	input->weaponNeedsPhysicalMagazine = weapon != 0 && weapon->needsAmmo() &&
		weapon->getRules() != 0 && !weapon->getRules()->getCompatibleAmmo()->empty();
	input->weaponChamberEmptyForReloadUi = weapon != 0 && weapon->getAmmoItem() == 0;

	input->ammoIsPhysicalClip = ammo != 0 && ammo->getRules() != 0 &&
		ammo->getRules()->getBattleType() == BT_AMMO;
	input->ammoCarriedOffGround = ammo != 0 && ammo->getSlot() != 0 &&
		ammo->getSlot()->getType() != INV_GROUND;
	input->ammoNotAlreadyLoadedInWeapon = !(weapon != 0 && ammo != 0 && weapon->getAmmoItem() == ammo);
	input->ammunitionCompatible = companionReloadAmmoCompatible(weapon, ammo);

	input->weaponUsableEnvironment = battle != 0 && weapon != 0 && ammo != 0 &&
		battle->getItemUsable(weapon).empty() && battle->getItemUsable(ammo).empty();

	const bool resOk = campaign != 0 && weapon != 0 && ammo != 0 && weapon->getRules() != 0 && ammo->getRules() != 0;
	input->weaponResearchAuthorized = resOk && campaign->isResearched(weapon->getRules()->getRequirements());
	input->ammoResearchAuthorized = resOk && campaign->isResearched(ammo->getRules()->getRequirements());

	const int reloadTu = 15;
	input->insufficientTuForReload = actor == 0 || weapon == 0 || ammo == 0 ||
		!game->checkReservedTU(actor, reloadTu, true);
}

void fillUnloadValidationInput(
	CompanionCommandCore::UnloadValidationInput *input,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &sessionId,
	const CompanionCommandCore::UnloadCommandParsed &parsed,
	int actorUnitId,
	bool actorIsPlayerSoldier,
	bool actorAlive,
	bool actorAiControlled,
	bool humanOverrideRevoked,
	BattleUnit *actor)
{
	fillBindingValidationInput(
		input,
		game,
		battle,
		battleInitialized,
		sessionId,
		parsed.snapshotSha256,
		parsed.sessionId,
		parsed.turn,
		parsed.stateVersion,
		actorUnitId,
		actorIsPlayerSoldier,
		actorAlive,
		actorAiControlled,
		humanOverrideRevoked);
	input->weaponBattleItemId = parsed.weaponBattleItemId;
	input->loadedAmmoBattleItemId = parsed.loadedAmmoBattleItemId;

	BattleItem *weapon = findBattleItemByIdOnUnit(actor, parsed.weaponBattleItemId);
	BattleItem *loadedAmmo = weapon != 0 ? weapon->getAmmoItem() : 0;

	input->weaponResolved = weapon != 0;
	input->campaignResearchAvailable = campaign != 0;

	input->weaponBelongsToActor = weapon != 0 && weapon->getOwner() == actor;

	input->weaponInEitherHand =
		weapon != 0 &&
		weapon->getSlot() != 0 &&
		weapon->getSlot()->getType() == INV_HAND &&
		companionReloadWeaponHeldInLeftOrRightHand(actor, weapon);

	input->weaponIsFirearm = weapon != 0 && weapon->getRules() != 0 &&
		weapon->getRules()->getBattleType() == BT_FIREARM;
	input->weaponNeedsPhysicalMagazine = weapon != 0 && weapon->needsAmmo() &&
		weapon->getRules() != 0 && !weapon->getRules()->getCompatibleAmmo()->empty();

	input->weaponHasLoadedMagazine = loadedAmmo != 0;
	input->loadedAmmoIdentityMatches =
		loadedAmmo != 0 && loadedAmmo->getId() == parsed.loadedAmmoBattleItemId;
	input->loadedAmmoIsPhysicalClip =
		loadedAmmo != 0 && loadedAmmo->getRules() != 0 &&
		loadedAmmo->getRules()->getBattleType() == BT_AMMO;

	input->otherHandClearExceptWeapon = companionUnloadOtherHandClear(actor, weapon);

	input->weaponUsableEnvironment = battle != 0 && weapon != 0 && loadedAmmo != 0 &&
		battle->getItemUsable(weapon).empty() && battle->getItemUsable(loadedAmmo).empty();

	const bool resOk =
		campaign != 0 && weapon != 0 && loadedAmmo != 0 &&
		weapon->getRules() != 0 && loadedAmmo->getRules() != 0;
	input->weaponResearchAuthorized = resOk && campaign->isResearched(weapon->getRules()->getRequirements());
	input->ammoResearchAuthorized = resOk && campaign->isResearched(loadedAmmo->getRules()->getRequirements());

	const int unloadTu = 8;
	input->insufficientTuForUnload = actor == 0 || weapon == 0 || loadedAmmo == 0 ||
		!game->checkReservedTU(actor, unloadTu, true);
}

namespace
{

static bool companionRuntimeInventoryOverlap(BattleUnit *unit, BattleItem *movingItem, RuleInventory *destSlot, int destX, int destY)
{
	if (unit == 0 || movingItem == 0 || destSlot == 0)
	{
		return true;
	}
	if (destSlot->getType() == INV_GROUND)
	{
		return true;
	}
	for (std::vector<BattleItem*>::const_iterator i = unit->getInventory()->begin();
	     i != unit->getInventory()->end(); ++i)
	{
		if (*i == 0 || *i == movingItem)
		{
			continue;
		}
		if ((*i)->getSlot() == 0)
		{
			continue;
		}
		if ((*i)->getSlot() == destSlot && (*i)->occupiesSlot(destX, destY, movingItem))
		{
			return true;
		}
	}
	return false;
}

static bool isCarriedInventorySectionString(const std::string &id)
{
	return id == "STR_RIGHT_HAND" || id == "STR_LEFT_HAND" || id == "STR_BELT" ||
	       id == "STR_BACK_PACK" || id == "STR_RIGHT_SHOULDER" || id == "STR_LEFT_SHOULDER" ||
	       id == "STR_RIGHT_LEG" || id == "STR_LEFT_LEG";
}

static BattleItem *findGroundItemFromActorExport(BattleUnit *actor, int battleItemId)
{
	if (actor == 0 || battleItemId < 0)
	{
		return 0;
	}
	Tile *tile = actor->getTile();
	if (tile == 0)
	{
		return 0;
	}
	for (std::vector<BattleItem*>::const_iterator i = tile->getInventory()->begin();
	     i != tile->getInventory()->end(); ++i)
	{
		BattleItem *item = *i;
		if (item != 0 && item->getId() == battleItemId &&
		    item->getSlot() != 0 && item->getSlot()->getType() == INV_GROUND)
		{
			return item;
		}
	}
	return 0;
}

} // namespace

void fillInventoryMoveValidationInput(
	CompanionCommandCore::InventoryMoveValidationInput *input,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame * /*campaign*/,
	bool battleInitialized,
	const std::string &sessionId,
	const CompanionCommandCore::InventoryMoveCommandParsed &parsed,
	int actorUnitId,
	bool actorIsPlayerSoldier,
	bool actorAlive,
	bool actorAiControlled,
	bool humanOverrideRevoked,
	BattleUnit *actor)
{
	fillBindingValidationInput(
		input,
		game,
		battle,
		battleInitialized,
		sessionId,
		parsed.snapshotSha256,
		parsed.sessionId,
		parsed.turn,
		parsed.stateVersion,
		actorUnitId,
		actorIsPlayerSoldier,
		actorAlive,
		actorAiControlled,
		humanOverrideRevoked);
	input->itemBattleItemId = parsed.itemBattleItemId;
	input->sourceSlotId = parsed.sourceSlot;
	input->destinationSlotId = parsed.destinationSlot;
	input->destinationX = parsed.destinationX;
	input->destinationY = parsed.destinationY;
	input->sourceCoordsGuard = parsed.sourceCoordsGuard;
	input->sourceX = parsed.sourceX;
	input->sourceY = parsed.sourceY;

	BattleItem *item = findBattleItemByIdOnUnit(actor, parsed.itemBattleItemId);
	Mod *mod = game != 0 ? game->getMod() : 0;
	RuleInventory *destRule = mod != 0 ? mod->getInventory(parsed.destinationSlot, false) : 0;

	input->itemResolved = item != 0;
	input->itemBelongsToActor = item != 0 && item->getOwner() == actor;
	input->itemCarriedOffGround = item != 0 && item->getSlot() != 0 && item->getSlot()->getType() != INV_GROUND;

	RuleInventory *srcSlot = item != 0 ? item->getSlot() : 0;
	input->itemSlotMatchesCommand =
		item != 0 && srcSlot != 0 && srcSlot->getId() == parsed.sourceSlot;

	input->sourceCoordsMatch =
		!parsed.sourceCoordsGuard ||
		(item != 0 &&
		 item->getSlotX() == parsed.sourceX &&
		 item->getSlotY() == parsed.sourceY);

	RuleItem *itemRules = item != 0 ? item->getRules() : 0;
	input->itemIsFixedWeapon = itemRules != 0 && itemRules->isFixed();
	input->itemNestedInFirearm = item != 0 && item->isAmmo() && item->getSlot() == 0;

	input->primedExplosiveBlocked = false;
	if (item != 0 && itemRules != 0 &&
	    item->getFuseTimer() >= 0 &&
	    (itemRules->getBattleType() == BT_GRENADE || itemRules->getBattleType() == BT_PROXIMITYGRENADE))
	{
		input->primedExplosiveBlocked = true;
	}

	input->destinationSlotResolved = destRule != 0;
	input->destinationIsGround = parsed.destinationSlot == "STR_GROUND";
	input->destinationAllowedCarriedType = isCarriedInventorySectionString(parsed.destinationSlot);
	input->destinationSameSectionAsCommand =
		destRule != 0 && destRule->getId() == parsed.destinationSlot;

	input->itemFitsDestinationGeometry = false;
	input->destinationOccupied = false;
	input->transferCostResolved = false;
	input->transferCostTu = -1;
	input->insufficientTuForInventoryMove = false;

	if (item == 0 || srcSlot == 0 || mod == 0 || destRule == 0 || input->primedExplosiveBlocked)
	{
		return;
	}

	input->itemFitsDestinationGeometry = destRule->fitItemInSlot(itemRules, parsed.destinationX, parsed.destinationY);
	input->destinationOccupied =
		input->itemFitsDestinationGeometry &&
		companionRuntimeInventoryOverlap(actor, item, destRule, parsed.destinationX, parsed.destinationY);

	int moveTu = 0;
	if (srcSlot->getId() == destRule->getId())
	{
		moveTu = 0;
		input->transferCostResolved = true;
	}
	else
	{
		const std::map<std::string, int> &costs = srcSlot->getTransferCosts();
		std::map<std::string, int>::const_iterator cit = costs.find(destRule->getId());
		if (cit != costs.end())
		{
			moveTu = cit->second;
			input->transferCostResolved = true;
		}
	}
	input->transferCostTu = moveTu;

	if (!input->transferCostResolved || input->destinationOccupied || !input->itemFitsDestinationGeometry ||
	    input->primedExplosiveBlocked)
	{
		return;
	}

	input->insufficientTuForInventoryMove =
		moveTu > 0 && (actor == 0 || !game->checkReservedTU(actor, moveTu, true));
}

void fillPickupValidationInput(
	CompanionCommandCore::PickupValidationInput *input,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &sessionId,
	const CompanionCommandCore::PickupCommandParsed &parsed,
	int actorUnitId,
	bool actorIsPlayerSoldier,
	bool actorAlive,
	bool actorAiControlled,
	bool humanOverrideRevoked,
	BattleUnit *actor)
{
	fillBindingValidationInput(
		input,
		game,
		battle,
		battleInitialized,
		sessionId,
		parsed.snapshotSha256,
		parsed.sessionId,
		parsed.turn,
		parsed.stateVersion,
		actorUnitId,
		actorIsPlayerSoldier,
		actorAlive,
		actorAiControlled,
		humanOverrideRevoked);
	input->itemBattleItemId = parsed.itemBattleItemId;
	input->groundX = parsed.groundX;
	input->groundY = parsed.groundY;
	input->groundZ = parsed.groundZ;
	input->destinationSlotId = parsed.destinationSlot;
	input->destinationX = parsed.destinationX;
	input->destinationY = parsed.destinationY;

	input->campaignResearchAvailable = campaign != 0;
	input->groundPositionMatchesActor =
		actor != 0 &&
		actor->getPosition().x == parsed.groundX &&
		actor->getPosition().y == parsed.groundY &&
		actor->getPosition().z == parsed.groundZ;

	BattleItem *groundItem = findGroundItemFromActorExport(actor, parsed.itemBattleItemId);
	input->itemResolvedOnActorGround = groundItem != 0;

	RuleItem *itemRules = groundItem != 0 ? groundItem->getRules() : 0;
	input->itemIsFixedWeapon = itemRules != 0 && itemRules->isFixed();
	input->itemResearchAuthorized =
		itemRules != 0 && campaign != 0 && campaign->isResearched(itemRules->getRequirements());

	Mod *mod = game != 0 ? game->getMod() : 0;
	RuleInventory *groundRule = mod != 0 ? mod->getInventory("STR_GROUND", false) : 0;
	RuleInventory *destRule = mod != 0 ? mod->getInventory(parsed.destinationSlot, false) : 0;

	input->destinationSlotResolved = destRule != 0;
	input->destinationAllowedCarriedType = isCarriedInventorySectionString(parsed.destinationSlot);
	input->destinationSameSectionAsCommand =
		destRule != 0 && destRule->getId() == parsed.destinationSlot;

	input->itemFitsDestinationGeometry = false;
	input->destinationOccupied = false;
	input->transferCostResolved = false;
	input->transferCostTu = -1;
	input->insufficientTuForPickup = false;

	if (campaign == 0 || groundItem == 0 || itemRules == 0 || mod == 0 || groundRule == 0 || destRule == 0)
	{
		return;
	}

	input->itemFitsDestinationGeometry = destRule->fitItemInSlot(itemRules, parsed.destinationX, parsed.destinationY);
	input->destinationOccupied =
		input->itemFitsDestinationGeometry &&
		companionRuntimeInventoryOverlap(actor, groundItem, destRule, parsed.destinationX, parsed.destinationY);

	const std::map<std::string, int> &fromGround = groundRule->getTransferCosts();
	std::map<std::string, int>::const_iterator cit = fromGround.find(destRule->getId());
	if (cit != fromGround.end() && cit->second >= 0)
	{
		input->transferCostResolved = true;
		input->transferCostTu = cit->second;
	}

	if (!input->transferCostResolved || input->destinationOccupied || !input->itemFitsDestinationGeometry)
	{
		return;
	}

	const int moveTu = input->transferCostTu;
	input->insufficientTuForPickup =
		moveTu > 0 && (actor == 0 || !game->checkReservedTU(actor, moveTu, true));
}

void fillDropValidationInput(
	CompanionCommandCore::DropValidationInput *input,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &sessionId,
	const CompanionCommandCore::DropCommandParsed &parsed,
	int actorUnitId,
	bool actorIsPlayerSoldier,
	bool actorAlive,
	bool actorAiControlled,
	bool humanOverrideRevoked,
	BattleUnit *actor)
{
	fillBindingValidationInput(
		input,
		game,
		battle,
		battleInitialized,
		sessionId,
		parsed.snapshotSha256,
		parsed.sessionId,
		parsed.turn,
		parsed.stateVersion,
		actorUnitId,
		actorIsPlayerSoldier,
		actorAlive,
		actorAiControlled,
		humanOverrideRevoked);
	input->itemBattleItemId = parsed.itemBattleItemId;
	input->sourceSlotId = parsed.sourceSlot;
	input->sourceCoordsGuard = parsed.sourceCoordsGuard;
	input->sourceX = parsed.sourceX;
	input->sourceY = parsed.sourceY;

	input->campaignResearchAvailable = campaign != 0;

	BattleItem *item = findBattleItemByIdOnUnit(actor, parsed.itemBattleItemId);
	Mod *mod = game != 0 ? game->getMod() : 0;
	RuleInventory *groundRule = mod != 0 ? mod->getInventory("STR_GROUND", false) : 0;

	input->itemResolved = item != 0;
	input->itemBelongsToActor = item != 0 && item->getOwner() == actor;
	input->itemCarriedOffGround = item != 0 && item->getSlot() != 0 && item->getSlot()->getType() != INV_GROUND;

	RuleInventory *srcSlot = item != 0 ? item->getSlot() : 0;
	input->itemSlotMatchesCommand =
		item != 0 && srcSlot != 0 && srcSlot->getId() == parsed.sourceSlot;

	input->sourceCoordsMatch =
		!parsed.sourceCoordsGuard ||
		(item != 0 &&
		 item->getSlotX() == parsed.sourceX &&
		 item->getSlotY() == parsed.sourceY);

	RuleItem *itemRules = item != 0 ? item->getRules() : 0;
	input->itemIsFixedWeapon = itemRules != 0 && itemRules->isFixed();
	input->itemNestedInFirearm = item != 0 && item->isAmmo() && item->getSlot() == 0;
	input->itemResearchAuthorized =
		itemRules != 0 && campaign != 0 && campaign->isResearched(itemRules->getRequirements());

	input->groundRuleResolved = groundRule != 0;
	input->groundHasRoom = false;
	input->transferCostResolved = false;
	input->transferCostTu = -1;
	input->insufficientTuForDrop = false;

	if (campaign == 0 || item == 0 || itemRules == 0 || mod == 0 || groundRule == 0 || srcSlot == 0 ||
	    srcSlot->getType() == INV_GROUND || input->itemNestedInFirearm)
	{
		return;
	}

	int gx = 0;
	int gy = 0;
	input->groundHasRoom = companionFindFirstGroundPlacement(actor, groundRule, item, &gx, &gy);

	const std::map<std::string, int> &costs = srcSlot->getTransferCosts();
	std::map<std::string, int>::const_iterator cit = costs.find(groundRule->getId());
	if (cit != costs.end() && cit->second >= 0)
	{
		input->transferCostResolved = true;
		input->transferCostTu = cit->second;
	}

	if (!input->transferCostResolved || !input->groundHasRoom)
	{
		return;
	}

	const int moveTu = input->transferCostTu;
	input->insufficientTuForDrop =
		moveTu > 0 && (actor == 0 || !game->checkReservedTU(actor, moveTu, true));
}

void fillMedikitValidationInput(
	CompanionCommandCore::MedikitValidationInput *input,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &sessionId,
	const CompanionCommandCore::MedikitCommandParsed &parsed,
	int actorUnitId,
	bool actorIsPlayerSoldier,
	bool actorAlive,
	bool actorAiControlled,
	bool humanOverrideRevoked,
	BattleUnit *actor)
{
	fillBindingValidationInput(
		input,
		game,
		battle,
		battleInitialized,
		sessionId,
		parsed.snapshotSha256,
		parsed.sessionId,
		parsed.turn,
		parsed.stateVersion,
		actorUnitId,
		actorIsPlayerSoldier,
		actorAlive,
		actorAiControlled,
		humanOverrideRevoked);
	input->medikitBattleItemId = parsed.medikitBattleItemId;
	input->activeHand = parsed.activeHand;
	input->targetUnitId = parsed.targetUnitId;
	input->bodyPart = parsed.bodyPart;
	input->activeHandValid = parsed.activeHand == "STR_LEFT_HAND" || parsed.activeHand == "STR_RIGHT_HAND";
	input->campaignResearchAvailable = campaign != 0;

	BattleItem *medikit = findBattleItemByIdOnUnit(actor, parsed.medikitBattleItemId);
	input->medikitResolved = medikit != 0;
	input->medikitBelongsToActor = medikit != 0 && medikit->getOwner() == actor;
	input->medikitInSpecifiedHand =
		medikit != 0 &&
		medikit->getSlot() != 0 &&
		medikit->getSlot()->getId() == parsed.activeHand &&
		medikit->getSlot()->getType() == INV_HAND;
	input->medikitIsMedikit =
		medikit != 0 && medikit->getRules() != 0 && medikit->getRules()->getBattleType() == BT_MEDIKIT;
	input->medikitUsableEnvironment =
		medikit != 0 && battle != 0 && battle->getItemUsable(medikit).empty();

	input->chargeAvailableForCommand = false;
	if (medikit != 0)
	{
		if (parsed.commandType == "HEAL")
		{
			input->chargeAvailableForCommand = medikit->getHealQuantity() > 0;
		}
		else if (parsed.commandType == "STIMULANT")
		{
			input->chargeAvailableForCommand = medikit->getStimulantQuantity() > 0;
		}
		else if (parsed.commandType == "PAINKILLER")
		{
			input->chargeAvailableForCommand = medikit->getPainKillerQuantity() > 0;
		}
	}

	BattleUnit *target = findUnitById(battle, parsed.targetUnitId);
	input->targetResolved = target != 0;
	input->targetFriendlyRosterSoldier =
		target != 0 && CompanionTacticalAuthorityCore::isCompanionFriendlyRosterSoldierTarget(target);

	input->bodyPartValid = parsed.commandType != "HEAL" || (parsed.bodyPart >= 0 && parsed.bodyPart <= 5);

	const int useTu = actor != 0 && medikit != 0 ? actor->getActionTUs(BA_USE, medikit) : 0;
	input->insufficientTuForUse = actor == 0 || medikit == 0 || useTu <= 0 ||
		!game->checkReservedTU(actor, useTu, true);
}

void fillPsiPanicValidationInput(
	CompanionCommandCore::PsiPanicValidationInput *input,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &sessionId,
	const CompanionCommandCore::PsiPanicCommandParsed &parsed,
	int actorUnitId,
	bool actorIsPlayerSoldier,
	bool actorAlive,
	bool actorAiControlled,
	bool humanOverrideRevoked,
	BattleUnit *actor)
{
	fillBindingValidationInput(
		input,
		game,
		battle,
		battleInitialized,
		sessionId,
		parsed.snapshotSha256,
		parsed.sessionId,
		parsed.turn,
		parsed.stateVersion,
		actorUnitId,
		actorIsPlayerSoldier,
		actorAlive,
		actorAiControlled,
		humanOverrideRevoked);
	input->psiAmpBattleItemId = parsed.psiAmpBattleItemId;
	input->activeHand = parsed.activeHand;
	input->targetUnitId = parsed.targetUnitId;
	input->activeHandValid = parsed.activeHand == "STR_LEFT_HAND" || parsed.activeHand == "STR_RIGHT_HAND";

	BattleItem *psiAmp = findBattleItemByIdOnUnit(actor, parsed.psiAmpBattleItemId);
	input->psiAmpResolved = psiAmp != 0;
	input->psiAmpBelongsToActor = psiAmp != 0 && psiAmp->getOwner() == actor;
	input->psiAmpInSpecifiedHand =
		psiAmp != 0 &&
		psiAmp->getSlot() != 0 &&
		psiAmp->getSlot()->getId() == parsed.activeHand &&
		psiAmp->getSlot()->getType() == INV_HAND;
	input->psiAmpIsPsiAmp =
		psiAmp != 0 && psiAmp->getRules() != 0 && psiAmp->getRules()->getBattleType() == BT_PSIAMP;
	input->actorHasPsiSkill =
		actor != 0 && actor->getBaseStats() != 0 && actor->getBaseStats()->psiSkill > 0;

	BattleUnit *target = findUnitById(battle, parsed.targetUnitId);
	input->targetResolved = target != 0;
	input->targetFriendlyRosterSoldier =
		target != 0 && CompanionTacticalAuthorityCore::isCompanionFriendlyRosterSoldierTarget(target);
	input->targetGenuineHostile =
		target != 0 &&
		target->getOriginalFaction() == FACTION_HOSTILE &&
		target->getFaction() == FACTION_HOSTILE;
	input->targetVisible = target != 0 && target->getVisible();
	input->targetLineOfSightOk = true;
	if (psiAmp != 0 && psiAmp->getRules() != 0 && psiAmp->getRules()->isLOSRequired() &&
	    actor != 0 && target != 0)
	{
		std::vector<BattleUnit *> *visible = actor->getVisibleUnits();
		input->targetLineOfSightOk = visible != 0 &&
			std::find(visible->begin(), visible->end(), target) != visible->end();
	}

	const int panicTu = actor != 0 && psiAmp != 0 ? actor->getActionTUs(BA_PANIC, psiAmp) : 0;
	input->insufficientTuForPanic = actor == 0 || psiAmp == 0 || panicTu <= 0 ||
		!game->checkReservedTU(actor, panicTu, true);
}

void fillPsiMindControlValidationInput(
	CompanionCommandCore::PsiMindControlValidationInput *input,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &sessionId,
	const CompanionCommandCore::PsiMindControlCommandParsed &parsed,
	int actorUnitId,
	bool actorIsPlayerSoldier,
	bool actorAlive,
	bool actorAiControlled,
	bool humanOverrideRevoked,
	BattleUnit *actor)
{
	fillBindingValidationInput(
		input,
		game,
		battle,
		battleInitialized,
		sessionId,
		parsed.snapshotSha256,
		parsed.sessionId,
		parsed.turn,
		parsed.stateVersion,
		actorUnitId,
		actorIsPlayerSoldier,
		actorAlive,
		actorAiControlled,
		humanOverrideRevoked);
	input->psiAmpBattleItemId = parsed.psiAmpBattleItemId;
	input->activeHand = parsed.activeHand;
	input->targetUnitId = parsed.targetUnitId;
	input->activeHandValid = parsed.activeHand == "STR_LEFT_HAND" || parsed.activeHand == "STR_RIGHT_HAND";

	BattleItem *psiAmp = findBattleItemByIdOnUnit(actor, parsed.psiAmpBattleItemId);
	input->psiAmpResolved = psiAmp != 0;
	input->psiAmpBelongsToActor = psiAmp != 0 && psiAmp->getOwner() == actor;
	input->psiAmpInSpecifiedHand =
		psiAmp != 0 &&
		psiAmp->getSlot() != 0 &&
		psiAmp->getSlot()->getId() == parsed.activeHand &&
		psiAmp->getSlot()->getType() == INV_HAND;
	input->psiAmpIsPsiAmp =
		psiAmp != 0 && psiAmp->getRules() != 0 && psiAmp->getRules()->getBattleType() == BT_PSIAMP;
	input->actorHasPsiSkill =
		actor != 0 && actor->getBaseStats() != 0 && actor->getBaseStats()->psiSkill > 0;

	BattleUnit *target = findUnitById(battle, parsed.targetUnitId);
	input->targetResolved = target != 0;
	input->targetFriendlyRosterSoldier =
		target != 0 && CompanionTacticalAuthorityCore::isCompanionFriendlyRosterSoldierTarget(target);
	input->targetGenuineHostile =
		target != 0 &&
		target->getOriginalFaction() == FACTION_HOSTILE &&
		target->getFaction() == FACTION_HOSTILE;
	input->targetVisible = target != 0 && target->getVisible();
	input->targetLineOfSightOk = true;
	if (psiAmp != 0 && psiAmp->getRules() != 0 && psiAmp->getRules()->isLOSRequired() &&
	    actor != 0 && target != 0)
	{
		std::vector<BattleUnit *> *visible = actor->getVisibleUnits();
		input->targetLineOfSightOk = visible != 0 &&
			std::find(visible->begin(), visible->end(), target) != visible->end();
	}

	const int mindControlTu = actor != 0 && psiAmp != 0 ? actor->getActionTUs(BA_MINDCONTROL, psiAmp) : 0;
	input->insufficientTuForMindControl = actor == 0 || psiAmp == 0 || mindControlTu <= 0 ||
		!game->checkReservedTU(actor, mindControlTu, true);
}

void fillMindProbeUseValidationInput(
	CompanionCommandCore::MindProbeUseValidationInput *input,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &sessionId,
	const CompanionCommandCore::MindProbeUseCommandParsed &parsed,
	int actorUnitId,
	bool actorIsPlayerSoldier,
	bool actorAlive,
	bool actorAiControlled,
	bool humanOverrideRevoked,
	BattleUnit *actor)
{
	fillBindingValidationInput(
		input,
		game,
		battle,
		battleInitialized,
		sessionId,
		parsed.snapshotSha256,
		parsed.sessionId,
		parsed.turn,
		parsed.stateVersion,
		actorUnitId,
		actorIsPlayerSoldier,
		actorAlive,
		actorAiControlled,
		humanOverrideRevoked);
	input->mindProbeBattleItemId = parsed.mindProbeBattleItemId;
	input->activeHand = parsed.activeHand;
	input->targetUnitId = parsed.targetUnitId;
	input->activeHandValid = parsed.activeHand == "STR_LEFT_HAND" || parsed.activeHand == "STR_RIGHT_HAND";

	BattleItem *mindProbe = findBattleItemByIdOnUnit(actor, parsed.mindProbeBattleItemId);
	input->mindProbeResolved = mindProbe != 0;
	input->mindProbeBelongsToActor = mindProbe != 0 && mindProbe->getOwner() == actor;
	input->mindProbeInSpecifiedHand =
		mindProbe != 0 &&
		mindProbe->getSlot() != 0 &&
		mindProbe->getSlot()->getId() == parsed.activeHand &&
		mindProbe->getSlot()->getType() == INV_HAND;
	input->mindProbeIsMindProbe =
		mindProbe != 0 && mindProbe->getRules() != 0 && mindProbe->getRules()->getBattleType() == BT_MINDPROBE;
	input->mindProbeUsableEnvironment =
		mindProbe != 0 && battle != 0 && battle->getItemUsable(mindProbe).empty();

	BattleUnit *target = findUnitById(battle, parsed.targetUnitId);
	input->targetResolved = target != 0;
	input->targetFriendlyRosterSoldier =
		target != 0 && CompanionTacticalAuthorityCore::isCompanionFriendlyRosterSoldierTarget(target);
	input->targetGenuineHostile =
		target != 0 &&
		target->getOriginalFaction() == FACTION_HOSTILE &&
		target->getFaction() == FACTION_HOSTILE;
	input->targetVisible = target != 0 && target->getVisible();
	input->targetLineOfSightOk = true;
	if (mindProbe != 0 && mindProbe->getRules() != 0 && mindProbe->getRules()->isLOSRequired() &&
	    actor != 0 && target != 0)
	{
		std::vector<BattleUnit *> *visible = actor->getVisibleUnits();
		input->targetLineOfSightOk = visible != 0 &&
			std::find(visible->begin(), visible->end(), target) != visible->end();
	}

	const int useTu = actor != 0 && mindProbe != 0 ? actor->getActionTUs(BA_USE, mindProbe) : 0;
	input->insufficientTuForUse = actor == 0 || mindProbe == 0 || useTu <= 0 ||
		!game->checkReservedTU(actor, useTu, true);
}

void fillMeleeAttackValidationInput(
	CompanionCommandCore::MeleeAttackValidationInput *input,
	BattlescapeGame *game,
	SavedBattleGame *battle,
	SavedGame *campaign,
	bool battleInitialized,
	const std::string &sessionId,
	const CompanionCommandCore::MeleeAttackCommandParsed &parsed,
	int actorUnitId,
	bool actorIsPlayerSoldier,
	bool actorAlive,
	bool actorAiControlled,
	bool humanOverrideRevoked,
	BattleUnit *actor)
{
	fillBindingValidationInput(
		input,
		game,
		battle,
		battleInitialized,
		sessionId,
		parsed.snapshotSha256,
		parsed.sessionId,
		parsed.turn,
		parsed.stateVersion,
		actorUnitId,
		actorIsPlayerSoldier,
		actorAlive,
		actorAiControlled,
		humanOverrideRevoked);
	input->meleeWeaponBattleItemId = parsed.meleeWeaponBattleItemId;
	input->activeHand = parsed.activeHand;
	input->targetUnitId = parsed.targetUnitId;
	input->activeHandValid = parsed.activeHand == "STR_LEFT_HAND" || parsed.activeHand == "STR_RIGHT_HAND";

	BattleItem *meleeWeapon = findBattleItemByIdOnUnit(actor, parsed.meleeWeaponBattleItemId);
	input->meleeWeaponResolved = meleeWeapon != 0;
	input->meleeWeaponBelongsToActor = meleeWeapon != 0 && meleeWeapon->getOwner() == actor;
	input->meleeWeaponInSpecifiedHand =
		meleeWeapon != 0 &&
		meleeWeapon->getSlot() != 0 &&
		meleeWeapon->getSlot()->getId() == parsed.activeHand &&
		meleeWeapon->getSlot()->getType() == INV_HAND;
	input->meleeWeaponIsMelee =
		meleeWeapon != 0 && meleeWeapon->getRules() != 0 && meleeWeapon->getRules()->getBattleType() == BT_MELEE;
	BattleItem *nativeMelee = actor != 0 ? actor->getMeleeWeapon() : 0;
	input->meleeWeaponMatchesNativeSelection =
		meleeWeapon != 0 && nativeMelee != 0 && meleeWeapon->getId() == nativeMelee->getId();
	input->meleeWeaponUsableEnvironment =
		meleeWeapon != 0 && battle != 0 && battle->getItemUsable(meleeWeapon).empty();

	BattleUnit *target = findUnitById(battle, parsed.targetUnitId);
	input->targetResolved = target != 0;
	input->targetFriendlyRosterSoldier =
		target != 0 && CompanionTacticalAuthorityCore::isCompanionFriendlyRosterSoldierTarget(target);
	input->targetGenuineHostile =
		target != 0 &&
		target->getOriginalFaction() == FACTION_HOSTILE &&
		target->getFaction() == FACTION_HOSTILE;
	input->targetVisible = target != 0 && target->getVisible();
	input->targetLineOfSightOk = false;
	if (actor != 0 && target != 0)
	{
		std::vector<BattleUnit *> *visible = actor->getVisibleUnits();
		input->targetLineOfSightOk = visible != 0 &&
			std::find(visible->begin(), visible->end(), target) != visible->end();
	}

	const int meleeTu = actor != 0 && meleeWeapon != 0 ? actor->getActionTUs(BA_HIT, meleeWeapon) : 0;
	const int turnTu = CompanionMeleeExecutionCore::estimateMeleeTurnSteps(actor, target);
	input->insufficientTuForMelee = actor == 0 || meleeWeapon == 0 || meleeTu <= 0 ||
		actor->getTimeUnits() < meleeTu + turnTu ||
		!game->checkReservedTU(actor, meleeTu + turnTu, true);
	(void)campaign;
}

bool shouldReadCommandInboxNow(const std::string &commandPath)
{
	time_t mtime = 0;
	if (!commandFileMtime(commandPath, &mtime))
	{
		return false;
	}
	const bool poll = CompanionCommandRuntimeSupport::shouldPollCommandInboxFile(
		g_active.inFlight,
		mtime,
		g_inboxCachedMtime,
		msSince(g_inboxLastPollTime));
	if (poll)
	{
		g_inboxCachedMtime = mtime;
		g_inboxLastPollTime = std::chrono::steady_clock::now();
	}
	return poll;
}

bool isCompanionMoveActor(BattleUnit *actor, SavedGame *campaign)
{
	return CompanionTacticalAuthorityCore::isLiveCampaignPlayerSoldierUnit(actor, campaign);
}

void logNotAiControlledAuthorityOnce(
	const std::string &commandId,
	const CompanionSoldierOwnershipCore::RelayControlDiagnostics &d,
	int unitId)
{
	static std::string s_lastCommandId;
	static std::string s_lastDiagSignature;
	std::ostringstream sig;
	sig << "u=" << unitId
	    << " read=" << (d.controlFileReadOk ? 1 : 0)
	    << " nonempty=" << (d.controlFileNonEmpty ? 1 : 0)
	    << " parse=" << (d.controlJsonParseOk ? 1 : 0)
	    << " tactAi=" << (d.soldierInTacticalAiSet ? 1 : 0)
	    << " campMode=" << static_cast<int>(d.campaignMode)
	    << " bind=" << (d.relayBindingMatch ? 1 : 0)
	    << " asn=" << (d.assignmentPresent ? 1 : 0)
	    << " asnAi=" << (d.assignmentIsAi ? 1 : 0)
	    << " durDoc=" << (d.durableIdsInDocument ? 1 : 0)
	    << " rcamp=" << (d.relayCampaignIdNonEmpty ? 1 : 0)
	    << " rtac=" << (d.relayTacticalBattleIdNonEmpty ? 1 : 0)
	    << " cid=" << (d.campaignIdMatch ? 1 : 0)
	    << " tbid=" << (d.tacticalBattleIdMatch ? 1 : 0)
	    << " sess=" << (d.sessionBindingMatch ? 1 : 0)
	    << " relayAi=" << (d.relayAiControlled ? 1 : 0)
	    << " permit=" << (d.aiCommandPermitted ? 1 : 0);
	const std::string signature = sig.str();
	if (commandId == s_lastCommandId && signature == s_lastDiagSignature)
	{
		return;
	}
	s_lastCommandId = commandId;
	s_lastDiagSignature = signature;
	logCommandDiagnostic(
		"authority NOT_AI_CONTROLLED command_id=" + commandId.substr(0, 8) + "... unit=" + std::to_string(unitId) +
			" control_read=" + (d.controlFileReadOk ? "1" : "0") +
			" nonempty=" + (d.controlFileNonEmpty ? "1" : "0") +
			" parse=" + (d.controlJsonParseOk ? "1" : "0") +
			" soldier_in_tactical_ai_set=" + (d.soldierInTacticalAiSet ? "1" : "0") +
			" campaign_mode=" + std::string(d.campaignMode == CompanionSoldierOwnershipCore::CONTROL_AI ? "AI" : "HUMAN") +
			" relay_binding=" + (d.relayBindingMatch ? "1" : "0") +
			" assignment_present=" + (d.assignmentPresent ? "1" : "0") +
			" assignment_ai=" + (d.assignmentIsAi ? "1" : "0") +
			" durable_ids_in_doc=" + (d.durableIdsInDocument ? "1" : "0") +
			" relay_campaign_nonempty=" + (d.relayCampaignIdNonEmpty ? "1" : "0") +
			" relay_tactical_nonempty=" + (d.relayTacticalBattleIdNonEmpty ? "1" : "0") +
			" campaign_id_match=" + (d.campaignIdMatch ? "1" : "0") +
			" tactical_battle_id_match=" + (d.tacticalBattleIdMatch ? "1" : "0") +
			" session_bind_match=" + (d.sessionBindingMatch ? "1" : "0") +
			" relay_ai_controlled=" + (d.relayAiControlled ? "1" : "0") +
			" ai_command_permitted=" + (d.aiCommandPermitted ? "1" : "0"));
}

void maybeLogNotAiControlledReject(
	const std::string &rejectCode,
	const std::string &commandId,
	int actorUnitId,
	SavedGame *campaign,
	SavedBattleGame *battle,
	const std::string &controlJson,
	bool controlFileReadOk,
	const std::string &sessionId)
{
	if (rejectCode != "NOT_AI_CONTROLLED" || actorUnitId <= 0 || battle == 0)
	{
		return;
	}
	BattleUnit *actor = findUnitById(battle, actorUnitId);
	const bool liveActor = isCompanionMoveActor(actor, campaign);
	CompanionSoldierOwnershipCore::RelayControlBindingContext ctx = {};
	ctx.battleSessionId = sessionId;
	if (campaign != 0)
	{
		ctx.campaignId = campaign->getCompanionCampaignId();
	}
	ctx.tacticalBattleId = battle->getCompanionTacticalBattleId();

	const std::set<int> &tacticalAiIds = battle->getCompanionTacticalAiSoldierIds();
	const bool soldierInTacticalAi = tacticalAiIds.find(actorUnitId) != tacticalAiIds.end();

	const CompanionSoldierOwnershipCore::SoldierControlMode campaignMode =
		CompanionCampaignOwnershipCore::resolveCampaignSoldierControlMode(tacticalAiIds, actorUnitId, liveActor);

	const CompanionSoldierOwnershipCore::RelayControlDiagnostics d =
		CompanionSoldierOwnershipCore::computeRelayControlDiagnostics(
			controlJson, controlFileReadOk, ctx, actorUnitId, campaignMode, soldierInTacticalAi);
	const std::string cid = commandId.empty() ? "unknown" : commandId;
	logNotAiControlledAuthorityOnce(cid, d, actorUnitId);
}

CompanionTacticalAuthorityCore::TacticalAuthorityDecision tacticalAuthorityForActor(
	SavedGame *campaign,
	SavedBattleGame *battle,
	BattleUnit *actor,
	const std::string &controlJson,
	const std::string &sessionId)
{
	if (actor == 0)
	{
		return CompanionTacticalAuthorityCore::TacticalAuthorityDecision { false, false };
	}
	const bool liveActor = isCompanionMoveActor(actor, campaign);
	const bool contextPresent = (campaign != 0);
	std::set<int> emptyAiIds;
	const std::set<int> &aiIds = (battle != 0)
		? battle->getCompanionTacticalAiSoldierIds()
		: (contextPresent ? campaign->getCompanionCampaignAiSoldierIds() : emptyAiIds);
	const std::string relayCampaignId = contextPresent ? campaign->getCompanionCampaignId() : std::string();
	const std::string relayTacticalBattleId = battle != 0 ? battle->getCompanionTacticalBattleId() : std::string();
	const CompanionTacticalAuthorityCore::TacticalAuthorityInput input =
		CompanionTacticalAuthorityCore::buildTacticalAuthorityInput(
			contextPresent,
			aiIds,
			liveActor,
			actor->getId(),
			controlJson,
			sessionId,
			relayCampaignId,
			relayTacticalBattleId);
	return CompanionTacticalAuthorityCore::evaluateTacticalAuthority(input);
}

long long currentEpochMillis()
{
	return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::system_clock::now().time_since_epoch()).count());
}

bool ensureBackupsDirectory(const std::string &snapshotDir)
{
	return CrossPlatform::createFolder(joinPath(snapshotDir, "backups"));
}

bool tryRenameInboxToBackups(
	const std::string &commandPath,
	const std::string &snapshotDir,
	const std::string &reasonToken,
	const std::string &commandId)
{
	if (!CrossPlatform::fileExists(commandPath))
	{
		return false;
	}
	if (!ensureBackupsDirectory(snapshotDir))
	{
		return false;
	}
	const std::string destName = CompanionCommandRuntimeSupport::buildArchivedInboxFileName(
		reasonToken, commandId, currentEpochMillis());
	const std::string destPath = joinPath(joinPath(snapshotDir, "backups"), destName.c_str());
	return CrossPlatform::moveFile(commandPath, destPath);
}

void interruptInFlightForBindingReset(const std::string &resultPath)
{
	if (!g_active.inFlight)
	{
		return;
	}
	std::string json;
	if (isThrowKind(g_active.kind))
	{
		json = buildThrowResultJson(
			g_active.throwParsed,
			CompanionCommandCore::CMD_INTERRUPTED,
			"Battle binding reset.",
			g_active.startPos,
			g_active.startPos,
			0,
			false,
			g_lastSnapshotSha256,
			g_active.inboxDigest);
	}
	else if (isGuidedLaunchKind(g_active.kind))
	{
		json = buildGuidedLaunchResultJson(
			g_active.guidedLaunchParsed,
			CompanionCommandCore::CMD_INTERRUPTED,
			"Battle binding reset.",
			g_active.startPos,
			g_active.startPos,
			0,
			false,
			g_lastSnapshotSha256,
			g_active.inboxDigest);
	}
	else if (isDirectedFireKind(g_active.kind) || isMcDirectedFireKind(g_active.kind))
	{
		json = buildSnapShotResultJson(
			g_active.snapParsed,
			CompanionCommandCore::CMD_INTERRUPTED,
			"Battle binding reset.",
			g_active.startPos,
			g_active.startPos,
			0,
			false,
			g_lastSnapshotSha256,
			g_active.inboxDigest);
	}
	else if (isMeleeKind(g_active.kind))
	{
		json = buildMeleeAttackResultJson(
			g_active.meleeParsed,
			CompanionCommandCore::CMD_INTERRUPTED,
			"Battle binding reset.",
			g_active.startPos,
			g_active.startPos,
			0,
			false,
			g_lastSnapshotSha256,
			g_active.inboxDigest,
			-1,
			false,
			false,
			false,
			false,
			std::string());
	}
	else
	{
		json = buildMoveResultJson(
			g_active.moveParsed,
			CompanionCommandCore::CMD_INTERRUPTED,
			"Battle binding reset.",
			g_active.startPos,
			g_active.startPos,
			0,
			false,
			false,
			g_lastSnapshotSha256,
			g_active.inboxDigest);
	}
	writeResultFile(resultPath, json);
	logCommandDiagnostic("in-flight command interrupted command_id=" + g_active.commandId.substr(0, 8) +
		"... reason=binding_reset");
	g_active.inFlight = false;
	g_active.kind = ActiveCommand::KIND_NONE;
	clearRosterCasualtyDeferClock();
}

std::string snapshotSha256ForTerminalCommandResult(
	SavedBattleGame *battle,
	CompanionCommandCore::CommandLifecycleStatus terminalStatus)
{
	if (battle != 0 &&
	    CompanionCommandRuntimeSupport::shouldExportSnapshotBeforeTerminalCommandResult(terminalStatus))
	{
		// R04-02: snapshot capture stays here; its file writes run on the persistence worker ahead of
		// this result's terminal append and projection (FIFO), so the snapshot lands before the result.
		// AUDIT-10 A10-04: the prepared digest is recorded with its attempt; submitClaimTerminal claims it
		// only once that attempt is published (resolveTerminalSnapshotClaim).
		g_terminalSnapshotClaim = TerminalSnapshotClaim();
		g_terminalSnapshotClaim.requested = true;
		CompanionSnapshot::tryExportDeferred(battle, &g_terminalSnapshotClaim.digest,
			g_rulesReferenceExportMod, &g_terminalSnapshotClaim.attempt);
		return g_terminalSnapshotClaim.digest;
	}
	return g_lastSnapshotSha256;
}

static void clearRosterCasualtyDeferClock()
{
	g_active.rosterCasualtyDeferStartedAtMs = 0;
}

static void captureDispatchAuthoritySnapshot(
	const std::string &controlJson,
	bool controlPresent,
	bool aiCommandPermitted)
{
	g_active.dispatchControlJson = controlJson;
	g_active.dispatchControlPresent = controlPresent && !controlJson.empty();
	g_active.dispatchAuthorityPermitted = aiCommandPermitted && g_active.dispatchControlPresent;
}

static void clearDispatchAuthoritySnapshot()
{
	g_active.dispatchAuthorityPermitted = false;
	g_active.dispatchControlPresent = false;
	g_active.dispatchControlJson.clear();
}

static void beginInFlightCommand()
{
	g_active.inFlight = true;
	g_active.authorityRevokedInFlight = false;
	g_active.authorityRevokedContextUnavailable = false;
	++g_active.inFlightAuthorityObsGen;
	g_active.fireBattleGeneration = g_battleGeneration;
	clearDispatchAuthoritySnapshot();
	g_validatedInFlightAuthority = ValidatedInFlightAuthority();
	g_log.inFlightAuthorityObs.reset();
	g_log.inFlightAuthorityPollSeq = 0;
	g_log.inFlightAuthorityObsStartedMs = 0;
	const long long now = Worker::monotonicMs();
	g_log.inFlightAuthorityInFlightSinceMs = now;
	g_log.nextInFlightAuthorityPollMs = now;
	clearRosterCasualtyDeferClock();
}

static bool shouldDelayInFlightTerminalCompletion(
	BattlescapeGame *game,
	SavedBattleGame *battle,
	CompanionCommandCore::CommandLifecycleStatus terminal)
{
	if (terminal == CompanionCommandCore::CMD_EXECUTING)
	{
		return true;
	}
	if (!CompanionCommandRuntimeSupport::shouldExportSnapshotBeforeTerminalCommandResult(terminal))
	{
		clearRosterCasualtyDeferClock();
		return false;
	}
	if (!CompanionCommandCasualtySettlement::isRosterCasualtySnapshotWorkUnsettled(game, battle))
	{
		clearRosterCasualtyDeferClock();
		return false;
	}
	const long long nowMs = currentEpochMillis();
	if (g_active.rosterCasualtyDeferStartedAtMs == 0)
	{
		g_active.rosterCasualtyDeferStartedAtMs = nowMs;
		logCommandDiagnostic("deferring terminal snapshot for roster casualty settlement command_id="
			+ g_active.commandId.substr(0, 8) + "...");
	}
	if (CompanionCommandCasualtySettlementCore::shouldDeferRosterCasualtySettlement(
		    g_active.rosterCasualtyDeferStartedAtMs, nowMs))
	{
		return true;
	}
	logCommandDiagnostic("roster casualty settlement defer timeout; finalizing terminal snapshot command_id="
		+ g_active.commandId.substr(0, 8) + "...");
	clearRosterCasualtyDeferClock();
	return false;
}

bool tryArchiveStaleInboxForExport(
	SavedBattleGame *battle,
	const CompanionCommandRuntimeSupport::SnapshotExportBinding &exportBinding)
{
	const std::string dir = snapshotDirectory();
	if (dir.empty() || battle == 0 || exportBinding.snapshotSha256.empty())
	{
		return false;
	}
	const std::string commandPath = joinPath(dir, "tactical-command.json");
	const std::string journalPath = joinPath(dir, "tactical-command-journal.json");
	std::string commandJson;
	if (!readTextFile(commandPath, &commandJson))
	{
		return false;
	}
	CompanionCommandRuntimeSupport::InboxCommandBinding inbox = {};
	if (!CompanionCommandRuntimeSupport::parseInboxCommandBinding(commandJson, &inbox))
	{
		return false;
	}
	if (!g_log.ready)
	{
		return false; // consumed-id membership unknown until the claim log is open
	}
	const bool journaled = commandIdConsumed(inbox.commandId);
	const CompanionCommandRuntimeSupport::StaleInboxArchiveReason reason =
		CompanionCommandRuntimeSupport::evaluateStaleInboxArchive(
			inbox,
			exportBinding,
			journaled,
			g_active.inFlight,
			g_active.commandId);
	if (reason == CompanionCommandRuntimeSupport::STALE_INBOX_KEEP)
	{
		return false;
	}
	const char *reasonToken = reason == CompanionCommandRuntimeSupport::STALE_INBOX_JOURNAL_DUPLICATE
		? "journaled"
		: "stale-binding";
	if (tryRenameInboxToBackups(commandPath, dir, reasonToken, inbox.commandId))
	{
		g_inboxCachedMtime = 0;
		logCommandDiagnostic("archived stale inbox command_id=" + inbox.commandId.substr(0, 8) +
			"... reason=" + reasonToken);
		return true;
	}
	return false;
}

void tryArchiveStaleInboxForSessionChange(SavedBattleGame *battle)
{
	const std::string dir = snapshotDirectory();
	if (dir.empty() || battle == 0)
	{
		return;
	}
	const std::string commandPath = joinPath(dir, "tactical-command.json");
	std::string commandJson;
	if (!readTextFile(commandPath, &commandJson))
	{
		return;
	}
	CompanionCommandRuntimeSupport::InboxCommandBinding inbox = {};
	if (!CompanionCommandRuntimeSupport::parseInboxCommandBinding(commandJson, &inbox))
	{
		return;
	}
	if (inbox.sessionId == battle->getCompanionEventLog().getSessionId())
	{
		return;
	}
	if (g_active.inFlight && g_active.commandId == inbox.commandId)
	{
		return;
	}
	if (tryRenameInboxToBackups(commandPath, dir, "stale-session", inbox.commandId))
	{
		g_inboxCachedMtime = 0;
		logCommandDiagnostic("archived inbox with stale session command_id=" + inbox.commandId.substr(0, 8) + "...");
	}
}

static std::string activeInFlightCommandSessionId()
{
	if (!g_active.inFlight)
	{
		return std::string();
	}
	switch (g_active.kind)
	{
	case ActiveCommand::KIND_MOVE:
	case ActiveCommand::KIND_HWP_MOVE:
	case ActiveCommand::KIND_MC_MOVE:
		return g_active.moveParsed.sessionId;
	case ActiveCommand::KIND_SNAP_SHOT:
	case ActiveCommand::KIND_AUTO_SHOT:
	case ActiveCommand::KIND_AIMED_SHOT:
	case ActiveCommand::KIND_MC_SNAP_SHOT:
	case ActiveCommand::KIND_MC_AUTO_SHOT:
	case ActiveCommand::KIND_MC_AIMED_SHOT:
		return g_active.snapParsed.sessionId;
	case ActiveCommand::KIND_HWP_FIRE:
		return g_active.hwpFireParsed.sessionId;
	case ActiveCommand::KIND_HWP_GUIDED_LAUNCH:
		return g_active.hwpGuidedLaunchParsed.sessionId;
	case ActiveCommand::KIND_THROW:
	case ActiveCommand::KIND_MC_THROW:
		return g_active.throwParsed.sessionId;
	case ActiveCommand::KIND_GUIDED_LAUNCH:
		return g_active.guidedLaunchParsed.sessionId;
	case ActiveCommand::KIND_MELEE:
		return g_active.meleeParsed.sessionId;
	default:
		return std::string();
	}
}

static bool tryTerminalizePersistedCrossSessionOpenResult(
	SavedBattleGame *battle,
	const std::string &liveSessionId,
	const std::string &commandPath,
	const std::string &resultPath,
	const std::string &journalPath)
{
	if (battle == 0 || liveSessionId.empty())
	{
		return false;
	}

	std::string resultJson;
	if (!readTextFile(resultPath, &resultJson))
	{
		return false;
	}
	std::string resultCommandId;
	std::string resultStatus;
	std::string resultSessionId;
	std::string resultInboxDigest;
	if (!CompanionCommandRuntimeSupport::parseTacticalResultSessionBinding(
		    resultJson, &resultCommandId, &resultStatus, &resultSessionId, &resultInboxDigest))
	{
		return false;
	}
	if (resultCommandId.empty())
	{
		return false;
	}

	if (!commandIdConsumed(resultCommandId))
	{
		return false;
	}

	std::string commandJson;
	const bool inboxPresent = readTextFile(commandPath, &commandJson);
	std::string inboxCommandId;
	std::string inboxSessionId;
	std::string inboxCommandType;
	if (inboxPresent)
	{
		CompanionJsonLite::extractJsonStringField(commandJson, "command_id", &inboxCommandId);
		CompanionJsonLite::extractJsonStringField(commandJson, "session_id", &inboxSessionId);
		CompanionJsonLite::extractJsonStringField(commandJson, "command_type", &inboxCommandType);
	}
	else
	{
		CompanionJsonLite::extractJsonStringField(resultJson, "command_type", &inboxCommandType);
	}

	if (!CompanionCommandRuntimeSupport::shouldRecoverPersistedCrossSessionOrphan(
		    liveSessionId,
		    inboxSessionId,
		    resultSessionId,
		    resultStatus,
		    inboxCommandId,
		    resultCommandId,
		    g_active.inFlight,
		    g_active.inFlight ? g_active.commandId : std::string(),
		    activeInFlightCommandSessionId()))
	{
		return false;
	}

	if (inboxPresent)
	{
		if (inboxCommandId != resultCommandId)
		{
			return false;
		}
		if (!resultInboxDigest.empty())
		{
			std::string inboxDigest;
			if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest) ||
			    inboxDigest != resultInboxDigest)
			{
				return false;
			}
		}
	}
	else
	{
		if (inboxCommandType.empty())
		{
			CompanionJsonLite::extractJsonStringField(resultJson, "command_type", &inboxCommandType);
		}
		if (inboxSessionId.empty())
		{
			inboxSessionId = resultSessionId;
		}
		inboxCommandId = resultCommandId;
		if (inboxCommandType.empty() || resultCommandId.empty() || resultInboxDigest.empty())
		{
			return false;
		}
	}

	const char *publicReason =
		CompanionCommandRuntimeSupport::sessionBoundaryInterruptedPublicReasonForCommandType(inboxCommandType);
	const std::string resultSnapshotSha256 =
		snapshotSha256ForTerminalCommandResult(battle, CompanionCommandCore::CMD_INTERRUPTED);
	std::string inboxDigestHex;
	if (inboxPresent)
	{
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigestHex))
		{
			return false;
		}
	}
	else
	{
		inboxDigestHex = resultInboxDigest;
	}

	std::string json;
	if (inboxCommandType == "MOVE")
	{
		CompanionCommandCore::MoveCommandParsed parsed = {};
		if (!(inboxPresent
		          ? CompanionCommandCore::parseMoveCommandJson(commandJson, &parsed)
		          : CompanionCommandRuntimeSupport::parseMoveParsedFromOpenResultJson(resultJson, &parsed)))
		{
			return false;
		}
		BattleUnit *actor = findUnitById(battle, parsed.actorUnitId);
		const Position pos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		json = buildMoveResultJson(
			parsed,
			CompanionCommandCore::CMD_INTERRUPTED,
			publicReason,
			pos,
			pos,
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(),
			false,
			resultSnapshotSha256,
			inboxDigestHex);
	}
	else if (inboxCommandType == "MC_MOVE")
	{
		CompanionCommandCore::MoveCommandParsed parsed = {};
		if (!(inboxPresent
		          ? CompanionCommandCore::parseMcMoveCommandJson(commandJson, &parsed)
		          : CompanionCommandRuntimeSupport::parseMoveParsedFromOpenResultJson(resultJson, &parsed)))
		{
			return false;
		}
		BattleUnit *actor = findUnitById(battle, parsed.actorUnitId);
		const Position pos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		const int mcDirection = actor != 0 ? actor->getDirection() : -1;
		json = buildMoveResultJson(
			parsed,
			CompanionCommandCore::CMD_INTERRUPTED,
			publicReason,
			pos,
			pos,
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(),
			false,
			resultSnapshotSha256,
			inboxDigestHex,
			0,
			-1,
			false,
			false,
			mcDirection);
	}
	else if (inboxCommandType == "HWP_MOVE")
	{
		CompanionCommandCore::MoveCommandParsed parsed = {};
		if (!(inboxPresent
		          ? CompanionCommandCore::parseHwpMoveCommandJson(commandJson, &parsed)
		          : CompanionCommandRuntimeSupport::parseMoveParsedFromOpenResultJson(resultJson, &parsed)))
		{
			return false;
		}
		BattleUnit *actor = findUnitById(battle, parsed.actorUnitId);
		const Position pos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		const int hwpDirection = actor != 0 ? actor->getDirection() : -1;
		json = buildMoveResultJson(
			parsed,
			CompanionCommandCore::CMD_INTERRUPTED,
			publicReason,
			pos,
			pos,
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(),
			false,
			resultSnapshotSha256,
			inboxDigestHex,
			0,
			-1,
			false,
			false,
			hwpDirection);
	}
	else if (inboxCommandType == "SNAP_SHOT" || inboxCommandType == "AUTO_SHOT" || inboxCommandType == "AIMED_SHOT")
	{
		CompanionCommandCore::SnapShotCommandParsed snapParsed = {};
		if (!(inboxPresent
		          ? CompanionCommandCore::parseSnapShotCommandJson(commandJson, &snapParsed)
		          : CompanionCommandRuntimeSupport::parseSnapShotParsedFromOpenResultJson(resultJson, &snapParsed)))
		{
			return false;
		}
		BattleUnit *actor = findUnitById(battle, snapParsed.actorUnitId);
		const Position pos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		json = buildSnapShotResultJson(
			snapParsed,
			CompanionCommandCore::CMD_INTERRUPTED,
			publicReason,
			pos,
			pos,
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(),
			resultSnapshotSha256,
			inboxDigestHex);
	}
	else if (inboxCommandType == "TURN_FACE")
	{
		CompanionCommandCore::TurnFaceCommandParsed turnFaceParsed = {};
		if (!(inboxPresent
		          ? CompanionCommandCore::parseTurnFaceCommandJson(commandJson, &turnFaceParsed)
		          : CompanionCommandRuntimeSupport::parseTurnFaceParsedFromOpenResultJson(resultJson, &turnFaceParsed)))
		{
			return false;
		}
		BattleUnit *actor = findUnitById(battle, turnFaceParsed.actorUnitId);
		const Position pos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		json = buildTurnFaceResultJson(
			turnFaceParsed,
			CompanionCommandCore::CMD_INTERRUPTED,
			publicReason,
			pos,
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(),
			resultSnapshotSha256,
			inboxDigestHex,
			-1,
			-1);
	}
	else if (inboxCommandType == "KNEEL")
	{
		CompanionCommandCore::KneelCommandParsed kneelParsed = {};
		if (!(inboxPresent
		          ? CompanionCommandCore::parseKneelCommandJson(commandJson, &kneelParsed)
		          : CompanionCommandRuntimeSupport::parseKneelParsedFromOpenResultJson(resultJson, &kneelParsed)))
		{
			return false;
		}
		BattleUnit *actor = findUnitById(battle, kneelParsed.actorUnitId);
		const Position pos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		json = buildKneelResultJson(
			kneelParsed,
			CompanionCommandCore::CMD_INTERRUPTED,
			publicReason,
			pos,
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(),
			resultSnapshotSha256,
			inboxDigestHex);
	}
	else if (inboxCommandType == "STAND")
	{
		CompanionCommandCore::StandCommandParsed standParsed = {};
		if (inboxPresent)
		{
			if (!CompanionCommandCore::parseStandCommandJson(commandJson, &standParsed))
			{
				return false;
			}
		}
		else if (!CompanionCommandRuntimeSupport::parseKneelParsedFromOpenResultJson(resultJson, &standParsed))
		{
			return false;
		}
		BattleUnit *actor = findUnitById(battle, standParsed.actorUnitId);
		const Position pos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		json = buildKneelResultJson(
			standParsed,
			CompanionCommandCore::CMD_INTERRUPTED,
			publicReason,
			pos,
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(),
			resultSnapshotSha256,
			inboxDigestHex);
	}
	else if (inboxCommandType == "MELEE_ATTACK")
	{
		CompanionCommandCore::MeleeAttackCommandParsed meleeParsed = {};
		if (!(inboxPresent
		          ? CompanionCommandCore::parseMeleeAttackCommandJson(commandJson, &meleeParsed)
		          : CompanionCommandRuntimeSupport::parseMeleeParsedFromOpenResultJson(resultJson, &meleeParsed)))
		{
			return false;
		}
		BattleUnit *actor = findUnitById(battle, meleeParsed.actorUnitId);
		const Position pos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		json = buildMeleeAttackResultJson(
			meleeParsed,
			CompanionCommandCore::CMD_INTERRUPTED,
			publicReason,
			pos,
			pos,
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(),
			resultSnapshotSha256,
			inboxDigestHex,
			-1,
			false,
			false,
			false,
			false,
			std::string());
	}
	else
	{
		return false;
	}

	writeResultFile(resultPath, json);
	logTerminalOnce(resultCommandId, CompanionCommandCore::CMD_INTERRUPTED);
	logCommandDiagnostic(
		"persisted cross-session orphan command_id=" + resultCommandId.substr(0, 8) + "...");
	if (g_active.inFlight && g_active.commandId == resultCommandId)
	{
		g_active.inFlight = false;
		g_active.kind = ActiveCommand::KIND_NONE;
		clearRosterCasualtyDeferClock();
	}
	tryArchiveStaleInboxForSessionChange(battle);
	g_inboxCachedMtime = 0;
	return true;
}

static void tryRecoverPersistedCrossSessionOrphanOnBinding(SavedBattleGame *battle)
{
	const std::string dir = snapshotDirectory();
	if (dir.empty() || battle == 0)
	{
		return;
	}
	const std::string liveSessionId = battle->getCompanionEventLog().getSessionId();
	tryTerminalizePersistedCrossSessionOpenResult(
		battle,
		liveSessionId,
		joinPath(dir, "tactical-command.json"),
		joinPath(dir, "tactical-result.json"),
		joinPath(dir, "tactical-command-journal.json"));
}

} // namespace

void onBattleCompanionBindingContext(SavedBattleGame *battle)
{
	if (battle == 0)
	{
		return;
	}
	const std::string sessionId = battle->getCompanionEventLog().getSessionId();
	const std::string tacticalId = battle->getCompanionTacticalBattleId();
	tryRecoverPersistedCrossSessionOrphanOnBinding(battle);
	const bool hadPriorContext = !g_boundSessionId.empty() || !g_boundTacticalBattleId.empty();
	const bool contextChanged = hadPriorContext &&
		(sessionId != g_boundSessionId || tacticalId != g_boundTacticalBattleId);
	if (contextChanged)
	{
		++g_battleGeneration;
		CompanionRelayPublicationFreshnessCore::onBattleSessionContextChanged();
		const std::string dir = snapshotDirectory();
		if (!dir.empty())
		{
			interruptInFlightForBindingReset(joinPath(dir, "tactical-result.json"));
		}
		g_active.inFlight = false;
		g_active.kind = ActiveCommand::KIND_NONE;
		clearRosterCasualtyDeferClock();
		g_inboxCachedMtime = 0;
		tryArchiveStaleInboxForSessionChange(battle);
	}
	if (!sessionId.empty())
	{
		g_boundSessionId = sessionId;
	}
	if (!tacticalId.empty())
	{
		g_boundTacticalBattleId = tacticalId;
	}
}

void archiveStaleInboxAfterSnapshotExport(SavedBattleGame *battle, const std::string &snapshotSha256LowerHex)
{
	if (battle == 0 || snapshotSha256LowerHex.empty())
	{
		return;
	}
	CompanionCommandRuntimeSupport::SnapshotExportBinding exportBinding = {};
	exportBinding.sessionId = battle->getCompanionEventLog().getSessionId();
	exportBinding.snapshotSha256 = snapshotSha256LowerHex;
	exportBinding.turn = battle->getTurn();
	exportBinding.stateVersion = battle->getCompanionEventLog().getLatestSeq();
	tryArchiveStaleInboxForExport(battle, exportBinding);
}

void noteSnapshotExportSha256(const std::string &sha256LowerHex)
{
	g_lastSnapshotSha256 = sha256LowerHex;
}

void noteSnapshotExportStateVersion(int latestEventSeq)
{
	g_lastExportedStateVersion = latestEventSeq;
}

bool isMoveInFlight()
{
	return g_active.inFlight &&
		(g_active.kind == ActiveCommand::KIND_MOVE || g_active.kind == ActiveCommand::KIND_HWP_MOVE ||
		 g_active.kind == ActiveCommand::KIND_MC_MOVE);
}

bool isRosterDirectedFireInFlight(SavedBattleGame *battle)
{
	if (!g_active.inFlight || !isDirectedFireKind(g_active.kind))
	{
		return false;
	}
	const BattleUnit *unit = findUnitById(battle, g_active.snapParsed.actorUnitId);
	return unit != 0 && !unit->isOut();
}

bool isRosterThrowOrGuidedLaunchInFlight(SavedBattleGame *battle)
{
	if (!g_active.inFlight || !isTaggedThrowOrLaunchKind(g_active.kind))
	{
		return false;
	}
	const BattleUnit *unit = findUnitById(battle, g_active.kind == ActiveCommand::KIND_THROW
		? g_active.throwParsed.actorUnitId
		: g_active.guidedLaunchParsed.actorUnitId);
	return unit != 0 && !unit->isOut();
}

bool isRosterMeleeInFlight(SavedBattleGame *battle)
{
	if (!g_active.inFlight || !isMeleeKind(g_active.kind))
	{
		return false;
	}
	const BattleUnit *unit = findUnitById(battle, g_active.meleeParsed.actorUnitId);
	return unit != 0 && !unit->isOut();
}

bool shouldStopRosterFire(SavedBattleGame *battle, long long fireGeneration)
{
	if (!fireGeneration)
		return false;
	return !g_active.inFlight ||
		(!isTaggedThrowOrLaunchKind(g_active.kind) && !isDirectedFireKind(g_active.kind) && !isMeleeKind(g_active.kind)) ||
		fireGeneration != g_active.inFlightAuthorityObsGen || g_active.authorityRevokedInFlight ||
		!battle || battle != g_battleGenerationBattle || g_active.fireBattleGeneration != g_battleGeneration ||
		battle->getCompanionEventLog().getSessionId() != activeInFlightCommandSessionId();
}

void serviceWithdrawOutsideBattle()
{
	// Geoscape and Basescape: no battle, so no command can be executing in this process. The claim
	// log is serviced too, so an acknowledged claim made for a battle that ended is released.
	CompanionSnapshot::serviceDeferredExports(0);
	serviceClaimLog(std::string());
	if (g_log.ready)
	{
		serviceUnhandedClaim(std::string(), false);
	}
	serviceWithdrawRequest(std::string(), false);
}

void enablePersistenceWorker()
{
	Worker::enableAsync();
}

void shutdownPersistenceWorker()
{
	Worker::shutdownDrain(Worker::SHUTDOWN_DRAIN_MS);
}

bool hasApplicableInFlightAuthorityObservationForTestHarness()
{
	return g_active.inFlight
		&& g_validatedInFlightAuthority.commandObsGeneration == g_active.inFlightAuthorityObsGen
		&& g_validatedInFlightAuthority.receivedAtMs > 0;
}

std::string projectedResultJsonForTestHarness()
{
	return g_log.knownResultJson;
}

long long inFlightAuthorityObsGenerationForTestHarness()
{
	return g_active.inFlight ? g_active.inFlightAuthorityObsGen : 0;
}

long long inboxObservationCountForTestHarness()
{
	return g_inboxObservationCountForTestHarness;
}

std::string lastObservedInboxForTestHarness()
{
	return g_lastInboxBytes;
}

std::string inFlightCommandIdForTestHarness()
{
	return g_active.inFlight ? g_active.commandId : std::string();
}

long long inFlightAuthorityObservationSeqForTestHarness()
{
	return hasApplicableInFlightAuthorityObservationForTestHarness() ? g_validatedInFlightAuthority.pollSeq : 0;
}

long long inFlightNativeCancelRequestCountForTestHarness()
{
	return g_inFlightNativeCancelRequests;
}

ResultProjectionStatusForTestHarness resultProjectionStatusForTestHarness()
{
	ResultProjectionStatusForTestHarness s;
	s.intendedJson = g_log.lastProjectionSubmitted;
	s.publishedJson = g_log.publishedResultJson;
	s.inFlight = static_cast<bool>(g_log.projectionInFlight);
	s.admissionPending = static_cast<bool>(g_log.pendingProjection);
	s.retryScheduled = static_cast<bool>(g_log.projectionRetry);
	s.recoveryRequired = g_log.projectionRecoveryRequired;
	s.consecutiveFailures = g_log.projectionConsecutiveFailures;
	s.lastOsError = g_log.projectionLastOsError;
	s.attempts = g_log.projectionAttempts;
	s.failures = g_log.projectionFailures;
	s.retries = g_log.projectionRetries;
	s.startupDecision = g_log.startupResultDecision;
	return s;
}

bool isClaimLogReadyForTestHarness()
{
	return g_log.ready;
}

void abandonInFlightCommandForTestHarness()
{
	g_active.inFlight = false;
	g_active.kind = ActiveCommand::KIND_NONE;
	g_active.inFlightAuthorityObsGen = 0;
	clearDispatchAuthoritySnapshot();
	g_validatedInFlightAuthority = ValidatedInFlightAuthority();
	clearRosterCasualtyDeferClock();
	// Stage 4: the harness discards the command together with its relay files, so the
	// in-process claim bookkeeping goes too. Production never calls this function; there an
	// abandoned claim is promoted as an uncertain terminal by serviceDurableCommandState().
	g_durable = DurableClaimState();
	g_withdraw = WithdrawServiceState();
	g_terminalSnapshotClaim = TerminalSnapshotClaim();
	// The claim log is reopened from disk on the next tick (the harness may have reset its files).
	resetClaimLogRuntime();
	g_log.knownResultJson.clear();
	g_log.pendingResultJson.clear();
	g_inboxCachedMtime = 0;
	g_lastInboxBytes.clear();
}

int getInFlightActorUnitId()
{
	if (!g_active.inFlight)
	{
		return -1;
	}
	switch (g_active.kind)
	{
	case ActiveCommand::KIND_MOVE:
	case ActiveCommand::KIND_HWP_MOVE:
	case ActiveCommand::KIND_MC_MOVE:
		return g_active.moveParsed.actorUnitId;
	case ActiveCommand::KIND_SNAP_SHOT:
	case ActiveCommand::KIND_AUTO_SHOT:
	case ActiveCommand::KIND_AIMED_SHOT:
	case ActiveCommand::KIND_MC_SNAP_SHOT:
	case ActiveCommand::KIND_MC_AUTO_SHOT:
	case ActiveCommand::KIND_MC_AIMED_SHOT:
		return g_active.snapParsed.actorUnitId;
	case ActiveCommand::KIND_HWP_FIRE:
		return g_active.hwpFireParsed.actorUnitId;
	case ActiveCommand::KIND_HWP_GUIDED_LAUNCH:
		return g_active.hwpGuidedLaunchParsed.actorUnitId;
	case ActiveCommand::KIND_THROW:
	case ActiveCommand::KIND_MC_THROW:
		return g_active.throwParsed.actorUnitId;
	case ActiveCommand::KIND_GUIDED_LAUNCH:
		return g_active.guidedLaunchParsed.actorUnitId;
	case ActiveCommand::KIND_MELEE:
		return g_active.meleeParsed.actorUnitId;
	default:
		return -1;
	}
}

void notifySnapShotProjectileLaunched(int actorUnitId, long long fireGeneration)
{
	if (!g_active.inFlight || !isDirectedFireOrHwpFireKind(g_active.kind) ||
	    fireGeneration != (isDirectedFireKind(g_active.kind) ? g_active.inFlightAuthorityObsGen : 0))
	{
		return;
	}
	if (isHwpFireKind(g_active.kind))
	{
		if (actorUnitId != g_active.hwpFireParsed.actorUnitId)
		{
			return;
		}
	}
	else if (isMcDirectedFireKind(g_active.kind))
	{
		if (actorUnitId != g_active.snapParsed.actorUnitId)
		{
			return;
		}
	}
	else if (actorUnitId != g_active.snapParsed.actorUnitId)
	{
		return;
	}
	g_active.snapProjectileLaunched = true;
}

void notifyThrowProjectileLaunched(int actorUnitId, long long actionGeneration)
{
	if (!g_active.inFlight ||
	    actionGeneration != (isTaggedThrowOrLaunchKind(g_active.kind) ? g_active.inFlightAuthorityObsGen : 0))
	{
		return;
	}
	if (!isThrowOrGuidedLaunchKind(g_active.kind) && !isHwpGuidedLaunchKind(g_active.kind))
	{
		return;
	}
	if (isThrowKind(g_active.kind))
	{
		if (actorUnitId != g_active.throwParsed.actorUnitId)
		{
			return;
		}
	}
	else if (isHwpGuidedLaunchKind(g_active.kind))
	{
		if (actorUnitId != g_active.hwpGuidedLaunchParsed.actorUnitId)
		{
			return;
		}
	}
	else if (actorUnitId != g_active.guidedLaunchParsed.actorUnitId)
	{
		return;
	}
	g_active.snapProjectileLaunched = true;
}

void noteSnapShotBattleActionPop(int actorUnitId, const std::string &actionResult, long long fireGeneration)
{
	if (!g_active.inFlight || !isDirectedFireOrHwpFireKind(g_active.kind) ||
	    fireGeneration != (isDirectedFireKind(g_active.kind) ? g_active.inFlightAuthorityObsGen : 0))
	{
		return;
	}
	const int activeActor = isHwpFireKind(g_active.kind)
		? g_active.hwpFireParsed.actorUnitId
		: g_active.snapParsed.actorUnitId;
	if (actorUnitId != activeActor || g_active.snapProjectileLaunched)
	{
		return;
	}
	if (!actionResult.empty())
	{
		g_active.snapActionResult = actionResult;
	}
}

static std::string companionMeleePublicTargetStatus(BattleUnit *target)
{
	if (target == 0)
	{
		return std::string();
	}
	if (target->getStatus() == STATUS_DEAD || target->getHealth() <= 0)
	{
		return "dead";
	}
	if (target->getStatus() == STATUS_UNCONSCIOUS ||
	    (target->getHealth() > 0 && target->getStunlevel() >= target->getHealth()))
	{
		return "unconscious";
	}
	return "active";
}

void noteMeleeAttackResolved(int actorUnitId, long long actionGeneration, bool meleeHit)
{
	if (!g_active.inFlight || !isMeleeKind(g_active.kind) || actionGeneration != g_active.inFlightAuthorityObsGen)
	{
		return;
	}
	if (actorUnitId != g_active.meleeParsed.actorUnitId)
	{
		return;
	}
	g_active.meleeAttackResolved = true;
	g_active.meleeHit = meleeHit;
}

void noteMeleeBattleActionPop(int actorUnitId, const std::string &actionResult, long long actionGeneration)
{
	if (!g_active.inFlight || !isMeleeKind(g_active.kind) || actionGeneration != g_active.inFlightAuthorityObsGen)
	{
		return;
	}
	if (actorUnitId != g_active.meleeParsed.actorUnitId)
	{
		return;
	}
	if (!actionResult.empty())
	{
		g_active.meleeActionResult = actionResult;
	}
}

void noteThrowBattleActionPop(int actorUnitId, const std::string &actionResult, long long actionGeneration)
{
	if (!g_active.inFlight || !isThrowOrGuidedLaunchKind(g_active.kind) ||
	    actionGeneration != (isTaggedThrowOrLaunchKind(g_active.kind) ? g_active.inFlightAuthorityObsGen : 0))
	{
		return;
	}
	if (isThrowKind(g_active.kind))
	{
		if (actorUnitId != g_active.throwParsed.actorUnitId || g_active.snapProjectileLaunched)
		{
			return;
		}
	}
	else if (actorUnitId != g_active.guidedLaunchParsed.actorUnitId || g_active.snapProjectileLaunched)
	{
		return;
	}
	if (!actionResult.empty())
	{
		g_active.snapActionResult = actionResult;
	}
}

void noteWalkBattleActionPop(int actorUnitId, const std::string &actionResult)
{
	if (!g_active.inFlight ||
	    (g_active.kind != ActiveCommand::KIND_MOVE && g_active.kind != ActiveCommand::KIND_HWP_MOVE &&
	     g_active.kind != ActiveCommand::KIND_MC_MOVE))
	{
		return;
	}
	if (actorUnitId != g_active.moveParsed.actorUnitId)
	{
		return;
	}
	if (!actionResult.empty())
	{
		g_active.walkActionResult = actionResult;
	}
}

static bool tryResolveOrphanedDirectedFireSessionBoundary(
	BattlescapeGame *game,
	SavedBattleGame *battle,
	const std::string &liveSessionId,
	const std::string &commandPath,
	const std::string &resultPath,
	const std::string &journalPath)
{
	if (g_active.inFlight || battle == 0)
	{
		return false;
	}
	return tryTerminalizePersistedCrossSessionOpenResult(
		battle, liveSessionId, commandPath, resultPath, journalPath);
}

static bool tryRehydrateOrphanedDirectedFireActive(
	BattlescapeGame *game,
	SavedBattleGame *battle,
	const std::string &liveSessionId,
	const std::string &commandPath,
	const std::string &resultPath,
	const std::string &journalPath)
{
	if (g_active.inFlight || game == 0 || battle == 0)
	{
		return false;
	}
	std::string resultJson;
	if (!readTextFile(resultPath, &resultJson))
	{
		return false;
	}
	std::string status;
	std::string resultCommandId;
	std::string resultInboxDigest;
	CompanionJsonLite::extractJsonStringField(resultJson, "status", &status);
	if (status != "EXECUTING")
	{
		return false;
	}
	CompanionJsonLite::extractJsonStringField(resultJson, "command_id", &resultCommandId);
	std::string resultSessionId;
	CompanionJsonLite::extractJsonStringField(resultJson, "session_id", &resultSessionId);
	if (resultCommandId.empty())
	{
		return false;
	}

	if (!commandIdConsumed(resultCommandId))
	{
		return false;
	}

	std::string commandJson;
	if (!readTextFile(commandPath, &commandJson))
	{
		return false;
	}
	std::string inboxCommandId;
	std::string inboxCommandType;
	CompanionJsonLite::extractJsonStringField(commandJson, "command_id", &inboxCommandId);
	CompanionJsonLite::extractJsonStringField(commandJson, "command_type", &inboxCommandType);
	if (inboxCommandId != resultCommandId)
	{
		return false;
	}
	if (inboxCommandType != "SNAP_SHOT" && inboxCommandType != "AUTO_SHOT" && inboxCommandType != "AIMED_SHOT")
	{
		return false;
	}

	CompanionCommandCore::SnapShotCommandParsed snapParsed = {};
	if (!CompanionCommandCore::parseSnapShotCommandJson(commandJson, &snapParsed))
	{
		return false;
	}

	if (!CompanionCommandRuntimeSupport::shouldRehydrateOrphanedDirectedFireForSession(
		    liveSessionId, snapParsed.sessionId, resultSessionId))
	{
		return false;
	}

	std::string inboxDigest;
	if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
	{
		return false;
	}
	CompanionJsonLite::extractJsonStringField(resultJson, "inbox_sha256", &resultInboxDigest);
	if (!resultInboxDigest.empty() && resultInboxDigest != inboxDigest)
	{
		return false;
	}

	BattleUnit *actor = findUnitById(battle, snapParsed.actorUnitId);
	beginInFlightCommand();
	g_active.kind = directedFireKindForCommandType(inboxCommandType);
	g_active.commandId = resultCommandId;
	g_active.inboxDigest = inboxDigest;
	g_active.snapParsed = snapParsed;
	g_active.startPos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
	g_active.snapProjectileLaunched = false;
	g_active.snapActionResult.clear();

	logCommandDiagnostic("rehydrated orphaned in-flight command_id=" + resultCommandId.substr(0, 8) + "...");
	return true;
}

static bool tryRehydrateOrphanedMeleeActive(
	BattlescapeGame *game,
	SavedBattleGame *battle,
	const std::string &liveSessionId,
	const std::string &commandPath,
	const std::string &resultPath,
	const std::string &journalPath)
{
	if (g_active.inFlight || game == 0 || battle == 0)
	{
		return false;
	}
	std::string resultJson;
	if (!readTextFile(resultPath, &resultJson))
	{
		return false;
	}
	std::string status;
	std::string resultCommandId;
	std::string resultSessionId;
	std::string resultInboxDigest;
	CompanionJsonLite::extractJsonStringField(resultJson, "status", &status);
	if (status != "EXECUTING")
	{
		return false;
	}
	CompanionJsonLite::extractJsonStringField(resultJson, "command_id", &resultCommandId);
	CompanionJsonLite::extractJsonStringField(resultJson, "session_id", &resultSessionId);
	if (resultCommandId.empty())
	{
		return false;
	}

	if (!commandIdConsumed(resultCommandId))
	{
		return false;
	}

	std::string commandJson;
	if (!readTextFile(commandPath, &commandJson))
	{
		return false;
	}
	std::string inboxCommandId;
	std::string inboxCommandType;
	CompanionJsonLite::extractJsonStringField(commandJson, "command_id", &inboxCommandId);
	CompanionJsonLite::extractJsonStringField(commandJson, "command_type", &inboxCommandType);
	if (inboxCommandId != resultCommandId)
	{
		return false;
	}
	if (inboxCommandType != "MELEE_ATTACK")
	{
		return false;
	}

	CompanionCommandCore::MeleeAttackCommandParsed meleeParsed = {};
	if (!CompanionCommandCore::parseMeleeAttackCommandJson(commandJson, &meleeParsed))
	{
		return false;
	}

	if (!CompanionCommandRuntimeSupport::shouldRehydrateOrphanedDirectedFireForSession(
		    liveSessionId, meleeParsed.sessionId, resultSessionId))
	{
		return false;
	}

	std::string inboxDigest;
	if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
	{
		return false;
	}
	CompanionJsonLite::extractJsonStringField(resultJson, "inbox_sha256", &resultInboxDigest);
	if (!resultInboxDigest.empty() && resultInboxDigest != inboxDigest)
	{
		return false;
	}

	BattleUnit *actor = findUnitById(battle, meleeParsed.actorUnitId);
	beginInFlightCommand();
	g_active.kind = ActiveCommand::KIND_MELEE;
	g_active.commandId = resultCommandId;
	g_active.inboxDigest = inboxDigest;
	g_active.meleeParsed = meleeParsed;
	g_active.startPos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
	g_active.meleeAttackResolved = false;
	g_active.meleeHit = false;
	g_active.targetIncapacitated = false;
	g_active.targetKilled = false;
	g_active.meleeTargetStatus.clear();
	g_active.meleeActionResult.clear();
	g_active.tuAtAcceptance = actor != 0 ? actor->getTimeUnits() : -1;

	logCommandDiagnostic("rehydrated orphaned melee command_id=" + resultCommandId.substr(0, 8) + "...");
	return true;
}

static bool pollInboxAsync(const std::string &commandPath, const std::string &sessionId, std::string *inbox)
{
	if (jobDone(g_log.inboxPoll))
	{
		const auto job = g_log.inboxPoll;
		g_log.inboxPoll.reset();
		if (job->battleGeneration == g_battleGeneration && job->session == sessionId && job->present)
		{
			inbox->swap(job->bytes);
			return true;
		}
	}
	const long long now = Worker::monotonicMs();
	if (!g_log.inboxPoll && now >= g_log.nextInboxPollMs)
	{
		std::shared_ptr<InboxPollJob> job(new InboxPollJob());
		job->path = commandPath;
		job->battleGeneration = g_battleGeneration;
		job->session = sessionId;
		if (submitOrdered(job))
		{
			g_log.inboxPoll = job;
			g_log.nextInboxPollMs = now + CompanionCommandRuntimeSupport::COMMAND_INBOX_MIN_POLL_INTERVAL_MS;
		}
	}
	return false;
}

static std::shared_ptr<ClaimInputsJob> readInputsAfterClaim(const std::string &controlPath, const std::string &sessionId)
{
	if (!g_log.claimInputs)
	{
		std::shared_ptr<ClaimInputsJob> job(new ClaimInputsJob());
		job->dir = durableDirectory();
		job->controlPath = controlPath;
		job->claimSeq = g_durable.claimSeq;
		job->battleGeneration = g_battleGeneration;
		if (submitOrdered(job))
		{
			g_log.claimInputs = job;
		}
		return std::shared_ptr<ClaimInputsJob>();
	}
	if (!jobDone(g_log.claimInputs))
	{
		return std::shared_ptr<ClaimInputsJob>();
	}
	const auto job = g_log.claimInputs;
	g_log.claimInputs.reset();
	if (job->claimSeq != g_durable.claimSeq || job->battleGeneration != g_battleGeneration)
	{
		return std::shared_ptr<ClaimInputsJob>();
	}
	if (!job->withdraw.empty())
	{
		processWithdrawRequest(job->withdraw, sessionId, true);
	}
	if (!g_durable.claimActive || g_durable.terminalPending || g_log.append || g_log.appendUncertain)
	{
		return std::shared_ptr<ClaimInputsJob>();
	}
	if (!job->inboxPresent || Durable::sha256HexOf(job->inbox) != g_durable.inboxDigest)
	{
		releaseClaimNotExecuted("inbox_changed");
		return std::shared_ptr<ClaimInputsJob>();
	}
	g_log.revalidatedClaimSeq = job->claimSeq;
	return job;
}

static int inFlightActorUnitIdForObservation()
{
	if (!g_active.inFlight)
	{
		return -1;
	}
	switch (g_active.kind)
	{
	case ActiveCommand::KIND_MOVE:
	case ActiveCommand::KIND_HWP_MOVE:
	case ActiveCommand::KIND_MC_MOVE:
		return g_active.moveParsed.actorUnitId;
	case ActiveCommand::KIND_MELEE:
		return g_active.meleeParsed.actorUnitId;
	case ActiveCommand::KIND_SNAP_SHOT:
	case ActiveCommand::KIND_AUTO_SHOT:
	case ActiveCommand::KIND_AIMED_SHOT:
	case ActiveCommand::KIND_MC_SNAP_SHOT:
	case ActiveCommand::KIND_MC_AUTO_SHOT:
	case ActiveCommand::KIND_MC_AIMED_SHOT:
		return g_active.snapParsed.actorUnitId;
	case ActiveCommand::KIND_THROW:
	case ActiveCommand::KIND_MC_THROW:
		return g_active.throwParsed.actorUnitId;
	case ActiveCommand::KIND_GUIDED_LAUNCH:
	case ActiveCommand::KIND_HWP_GUIDED_LAUNCH:
		return g_active.guidedLaunchParsed.actorUnitId;
	case ActiveCommand::KIND_HWP_FIRE:
		return g_active.hwpFireParsed.actorUnitId;
	default:
		return -1;
	}
}

static bool inFlightActorLocallyAiControlled(SavedBattleGame *battle, BattleUnit *unit)
{
	if (unit == 0 || battle == 0)
	{
		return false;
	}
	return battle->getCompanionTacticalAiSoldierIds().count(unit->getId()) != 0;
}

static void evaluateInFlightAuthorityFromControlJson(
	SavedGame *campaign,
	SavedBattleGame *battle,
	BattleUnit *unit,
	const std::string &controlJson,
	bool controlPresent,
	const std::string &sessionId,
	bool *aiPermitted,
	InFlightAuthorityResolveState *denyState)
{
	*aiPermitted = false;
	*denyState = IF_AUTH_RESOLVE_UNAVAILABLE;
	if (unit == 0 || battle == 0)
	{
		return;
	}
	if (!inFlightActorLocallyAiControlled(battle, unit))
	{
		*denyState = IF_AUTH_RESOLVE_REVOKED;
		return;
	}
	if (!controlPresent || controlJson.empty())
	{
		return;
	}
	const CompanionTacticalAuthorityCore::TacticalAuthorityDecision authority =
		tacticalAuthorityForActor(campaign, battle, unit, controlJson, sessionId);
	if (authority.aiCommandPermitted)
	{
		*aiPermitted = true;
		return;
	}
	CompanionSoldierOwnershipCore::RelayControlBindingContext ctx = {};
	ctx.battleSessionId = sessionId;
	if (campaign != 0)
	{
		ctx.campaignId = campaign->getCompanionCampaignId();
	}
	ctx.tacticalBattleId = battle->getCompanionTacticalBattleId();
	const CompanionSoldierOwnershipCore::RelayControlDiagnostics diag =
		CompanionSoldierOwnershipCore::computeRelayControlDiagnostics(
			controlJson, true, ctx, unit->getId(),
			CompanionCampaignOwnershipCore::resolveCampaignSoldierControlMode(
				battle->getCompanionTacticalAiSoldierIds(), unit->getId(),
				isCompanionMoveActor(unit, campaign)),
			battle->getCompanionTacticalAiSoldierIds().count(unit->getId()) != 0);
	*denyState = (!diag.controlJsonParseOk || !diag.relayBindingMatch)
		? IF_AUTH_RESOLVE_UNAVAILABLE
		: IF_AUTH_RESOLVE_REVOKED;
}

static void serviceInFlightAuthorityObservation(const std::string &controlPath, const std::string &sessionId)
{
	if (!Worker::asyncEnabled() || !g_active.inFlight)
	{
		return;
	}
	if (jobDone(g_log.inFlightAuthorityObs))
	{
		const auto job = g_log.inFlightAuthorityObs;
		g_log.inFlightAuthorityObs.reset();
		g_log.inFlightAuthorityObsStartedMs = 0;
		const int actorId = inFlightActorUnitIdForObservation();
		if (job->battleGeneration == g_battleGeneration && job->sessionId == sessionId
		    && job->commandId == g_active.commandId
		    && job->commandObsGeneration == g_active.inFlightAuthorityObsGen
		    && job->actorUnitId == actorId && job->pollSeq >= g_validatedInFlightAuthority.pollSeq)
		{
			g_validatedInFlightAuthority.commandObsGeneration = job->commandObsGeneration;
			g_validatedInFlightAuthority.pollSeq = job->pollSeq;
			g_validatedInFlightAuthority.receivedAtMs =
				job->acquiredAtMs > 0 ? job->acquiredAtMs : Worker::monotonicMs();
			g_validatedInFlightAuthority.controlPresent = job->present;
			g_validatedInFlightAuthority.controlJson = job->present ? job->bytes : std::string();
		}
	}
	const long long now = Worker::monotonicMs();
	const bool duePoll = !g_log.inFlightAuthorityObs && now >= g_log.nextInFlightAuthorityPollMs;
	if (duePoll)
	{
		const int actorId = inFlightActorUnitIdForObservation();
		if (actorId <= 0)
		{
			return;
		}
		std::shared_ptr<InFlightAuthorityObsJob> job(new InFlightAuthorityObsJob());
		job->path = controlPath;
		job->battleGeneration = g_battleGeneration;
		job->sessionId = sessionId;
		job->commandId = g_active.commandId;
		job->actorUnitId = actorId;
		job->commandObsGeneration = g_active.inFlightAuthorityObsGen;
		job->pollSeq = ++g_log.inFlightAuthorityPollSeq;
		if (submitOrdered(job))
		{
			g_log.inFlightAuthorityObs = job;
			g_log.inFlightAuthorityObsStartedMs = now;
			g_log.nextInFlightAuthorityPollMs = now + IN_FLIGHT_AUTHORITY_POLL_INTERVAL_MS;
		}
	}
}

static InFlightAuthorityResolveResult resolveInFlightAuthorityForUnit(
	SavedGame *campaign,
	SavedBattleGame *battle,
	BattleUnit *unit,
	const std::string &controlPath,
	const std::string &sessionId,
	const std::string &syncControlJson,
	bool syncControlReadOk)
{
	InFlightAuthorityResolveResult out;
	if (unit == 0)
	{
		out.state = IF_AUTH_RESOLVE_UNAVAILABLE;
		return out;
	}
	if (!Worker::asyncEnabled())
	{
		bool aiPermitted = false;
		InFlightAuthorityResolveState deny = IF_AUTH_RESOLVE_UNAVAILABLE;
		const bool controlPresent = syncControlReadOk && !syncControlJson.empty();
		evaluateInFlightAuthorityFromControlJson(
			campaign, battle, unit, syncControlJson, controlPresent, sessionId, &aiPermitted, &deny);
		if (aiPermitted)
		{
			out.state = IF_AUTH_RESOLVE_PERMITTED;
			out.aiCommandPermitted = true;
		}
		else
		{
			out.state = deny;
		}
		return out;
	}

	serviceInFlightAuthorityObservation(controlPath, sessionId);
	const long long now = Worker::monotonicMs();
	if (!inFlightActorLocallyAiControlled(battle, unit))
	{
		out.state = IF_AUTH_RESOLVE_REVOKED;
		return out;
	}

	const bool refreshOutstanding = g_log.inFlightAuthorityObs && !jobDone(g_log.inFlightAuthorityObs);
	if (refreshOutstanding && g_log.inFlightAuthorityObsStartedMs > 0
	    && now - g_log.inFlightAuthorityObsStartedMs > IN_FLIGHT_AUTHORITY_WORKER_STALL_MAX_MS)
	{
		out.state = IF_AUTH_RESOLVE_UNAVAILABLE;
		return out;
	}

	const bool haveApplicableObservation =
		g_validatedInFlightAuthority.commandObsGeneration == g_active.inFlightAuthorityObsGen
		&& g_validatedInFlightAuthority.receivedAtMs > 0;

	if (!haveApplicableObservation)
	{
		bool dispatchPermitted = false;
		InFlightAuthorityResolveState dispatchDeny = IF_AUTH_RESOLVE_UNAVAILABLE;
		if (g_active.dispatchControlPresent)
		{
			evaluateInFlightAuthorityFromControlJson(
				campaign, battle, unit, g_active.dispatchControlJson, true, sessionId,
				&dispatchPermitted, &dispatchDeny);
		}
		if (!dispatchPermitted)
		{
			out.state = dispatchDeny;
			return out;
		}
		if (now - g_log.inFlightAuthorityInFlightSinceMs > IN_FLIGHT_AUTHORITY_INITIAL_OBSERVATION_MAX_MS)
		{
			out.state = IF_AUTH_RESOLVE_UNAVAILABLE;
			return out;
		}
		out.state = IF_AUTH_RESOLVE_PERMITTED_DEFER_TERMINAL;
		out.aiCommandPermitted = true;
		return out;
	}

	const long long observationAgeMs = now - g_validatedInFlightAuthority.receivedAtMs;
	if (observationAgeMs > IN_FLIGHT_AUTHORITY_MAX_OBSERVATION_AGE_MS)
	{
		out.state = IF_AUTH_RESOLVE_UNAVAILABLE;
		return out;
	}

	bool aiPermitted = false;
	InFlightAuthorityResolveState deny = IF_AUTH_RESOLVE_UNAVAILABLE;
	evaluateInFlightAuthorityFromControlJson(
		campaign, battle, unit, g_validatedInFlightAuthority.controlJson,
		g_validatedInFlightAuthority.controlPresent, sessionId, &aiPermitted, &deny);
	if (!aiPermitted)
	{
		out.state = deny;
		return out;
	}

	if (refreshOutstanding)
	{
		out.state = IF_AUTH_RESOLVE_PERMITTED_DEFER_TERMINAL;
		out.aiCommandPermitted = true;
		return out;
	}

	out.state = IF_AUTH_RESOLVE_PERMITTED;
	out.aiCommandPermitted = true;
	return out;
}

static bool shouldDeferInFlightTerminalForAuthority(
	const InFlightAuthorityResolveResult &auth,
	bool battleBusy)
{
	return auth.state == IF_AUTH_RESOLVE_PERMITTED_DEFER_TERMINAL
		&& auth.aiCommandPermitted
		&& battleBusy;
}

static void applyInFlightAuthorityToCompletion(
	const InFlightAuthorityResolveResult &auth,
	bool battleBusy,
	bool *aiCommandPermitted,
	bool *authorityObservationPending,
	bool *authorityContextUnavailable)
{
	*authorityObservationPending = shouldDeferInFlightTerminalForAuthority(auth, battleBusy);
	*authorityContextUnavailable = auth.state == IF_AUTH_RESOLVE_UNAVAILABLE;
	*aiCommandPermitted = auth.aiCommandPermitted;
}

/// AUDIT-10 P03-D1 (roster directed fire, THROW, GUIDED_LAUNCH; HWP fire and guided launch; MC directed
/// fire): on the first in-flight observation that AI authority is gone, latch the revocation and request
/// native cancellation exactly once. Stock
/// semantics are kept: rounds, TU and ammunition already committed stand. Later ticks keep the command in
/// flight (the terminal evaluator waits for an idle native stack) and must not cancel again: each stock
/// cancel() skips the trajectory then in flight. The latched interruption then overrides the live
/// observation, so a later restored assignment cannot turn the interrupted command into COMPLETED.
static void applyLatchedInFlightRevocation(
	BattlescapeGame *game,
	BattleUnit *unit,
	bool permittedNow,
	bool contextUnavailableNow,
	bool *aiCommandPermitted,
	bool *authorityObservationPending,
	bool *authorityContextUnavailable)
{
	if (!g_active.authorityRevokedInFlight && unit != 0 && !permittedNow)
	{
		g_active.authorityRevokedInFlight = true;
		g_active.authorityRevokedContextUnavailable = contextUnavailableNow;
		++g_inFlightNativeCancelRequests;
		logCommandDiagnostic("in-flight AI authority revoked; requesting native cancellation once command_id="
			+ g_active.commandId.substr(0, 8) + "...");
		// Tagged turns, shots, throws, guided launches and melee strikes consume the latch at their next
		// commitment boundary. Generic cancel would skip a live trajectory or act on an unrelated front state.
		if (!isDirectedFireKind(g_active.kind) && !isTaggedThrowOrLaunchKind(g_active.kind) && !isMeleeKind(g_active.kind))
			game->cancelCurrentAction();
	}
	if (g_active.authorityRevokedInFlight)
	{
		*aiCommandPermitted = false;
		*authorityObservationPending = false;
		*authorityContextUnavailable = g_active.authorityRevokedContextUnavailable;
	}
}

void tick(BattlescapeGame *game, SavedBattleGame *battle, SavedGame *campaign, bool battleInitialized)
{
	const CommandTickDepthGuard depthGuard;
	if (game == 0 || battle == 0)
	{
		return;
	}
	g_rulesReferenceExportMod = game->getMod();
	// R04-02: record snapshot exports whose deferred writes completed, before reading any inbox.
	CompanionSnapshot::serviceDeferredExports(battle);
	if (battle != g_battleGenerationBattle)
	{
		// A different battle object (new battle, save load): claims made for the old one never execute.
		++g_battleGeneration;
		g_battleGenerationBattle = battle;
	}
	const std::string dir = snapshotDirectory();
	if (dir.empty())
	{
		return;
	}
	const std::string controlPath = joinPath(dir, "companion-soldier-control.json");
	const std::string commandPath = joinPath(dir, "tactical-command.json");
	const std::string resultPath = joinPath(dir, "tactical-result.json");
	const std::string conflictPath = joinPath(dir, "tactical-command-conflict.json");
	const std::string journalPath = joinPath(dir, "tactical-command-journal.json");

	std::string controlJson;
	const bool asyncPersistence = Worker::asyncEnabled();
	bool controlReadOk = !asyncPersistence && readTextFile(controlPath, &controlJson);
	const std::string &sessionId = battle->getCompanionEventLog().getSessionId();

	const bool inspectLegacyExecution = !asyncPersistence ||
		(!g_durable.terminalPending && g_log.ready && !g_active.inFlight &&
		Durable::readResultEvidence(g_log.knownResultJson).status == "EXECUTING");
	if (inspectLegacyExecution && !tryRehydrateOrphanedMeleeActive(game, battle, sessionId, commandPath, resultPath, journalPath) &&
	    !tryRehydrateOrphanedDirectedFireActive(game, battle, sessionId, commandPath, resultPath, journalPath))
	{
		tryResolveOrphanedDirectedFireSessionBoundary(
			game, battle, sessionId, commandPath, resultPath, journalPath);
	}

	serviceDurableCommandState(resultPath, sessionId, battleInitialized);
	serviceWithdrawRequest(sessionId, battleInitialized);

	if (g_active.inFlight)
	{
		if (CompanionCommandRuntimeSupport::shouldDeferInFlightCommandCompletionWhileReentrant(g_commandTickDepth))
		{
			return;
		}
		if (isMeleeKind(g_active.kind))
		{
			BattleUnit *unit = findUnitById(battle, g_active.meleeParsed.actorUnitId);
			const InFlightAuthorityResolveResult auth = resolveInFlightAuthorityForUnit(
				campaign, battle, unit, controlPath, sessionId, controlJson, controlReadOk);
			if (shouldDeferInFlightTerminalForAuthority(auth, game->isBusy()))
			{
				return;
			}
			bool aiCommandPermitted = false;
			bool authorityObservationPending = false;
			bool authorityContextUnavailable = false;
			applyInFlightAuthorityToCompletion(
				auth, game->isBusy(), &aiCommandPermitted, &authorityObservationPending, &authorityContextUnavailable);
			applyLatchedInFlightRevocation(game, unit, auth.aiCommandPermitted,
				auth.state == IF_AUTH_RESOLVE_UNAVAILABLE,
				&aiCommandPermitted, &authorityObservationPending, &authorityContextUnavailable);
			// A turn not yet finished or a committed strike still resolving: the result waits for native settlement.
			if (game->isBusy())
				return;
			CompanionCommandCore::MeleeCompletionInput done = {};
			done.battleBusy = game->isBusy();
			done.actorAlive = unit != 0 && !unit->isOut();
			done.actorStillAiControlled = aiCommandPermitted;
			done.authorityObservationPending = authorityObservationPending;
			done.authorityContextUnavailable = authorityContextUnavailable;
			done.attackResolved = g_active.meleeAttackResolved;
			done.actionResult = g_active.meleeActionResult;

			const CompanionCommandCore::CommandLifecycleStatus terminal =
				CompanionCommandCore::evaluateMeleeTerminalStatus(done);
			if (shouldDelayInFlightTerminalCompletion(game, battle, terminal))
			{
				return;
			}

			std::string publicReason;
			if (terminal == CompanionCommandCore::CMD_INTERRUPTED)
			{
				publicReason = done.authorityContextUnavailable
					? "Melee attack interrupted: AI ownership context unavailable."
					: "Melee attack interrupted or incomplete.";
			}
			else if (terminal == CompanionCommandCore::CMD_FAILED)
			{
				publicReason = !done.actionResult.empty()
					? done.actionResult
					: "Melee attack did not resolve.";
			}

			const std::string resultSnapshotSha256 =
				snapshotSha256ForTerminalCommandResult(battle, terminal);
			const Position finalPos = unit != 0 ? unit->getPosition() : g_active.startPos;
			int tuSpent = -1;
			if (unit != 0 && g_active.tuAtAcceptance >= 0)
			{
				tuSpent = g_active.tuAtAcceptance - unit->getTimeUnits();
				if (tuSpent < 0)
				{
					tuSpent = -1;
				}
			}
			const bool includeOutcome = terminal == CompanionCommandCore::CMD_COMPLETED;
			// The target as settled: after damage, casualty checks and any knockout or death.
			BattleUnit *target = findUnitById(battle, g_active.meleeParsed.targetUnitId);
			if (target != 0)
			{
				g_active.targetIncapacitated = target->getStatus() == STATUS_UNCONSCIOUS ||
					(target->getHealth() > 0 && target->getStunlevel() >= target->getHealth());
				g_active.targetKilled = target->getStatus() == STATUS_DEAD || target->getHealth() <= 0;
				g_active.meleeTargetStatus = companionMeleePublicTargetStatus(target);
			}
			const std::string json = buildMeleeAttackResultJson(
				g_active.meleeParsed,
				terminal,
				publicReason,
				g_active.startPos,
				finalPos,
				unit != 0 ? unit->getTimeUnits() : 0,
				unit != 0 && unit->isKneeled(),
				resultSnapshotSha256,
				g_active.inboxDigest,
				tuSpent,
				includeOutcome,
				g_active.meleeHit,
				g_active.targetIncapacitated,
				g_active.targetKilled,
				includeOutcome ? g_active.meleeTargetStatus : std::string());
			writeResultFile(resultPath, json);
			logTerminalOnce(g_active.commandId, terminal);
			if (terminal == CompanionCommandCore::CMD_COMPLETED)
			{
				CompanionRelayPublicationFreshnessCore::noteTacticalBattleMutation();
			}
			g_active.inFlight = false;
			g_active.kind = ActiveCommand::KIND_NONE;
			clearRosterCasualtyDeferClock();
			return;
		}

		if (isThrowOrGuidedLaunchKind(g_active.kind))
		{
			const int actorUnitId = isThrowKind(g_active.kind)
				? g_active.throwParsed.actorUnitId
				: g_active.guidedLaunchParsed.actorUnitId;
			BattleUnit *unit = findUnitById(battle, actorUnitId);
			bool aiCommandPermitted = false;
			bool authorityObservationPending = false;
			bool authorityContextUnavailable = false;
			if (g_active.kind == ActiveCommand::KIND_MC_THROW)
			{
				aiCommandPermitted = CompanionTacticalMcHostileAuthorityCore::evaluateMcRemoteCommandAuthority(
					g_active.mcEquipmentAuthority).accepted;
			}
			else
			{
				const InFlightAuthorityResolveResult auth = resolveInFlightAuthorityForUnit(
					campaign, battle, unit, controlPath, sessionId, controlJson, controlReadOk);
				if (shouldDeferInFlightTerminalForAuthority(auth, game->isBusy()))
				{
					return;
				}
				applyInFlightAuthorityToCompletion(
					auth, game->isBusy(), &aiCommandPermitted, &authorityObservationPending, &authorityContextUnavailable);
				applyLatchedInFlightRevocation(game, unit, auth.aiCommandPermitted,
					auth.state == IF_AUTH_RESOLVE_UNAVAILABLE,
					&aiCommandPermitted, &authorityObservationPending, &authorityContextUnavailable);
			}
			// As for roster fire: actor loss must not settle a throw or launch whose native states are unfinished.
			if (isTaggedThrowOrLaunchKind(g_active.kind) && game->isBusy())
				return;
			CompanionCommandCore::SnapShotCompletionInput done = {};
			done.battleBusy = game->isBusy();
			done.actorAlive = unit != 0 && !unit->isOut();
			done.actorStillAiControlled = aiCommandPermitted;
			done.authorityObservationPending = authorityObservationPending;
			done.authorityContextUnavailable = authorityContextUnavailable;
			done.projectileLaunched = g_active.snapProjectileLaunched;
			done.actionResult = g_active.snapActionResult;

			const CompanionCommandCore::CommandLifecycleStatus terminal = isThrowKind(g_active.kind)
				? CompanionCommandCore::evaluateThrowTerminalStatus(done)
				: CompanionCommandCore::evaluateGuidedLaunchTerminalStatus(done);
			if (shouldDelayInFlightTerminalCompletion(game, battle, terminal))
			{
				return;
			}

			std::string publicReason;
			if (terminal == CompanionCommandCore::CMD_INTERRUPTED)
			{
				if (done.authorityContextUnavailable)
				{
					publicReason = isThrowKind(g_active.kind)
						? "Grenade throw interrupted: AI ownership context unavailable."
						: "Guided launch interrupted: AI ownership context unavailable.";
				}
				else
				{
					publicReason = isThrowKind(g_active.kind)
						? "Grenade throw interrupted or incomplete."
						: "Guided launch interrupted or incomplete.";
				}
			}
			else if (terminal == CompanionCommandCore::CMD_FAILED)
			{
				publicReason = !done.actionResult.empty()
					? done.actionResult
					: (isThrowKind(g_active.kind)
						? "Grenade throw did not resolve."
						: "Guided launch did not resolve.");
			}

			const std::string resultSnapshotSha256 =
				snapshotSha256ForTerminalCommandResult(battle, terminal);
			const Position finalPos = unit != 0 ? unit->getPosition() : g_active.startPos;
			const std::string json = isThrowKind(g_active.kind)
				? buildThrowResultJson(
					g_active.throwParsed,
					terminal,
					publicReason,
					g_active.startPos,
					finalPos,
					unit != 0 ? unit->getTimeUnits() : 0,
					unit != 0 && unit->isKneeled(),
					resultSnapshotSha256,
					g_active.inboxDigest)
				: buildGuidedLaunchResultJson(
					g_active.guidedLaunchParsed,
					terminal,
					publicReason,
					g_active.startPos,
					finalPos,
					unit != 0 ? unit->getTimeUnits() : 0,
					unit != 0 && unit->isKneeled(),
					resultSnapshotSha256,
					g_active.inboxDigest);
			writeResultFile(resultPath, json);
			logTerminalOnce(g_active.commandId, terminal);
			g_active.inFlight = false;
			g_active.kind = ActiveCommand::KIND_NONE;
			clearRosterCasualtyDeferClock();
			return;
		}

		if (isDirectedFireKind(g_active.kind))
		{
			BattleUnit *unit = findUnitById(battle, g_active.snapParsed.actorUnitId);
			const InFlightAuthorityResolveResult auth = resolveInFlightAuthorityForUnit(
				campaign, battle, unit, controlPath, sessionId, controlJson, controlReadOk);
			if (shouldDeferInFlightTerminalForAuthority(auth, game->isBusy()))
			{
				return;
			}
			bool aiCommandPermitted = false;
			bool authorityObservationPending = false;
			bool authorityContextUnavailable = false;
			applyInFlightAuthorityToCompletion(
				auth, game->isBusy(), &aiCommandPermitted, &authorityObservationPending, &authorityContextUnavailable);
			applyLatchedInFlightRevocation(game, unit, auth.aiCommandPermitted,
				auth.state == IF_AUTH_RESOLVE_UNAVAILABLE,
				&aiCommandPermitted, &authorityObservationPending, &authorityContextUnavailable);
			// Actor loss normally precedes the busy check in the shared evaluator.
			if (game->isBusy())
				return;
			CompanionCommandCore::SnapShotCompletionInput done = {};
			done.battleBusy = game->isBusy();
			done.actorAlive = unit != 0 && !unit->isOut();
			done.actorStillAiControlled = aiCommandPermitted;
			done.authorityObservationPending = authorityObservationPending;
			done.authorityContextUnavailable = authorityContextUnavailable;
			done.projectileLaunched = g_active.snapProjectileLaunched;
			done.actionResult = g_active.snapActionResult;

			const CompanionCommandCore::CommandLifecycleStatus terminal =
				CompanionCommandCore::evaluateSnapShotTerminalStatus(done);
			if (shouldDelayInFlightTerminalCompletion(game, battle, terminal))
			{
				return;
			}

			std::string publicReason;
			if (terminal == CompanionCommandCore::CMD_INTERRUPTED)
			{
				publicReason = done.authorityContextUnavailable
					? "Weapon fire interrupted: AI ownership context unavailable."
					: "Weapon fire interrupted or incomplete.";
			}
			else if (terminal == CompanionCommandCore::CMD_FAILED)
			{
				publicReason = !done.actionResult.empty()
					? done.actionResult
					: "Weapon fire did not resolve.";
			}

			const std::string resultSnapshotSha256 =
				snapshotSha256ForTerminalCommandResult(battle, terminal);
			const Position finalPos = unit != 0 ? unit->getPosition() : g_active.startPos;
			std::string json = buildSnapShotResultJson(
				g_active.snapParsed,
				terminal,
				publicReason,
				g_active.startPos,
				finalPos,
				unit != 0 ? unit->getTimeUnits() : 0,
				unit != 0 && unit->isKneeled(),
				resultSnapshotSha256,
				g_active.inboxDigest);
			if (done.actionResult == "STR_NOT_ENOUGH_TIME_UNITS"
			    || g_active.snapActionResult == "STR_NOT_ENOUGH_TIME_UNITS")
			{
				CompanionTuVisibilityCore::TuAccountingFields tu;
				tu.timeUnitsAtAcceptance = g_active.tuAtAcceptance;
				tu.timeUnitsRemaining = unit != 0 ? unit->getTimeUnits() : -1;
				tu.actionTuCost = g_active.directedFireTuCost;
				tu.facingTuStepsEstimated = g_active.directedFireFacingStepsEstimate;
				if (g_active.directedFireFacingStepsEstimate >= 0)
				{
					tu.facingTuEstimate = g_active.directedFireFacingStepsEstimate;
				}
				tu.facingTuSpentEstimate = CompanionTuVisibilityCore::estimateFacingTuSpent(
					g_active.tuAtAcceptance,
					unit != 0 ? unit->getTimeUnits() : -1,
					g_active.directedFireTuCost);
				const int remaining = unit != 0 ? unit->getTimeUnits() : -1;
				if (remaining >= 0 && g_active.directedFireTuCost >= 0 && remaining < g_active.directedFireTuCost)
				{
					tu.outcomeClass = "fire_insufficient_after_facing";
				}
				else
				{
					tu.outcomeClass = "multi_stage_action";
				}
				tu.rejectionPhase = "post_acceptance_execution";
				tu.observationNote =
					"Command passed preflight checkReservedTU for fire TU only; failure during facing or projectile init.";
				json = applyResultJsonExtensions(json, terminal, std::string(), &tu);
			}
			writeResultFile(resultPath, json);
			logTerminalOnce(g_active.commandId, terminal);
			g_active.inFlight = false;
			g_active.kind = ActiveCommand::KIND_NONE;
			clearRosterCasualtyDeferClock();
			return;
		}

		if (isHwpFireKind(g_active.kind))
		{
			BattleUnit *unit = findUnitById(battle, g_active.hwpFireParsed.actorUnitId);
			bool aiCommandPermitted =
				CompanionTacticalHwpAuthorityCore::evaluateHwpRemoteCommandAuthority(g_active.hwpFireAuthority).accepted;
			bool authorityObservationPending = false;
			bool authorityContextUnavailable = false;
			applyLatchedInFlightRevocation(game, unit, aiCommandPermitted, false,
				&aiCommandPermitted, &authorityObservationPending, &authorityContextUnavailable);
			CompanionCommandCore::SnapShotCompletionInput done = {};
			done.battleBusy = game->isBusy();
			done.actorAlive = unit != 0 && !unit->isOut();
			done.actorStillAiControlled = aiCommandPermitted;
			done.projectileLaunched = g_active.snapProjectileLaunched;
			done.actionResult = g_active.snapActionResult;

			const CompanionCommandCore::CommandLifecycleStatus terminal =
				CompanionCommandCore::evaluateSnapShotTerminalStatus(done);
			if (shouldDelayInFlightTerminalCompletion(game, battle, terminal))
			{
				return;
			}

			std::string publicReason;
			if (terminal == CompanionCommandCore::CMD_INTERRUPTED)
			{
				publicReason = "HWP weapon fire interrupted or incomplete.";
			}
			else if (terminal == CompanionCommandCore::CMD_FAILED)
			{
				publicReason = !done.actionResult.empty()
					? done.actionResult
					: "HWP weapon fire did not launch a projectile.";
			}

			const std::string resultSnapshotSha256 =
				snapshotSha256ForTerminalCommandResult(battle, terminal);
			BattleItem *weapon = g_active.hwpFireWeaponAtAcceptance;
			if (weapon == 0 && unit != 0)
			{
				weapon = CompanionHwpFireExecutionCore::findBattleItemOnActorById(
					unit, g_active.hwpFireParsed.weaponBattleItemId);
			}
			std::string json = buildHwpFireResultJson(
				g_active.hwpFireParsed,
				terminal,
				publicReason,
				g_active.startPos,
				unit,
				weapon,
				g_active.hwpFireAmmoAtAcceptance,
				g_active.tuAtAcceptance,
				g_active.snapProjectileLaunched,
				resultSnapshotSha256,
				g_active.inboxDigest);
			if (done.actionResult == "STR_NOT_ENOUGH_TIME_UNITS"
			    || g_active.snapActionResult == "STR_NOT_ENOUGH_TIME_UNITS")
			{
				CompanionTuVisibilityCore::TuAccountingFields tu;
				tu.timeUnitsAtAcceptance = g_active.tuAtAcceptance;
				tu.timeUnitsRemaining = unit != 0 ? unit->getTimeUnits() : -1;
				tu.actionTuCost = g_active.directedFireTuCost;
				tu.facingTuStepsEstimated = g_active.directedFireFacingStepsEstimate;
				if (g_active.directedFireFacingStepsEstimate >= 0)
				{
					tu.facingTuEstimate = g_active.directedFireFacingStepsEstimate;
				}
				tu.facingTuSpentEstimate = CompanionTuVisibilityCore::estimateFacingTuSpent(
					g_active.tuAtAcceptance,
					unit != 0 ? unit->getTimeUnits() : -1,
					g_active.directedFireTuCost);
				const int remaining = unit != 0 ? unit->getTimeUnits() : -1;
				if (remaining >= 0 && g_active.directedFireTuCost >= 0 && remaining < g_active.directedFireTuCost)
				{
					tu.outcomeClass = "fire_insufficient_after_facing";
				}
				else
				{
					tu.outcomeClass = "multi_stage_action";
				}
				tu.rejectionPhase = "post_acceptance_execution";
				tu.observationNote =
					"HWP fire passed preflight; failure during turret facing or projectile init.";
				json = applyResultJsonExtensions(json, terminal, std::string(), &tu);
			}
			writeResultFile(resultPath, json);
			logTerminalOnce(g_active.commandId, terminal);
			if (terminal == CompanionCommandCore::CMD_COMPLETED)
			{
				CompanionRelayPublicationFreshnessCore::noteTacticalBattleMutation();
			}
			g_active.inFlight = false;
			g_active.kind = ActiveCommand::KIND_NONE;
			clearRosterCasualtyDeferClock();
			return;
		}

		if (isMcDirectedFireKind(g_active.kind))
		{
			BattleUnit *unit = findUnitById(battle, g_active.snapParsed.actorUnitId);
			bool aiCommandPermitted =
				CompanionTacticalMcHostileAuthorityCore::evaluateMcRemoteCommandAuthority(
					g_active.mcFireAuthority).accepted;
			bool authorityObservationPending = false;
			bool authorityContextUnavailable = false;
			applyLatchedInFlightRevocation(game, unit, aiCommandPermitted, false,
				&aiCommandPermitted, &authorityObservationPending, &authorityContextUnavailable);
			CompanionCommandCore::SnapShotCompletionInput done = {};
			done.battleBusy = game->isBusy();
			done.actorAlive = unit != 0 && !unit->isOut();
			done.actorStillAiControlled = aiCommandPermitted;
			done.projectileLaunched = g_active.snapProjectileLaunched;
			done.actionResult = g_active.snapActionResult;

			const CompanionCommandCore::CommandLifecycleStatus terminal =
				CompanionCommandCore::evaluateSnapShotTerminalStatus(done);
			if (shouldDelayInFlightTerminalCompletion(game, battle, terminal))
			{
				return;
			}

			std::string publicReason;
			if (terminal == CompanionCommandCore::CMD_INTERRUPTED)
			{
				publicReason = "MC weapon fire interrupted or incomplete.";
			}
			else if (terminal == CompanionCommandCore::CMD_FAILED)
			{
				publicReason = !done.actionResult.empty()
					? done.actionResult
					: "MC weapon fire did not resolve.";
			}

			const std::string resultSnapshotSha256 =
				snapshotSha256ForTerminalCommandResult(battle, terminal);
			const Position finalPos = unit != 0 ? unit->getPosition() : g_active.startPos;
			std::string json = buildSnapShotResultJson(
				g_active.snapParsed,
				terminal,
				publicReason,
				g_active.startPos,
				finalPos,
				unit != 0 ? unit->getTimeUnits() : 0,
				unit != 0 && unit->isKneeled(),
				resultSnapshotSha256,
				g_active.inboxDigest);
			if (done.actionResult == "STR_NOT_ENOUGH_TIME_UNITS"
			    || g_active.snapActionResult == "STR_NOT_ENOUGH_TIME_UNITS")
			{
				CompanionTuVisibilityCore::TuAccountingFields tu;
				tu.timeUnitsAtAcceptance = g_active.tuAtAcceptance;
				tu.timeUnitsRemaining = unit != 0 ? unit->getTimeUnits() : -1;
				tu.actionTuCost = g_active.directedFireTuCost;
				tu.facingTuStepsEstimated = g_active.directedFireFacingStepsEstimate;
				if (g_active.directedFireFacingStepsEstimate >= 0)
				{
					tu.facingTuEstimate = g_active.directedFireFacingStepsEstimate;
				}
				tu.facingTuSpentEstimate = CompanionTuVisibilityCore::estimateFacingTuSpent(
					g_active.tuAtAcceptance,
					unit != 0 ? unit->getTimeUnits() : -1,
					g_active.directedFireTuCost);
				const int remaining = unit != 0 ? unit->getTimeUnits() : -1;
				if (remaining >= 0 && g_active.directedFireTuCost >= 0 && remaining < g_active.directedFireTuCost)
				{
					tu.outcomeClass = "fire_insufficient_after_facing";
				}
				else
				{
					tu.outcomeClass = "multi_stage_action";
				}
				tu.rejectionPhase = "post_acceptance_execution";
				tu.observationNote =
					"MC fire passed preflight checkReservedTU for fire TU only; failure during facing or projectile init.";
				json = applyResultJsonExtensions(json, terminal, std::string(), &tu);
			}
			writeResultFile(resultPath, json);
			logTerminalOnce(g_active.commandId, terminal);
			if (terminal == CompanionCommandCore::CMD_COMPLETED)
			{
				CompanionRelayPublicationFreshnessCore::noteTacticalBattleMutation();
			}
			g_active.inFlight = false;
			g_active.kind = ActiveCommand::KIND_NONE;
			clearRosterCasualtyDeferClock();
			return;
		}

		if (isHwpGuidedLaunchKind(g_active.kind))
		{
			BattleUnit *unit = findUnitById(battle, g_active.hwpGuidedLaunchParsed.actorUnitId);
			bool aiCommandPermitted =
				CompanionTacticalHwpAuthorityCore::evaluateHwpRemoteCommandAuthority(
					g_active.hwpGuidedLaunchAuthority).accepted;
			bool authorityObservationPending = false;
			bool authorityContextUnavailable = false;
			applyLatchedInFlightRevocation(game, unit, aiCommandPermitted, false,
				&aiCommandPermitted, &authorityObservationPending, &authorityContextUnavailable);
			CompanionCommandCore::SnapShotCompletionInput done = {};
			done.battleBusy = game->isBusy();
			done.actorAlive = unit != 0 && !unit->isOut();
			done.actorStillAiControlled = aiCommandPermitted;
			done.projectileLaunched = g_active.snapProjectileLaunched;
			done.actionResult = g_active.snapActionResult;

			const CompanionCommandCore::CommandLifecycleStatus terminal =
				CompanionCommandCore::evaluateGuidedLaunchTerminalStatus(done);
			if (shouldDelayInFlightTerminalCompletion(game, battle, terminal))
			{
				return;
			}

			std::string publicReason;
			if (terminal == CompanionCommandCore::CMD_INTERRUPTED)
			{
				publicReason = "HWP guided launch interrupted or incomplete.";
			}
			else if (terminal == CompanionCommandCore::CMD_FAILED)
			{
				publicReason = !done.actionResult.empty()
					? done.actionResult
					: "HWP guided launch did not resolve.";
			}

			const std::string resultSnapshotSha256 =
				snapshotSha256ForTerminalCommandResult(battle, terminal);
			BattleItem *weapon = g_active.hwpGuidedLaunchWeaponAtAcceptance;
			if (weapon == 0 && unit != 0)
			{
				weapon = CompanionHwpFireExecutionCore::findBattleItemOnActorById(
					unit, g_active.hwpGuidedLaunchParsed.weaponBattleItemId);
			}
			const std::string json = buildHwpGuidedLaunchResultJson(
				g_active.hwpGuidedLaunchParsed,
				terminal,
				publicReason,
				g_active.startPos,
				unit,
				weapon,
				g_active.hwpGuidedLaunchAmmoAtAcceptance,
				g_active.tuAtAcceptance,
				g_active.snapProjectileLaunched,
				resultSnapshotSha256,
				g_active.inboxDigest);
			writeResultFile(resultPath, json);
			logTerminalOnce(g_active.commandId, terminal);
			if (terminal == CompanionCommandCore::CMD_COMPLETED)
			{
				CompanionRelayPublicationFreshnessCore::noteTacticalBattleMutation();
			}
			g_active.inFlight = false;
			g_active.kind = ActiveCommand::KIND_NONE;
			clearRosterCasualtyDeferClock();
			return;
		}

		if (g_active.kind == ActiveCommand::KIND_HWP_MOVE)
		{
			BattleUnit *unit = findUnitById(battle, g_active.moveParsed.actorUnitId);
			const bool aiCommandPermitted =
				CompanionTacticalHwpAuthorityCore::evaluateHwpRemoteCommandAuthority(g_active.hwpMoveAuthority).accepted;
			if (unit != 0 && !aiCommandPermitted)
			{
				game->cancelCurrentAction();
			}
			CompanionTacticalHwpMoveExecutionCore::HwpMoveLifecycleObservation observation = {};
			observation.startPos = g_active.startPos;
			observation.requestedDest =
				Position(g_active.moveParsed.destX, g_active.moveParsed.destY, g_active.moveParsed.destZ);
			observation.walkActionResult = g_active.walkActionResult;
			CompanionCommandCore::WalkStopDiagnostics stopDiagnostics = {};
			const CompanionCommandCore::CommandLifecycleStatus terminal =
				CompanionTacticalHwpMoveExecutionCore::observeHwpMoveLifecycle(
					game, g_active.hwpMoveAuthority, observation, &stopDiagnostics);
			if (shouldDelayInFlightTerminalCompletion(game, battle, terminal))
			{
				return;
			}

			const Position finalPos = unit != 0 ? unit->getPosition() : g_active.startPos;
			const bool reached = unit != 0 && finalPos == observation.requestedDest;
			const bool noMovementProgress = finalPos == g_active.startPos;
			const std::string resultSnapshotSha256 =
				snapshotSha256ForTerminalCommandResult(battle, terminal);
			std::string publicReason = stopDiagnostics.publicReason;
			if (publicReason.empty()
			    && terminal == CompanionCommandCore::CMD_INTERRUPTED)
			{
				publicReason = "Movement interrupted or incomplete.";
			}
			const int engineFinalDirection = unit != 0 ? unit->getDirection() : -1;
			const std::string json = buildMoveResultJson(
				g_active.moveParsed,
				terminal,
				publicReason,
				g_active.startPos,
				finalPos,
				unit != 0 ? unit->getTimeUnits() : 0,
				unit != 0 && unit->isKneeled(),
				reached,
				resultSnapshotSha256,
				g_active.inboxDigest,
				stopDiagnostics.movementStopReason.empty() ? 0 : &stopDiagnostics,
				g_active.tuAtAcceptance,
				g_active.moveAcceptedWhileKneeled,
				noMovementProgress,
				engineFinalDirection);
			writeResultFile(resultPath, json);
			if (terminal == CompanionCommandCore::CMD_COMPLETED
			    || terminal == CompanionCommandCore::CMD_INTERRUPTED
			    || terminal == CompanionCommandCore::CMD_FAILED)
			{
				CompanionRelayPublicationFreshnessCore::noteTacticalBattleMutation();
			}
			logTerminalOnce(g_active.commandId, terminal);
			g_active.inFlight = false;
			g_active.kind = ActiveCommand::KIND_NONE;
			clearRosterCasualtyDeferClock();
			return;
		}

		if (g_active.kind == ActiveCommand::KIND_MC_MOVE)
		{
			BattleUnit *unit = findUnitById(battle, g_active.moveParsed.actorUnitId);
			const bool aiCommandPermitted =
				CompanionTacticalMcHostileAuthorityCore::evaluateMcRemoteCommandAuthority(
					g_active.mcMoveAuthority).accepted;
			if (unit != 0 && !aiCommandPermitted)
			{
				game->cancelCurrentAction();
			}
			CompanionTacticalMcHostileMoveExecutionCore::McMoveLifecycleObservation observation = {};
			observation.startPos = g_active.startPos;
			observation.requestedDest =
				Position(g_active.moveParsed.destX, g_active.moveParsed.destY, g_active.moveParsed.destZ);
			observation.walkActionResult = g_active.walkActionResult;
			CompanionCommandCore::WalkStopDiagnostics stopDiagnostics = {};
			const CompanionCommandCore::CommandLifecycleStatus terminal =
				CompanionTacticalMcHostileMoveExecutionCore::observeMcMoveLifecycle(
					game, g_active.mcMoveAuthority, observation, &stopDiagnostics);
			if (shouldDelayInFlightTerminalCompletion(game, battle, terminal))
			{
				return;
			}

			const Position finalPos = unit != 0 ? unit->getPosition() : g_active.startPos;
			const bool reached = unit != 0 && finalPos == observation.requestedDest;
			const bool noMovementProgress = finalPos == g_active.startPos;
			const std::string resultSnapshotSha256 =
				snapshotSha256ForTerminalCommandResult(battle, terminal);
			std::string publicReason = stopDiagnostics.publicReason;
			if (publicReason.empty()
			    && terminal == CompanionCommandCore::CMD_INTERRUPTED)
			{
				publicReason = "Movement interrupted or incomplete.";
			}
			const int engineFinalDirection = unit != 0 ? unit->getDirection() : -1;
			const std::string json = buildMoveResultJson(
				g_active.moveParsed,
				terminal,
				publicReason,
				g_active.startPos,
				finalPos,
				unit != 0 ? unit->getTimeUnits() : 0,
				unit != 0 && unit->isKneeled(),
				reached,
				resultSnapshotSha256,
				g_active.inboxDigest,
				stopDiagnostics.movementStopReason.empty() ? 0 : &stopDiagnostics,
				g_active.tuAtAcceptance,
				g_active.moveAcceptedWhileKneeled,
				noMovementProgress,
				engineFinalDirection);
			writeResultFile(resultPath, json);
			if (terminal == CompanionCommandCore::CMD_COMPLETED
			    || terminal == CompanionCommandCore::CMD_INTERRUPTED
			    || terminal == CompanionCommandCore::CMD_FAILED)
			{
				CompanionRelayPublicationFreshnessCore::noteTacticalBattleMutation();
			}
			logTerminalOnce(g_active.commandId, terminal);
			g_active.inFlight = false;
			g_active.kind = ActiveCommand::KIND_NONE;
			clearRosterCasualtyDeferClock();
			return;
		}

		if (g_active.kind == ActiveCommand::KIND_MOVE)
		{
			BattleUnit *unit = findUnitById(battle, g_active.moveParsed.actorUnitId);
			const InFlightAuthorityResolveResult auth = resolveInFlightAuthorityForUnit(
				campaign, battle, unit, controlPath, sessionId, controlJson, controlReadOk);
			if (shouldDeferInFlightTerminalForAuthority(auth, game->isBusy()))
			{
				return;
			}
			if (unit != 0 && !auth.aiCommandPermitted)
			{
				game->cancelCurrentAction();
			}
			bool aiCommandPermitted = false;
			bool authorityObservationPending = false;
			bool authorityContextUnavailable = false;
			applyInFlightAuthorityToCompletion(
				auth, game->isBusy(), &aiCommandPermitted, &authorityObservationPending, &authorityContextUnavailable);
			CompanionCommandCore::WalkCompletionInput done = {};
			done.requestedDest = Position(g_active.moveParsed.destX, g_active.moveParsed.destY, g_active.moveParsed.destZ);
			done.startPos = g_active.startPos;
			done.currentPos = unit != 0 ? unit->getPosition() : g_active.startPos;
			done.battleBusy = game->isBusy();
			done.actorAlive = unit != 0 && !unit->isOut();
			done.actorStillAiControlled = aiCommandPermitted;
			done.authorityObservationPending = authorityObservationPending;
			done.authorityContextUnavailable = authorityContextUnavailable;
			done.actionResult = g_active.walkActionResult;

			const CompanionCommandCore::CommandLifecycleStatus terminal =
				CompanionCommandCore::evaluateWalkTerminalStatus(done);
			if (shouldDelayInFlightTerminalCompletion(game, battle, terminal))
			{
				return;
			}

			const bool reached = unit != 0 && unit->getPosition() == done.requestedDest;
			const Position finalPos = unit != 0 ? unit->getPosition() : done.startPos;
			const bool noMovementProgress = finalPos == g_active.startPos;
			const std::string resultSnapshotSha256 =
				snapshotSha256ForTerminalCommandResult(battle, terminal);
			const CompanionCommandCore::WalkStopDiagnostics stopDiagnostics =
				CompanionCommandCore::resolveWalkStopDiagnostics(terminal, done);
			std::string publicReason = stopDiagnostics.publicReason;
			if (publicReason.empty()
			    && terminal == CompanionCommandCore::CMD_INTERRUPTED)
			{
				publicReason = "Movement interrupted or incomplete.";
			}
			const std::string json = buildMoveResultJson(
				g_active.moveParsed,
				terminal,
				publicReason,
				g_active.startPos,
				finalPos,
				unit != 0 ? unit->getTimeUnits() : 0,
				unit != 0 && unit->isKneeled(),
				reached,
				resultSnapshotSha256,
				g_active.inboxDigest,
				stopDiagnostics.movementStopReason.empty() ? 0 : &stopDiagnostics,
				g_active.tuAtAcceptance,
				g_active.moveAcceptedWhileKneeled,
				noMovementProgress);
			writeResultFile(resultPath, json);
			if (terminal == CompanionCommandCore::CMD_COMPLETED
			    || terminal == CompanionCommandCore::CMD_INTERRUPTED
			    || terminal == CompanionCommandCore::CMD_FAILED)
			{
				CompanionRelayPublicationFreshnessCore::noteTacticalBattleMutation();
			}
			logTerminalOnce(g_active.commandId, terminal);
			g_active.inFlight = false;
			g_active.kind = ActiveCommand::KIND_NONE;
			clearRosterCasualtyDeferClock();
			return;
		}
		return;
	}

	logExecutorEnvironmentOnce();

	if (!CompanionSoldierOwnershipCore::isExecutorEnabledFromEnvironment())
	{
		logInboxPresentWhileDisabledOnce(commandPath);
		return;
	}

	std::string commandJson;
	if (asyncPersistence && g_durable.claimActive && !g_durable.handed && !g_durable.terminalPending)
	{
		const auto input = readInputsAfterClaim(controlPath, sessionId);
		if (!input)
		{
			return;
		}
		controlReadOk = input->controlPresent;
		controlJson.swap(input->control);
		commandJson.swap(input->inbox);
	}
	else if (asyncPersistence)
	{
		if (!g_log.ready || g_log.append || g_log.appendUncertain || g_durable.terminalPending ||
			!pollInboxAsync(commandPath, sessionId, &commandJson))
		{
			return;
		}
	}
	else if (!shouldReadCommandInboxNow(commandPath) || !readTextFile(commandPath, &commandJson))
	{
		return;
	}
	g_lastInboxBytes = commandJson;
	++g_inboxObservationCountForTestHarness;

	std::string inboxCommandType;
	CompanionJsonLite::extractJsonStringField(commandJson, "command_type", &inboxCommandType);
	if (!inboxCommandType.empty() && inboxCommandType != "MOVE" && inboxCommandType != "KNEEL" &&
	    inboxCommandType != "STAND" &&
	    inboxCommandType != "SNAP_SHOT" && inboxCommandType != "AUTO_SHOT" && inboxCommandType != "AIMED_SHOT" &&
	    inboxCommandType != "PRIME" && inboxCommandType != "THROW" && inboxCommandType != "GUIDED_LAUNCH" &&
	    inboxCommandType != "RELOAD" &&
	    inboxCommandType != "UNLOAD" && inboxCommandType != "INVENTORY_MOVE" &&
	    inboxCommandType != "PICKUP" && inboxCommandType != "DROP" &&
	    inboxCommandType != "HEAL" && inboxCommandType != "STIMULANT" && inboxCommandType != "PAINKILLER" &&
	    inboxCommandType != "PSI_PANIC" && inboxCommandType != "PSI_MIND_CONTROL" &&
	    inboxCommandType != "MIND_PROBE_USE" &&
	    inboxCommandType != "MELEE_ATTACK" && inboxCommandType != "TURN_FACE" &&
	    inboxCommandType != "HWP_MOVE" && inboxCommandType != "HWP_TURN" && inboxCommandType != "HWP_FIRE" &&
	    inboxCommandType != "HWP_GUIDED_LAUNCH" &&
	    inboxCommandType != "MC_MOVE" && inboxCommandType != "MC_TURN_FACE" &&
	    inboxCommandType != "MC_KNEEL" && inboxCommandType != "MC_STAND" &&
	    inboxCommandType != "MC_PRIME" && inboxCommandType != "MC_THROW" &&
	    inboxCommandType != "MC_DROP" && inboxCommandType != "MC_PICKUP" &&
	    inboxCommandType != "MC_INVENTORY_MOVE" && inboxCommandType != "MC_RELOAD" &&
	    inboxCommandType != "MC_UNLOAD" &&
	    inboxCommandType != "MC_SNAP_SHOT" && inboxCommandType != "MC_AUTO_SHOT" &&
	    inboxCommandType != "MC_AIMED_SHOT")
	{
		std::string inboxDigest;
		CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
		CompanionCommandCore::MoveCommandParsed unsupported = {};
		unsupported.rejectCode = "UNSUPPORTED_COMMAND_TYPE";
		CompanionJsonLite::extractJsonStringField(commandJson, "command_id", &unsupported.commandId);
		unsupported.commandType = inboxCommandType;
		rejectCommand(resultPath, unsupported, "UNSUPPORTED_COMMAND_TYPE", "Unsupported command type.", inboxDigest);
		logRejectOnce(unsupported.commandId.empty() ? "unknown" : unsupported.commandId, "UNSUPPORTED_COMMAND_TYPE");
		return;
	}

	if (inboxCommandType == "PRIME")
	{
		CompanionCommandCore::PrimeCommandParsed primeParsed = {};
		if (!CompanionCommandCore::parsePrimeCommandJson(commandJson, &primeParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectPrimeCommand(resultPath, primeParsed, primeParsed.rejectCode, primeParsed.rejectCode, inboxDigest);
			logRejectOnce(primeParsed.commandId.empty() ? "unknown" : primeParsed.commandId, primeParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(primeParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = primeParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = primeParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = primeParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		BattleUnit *actor = findUnitById(battle, primeParsed.actorUnitId);
		const CompanionTacticalAuthorityCore::TacticalAuthorityDecision authority =
			tacticalAuthorityForActor(campaign, battle, actor, controlJson, sessionId);
		const bool liveActor = isCompanionMoveActor(actor, campaign);
		const std::set<int> &tacticalAiIds = battle->getCompanionTacticalAiSoldierIds();
		const CompanionTacticalAuthorityCore::TacticalAuthorityInput authorityInput =
			CompanionTacticalAuthorityCore::buildTacticalAuthorityInput(
				campaign != 0,
				tacticalAiIds,
				liveActor,
				primeParsed.actorUnitId,
				controlJson,
				sessionId,
				campaign != 0 ? campaign->getCompanionCampaignId() : std::string(),
				battle->getCompanionTacticalBattleId());

		CompanionCommandCore::PrimeValidationInput primeInput = {};
		fillPrimeValidationInput(
			&primeInput,
			game,
			battle,
			battleInitialized,
			sessionId,
			primeParsed,
			primeParsed.actorUnitId,
			liveActor,
			actor != 0 && !actor->isOut(),
			authority.aiCommandPermitted,
			CompanionTacticalAuthorityCore::isStaleRelayAiAfterCampaignHumanAssignment(
				authorityInput, controlJson, sessionId),
			actor);

		const CompanionCommandCore::MoveValidationResult primeVerdict =
			CompanionCommandCore::validatePrimeCommand(primeInput);
		if (!primeVerdict.accepted)
		{
			rejectPrimeCommand(resultPath, primeParsed, primeVerdict.rejectCode, primeVerdict.publicReason, inboxDigest);
			appendJournalEntry(journalPath, primeParsed.commandId);
			logRejectOnce(primeParsed.commandId, primeVerdict.rejectCode);
			maybeLogNotAiControlledReject(
				primeVerdict.rejectCode,
				primeParsed.commandId,
				primeParsed.actorUnitId,
				campaign,
				battle,
				controlJson,
				controlReadOk,
				sessionId);
			return;
		}

		logCommandDiagnostic("accepted command_id=" + primeParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(primeParsed.actorUnitId));

		BattleItem *weapon = actor != 0 ? actor->getItem(primeParsed.activeHand) : 0;
		if (actor != 0 && actor->getActiveHand() != primeParsed.activeHand)
		{
			actor->setActiveHand(primeParsed.activeHand);
		}
		std::string rejectReason;
		if (!game->tryExecuteCompanionPrime(actor, weapon, primeParsed.fuseTimer, &rejectReason))
		{
			rejectPrimeCommand(resultPath, primeParsed, "PRIME_START_FAILED", rejectReason, inboxDigest);
			appendJournalEntry(journalPath, primeParsed.commandId);
			logRejectOnce(primeParsed.commandId, "PRIME_START_FAILED");
			return;
		}

		const std::string resultSnapshotSha256 =
			snapshotSha256ForTerminalCommandResult(battle, CompanionCommandCore::CMD_COMPLETED);
		writeResultFile(resultPath, buildPrimeResultJson(primeParsed, CompanionCommandCore::CMD_COMPLETED, std::string(),
			actor != 0 ? actor->getPosition() : Position(0, 0, 0),
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(),
			resultSnapshotSha256, inboxDigest));
		logTerminalOnce(primeParsed.commandId, CompanionCommandCore::CMD_COMPLETED);
		appendJournalEntry(journalPath, primeParsed.commandId);
		return;
	}

	if (inboxCommandType == "RELOAD")
	{
		CompanionCommandCore::ReloadCommandParsed reloadParsed = {};
		if (!CompanionCommandCore::parseReloadCommandJson(commandJson, &reloadParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectReloadCommand(resultPath, reloadParsed, reloadParsed.rejectCode, reloadParsed.rejectCode, inboxDigest);
			logRejectOnce(reloadParsed.commandId.empty() ? "unknown" : reloadParsed.commandId, reloadParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(reloadParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = reloadParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = reloadParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = reloadParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		BattleUnit *actor = findUnitById(battle, reloadParsed.actorUnitId);
		const CompanionTacticalAuthorityCore::TacticalAuthorityDecision authority =
			tacticalAuthorityForActor(campaign, battle, actor, controlJson, sessionId);
		const bool liveActor = isCompanionMoveActor(actor, campaign);
		const std::set<int> &tacticalAiIds = battle->getCompanionTacticalAiSoldierIds();
		const CompanionTacticalAuthorityCore::TacticalAuthorityInput authorityInput =
			CompanionTacticalAuthorityCore::buildTacticalAuthorityInput(
				campaign != 0,
				tacticalAiIds,
				liveActor,
				reloadParsed.actorUnitId,
				controlJson,
				sessionId,
				campaign != 0 ? campaign->getCompanionCampaignId() : std::string(),
				battle->getCompanionTacticalBattleId());

		CompanionCommandCore::ReloadValidationInput reloadInput = {};
		fillReloadValidationInput(
			&reloadInput,
			game,
			battle,
			campaign,
			battleInitialized,
			sessionId,
			reloadParsed,
			reloadParsed.actorUnitId,
			liveActor,
			actor != 0 && !actor->isOut(),
			authority.aiCommandPermitted,
			CompanionTacticalAuthorityCore::isStaleRelayAiAfterCampaignHumanAssignment(
				authorityInput, controlJson, sessionId),
			actor);

		const CompanionCommandCore::MoveValidationResult reloadVerdict =
			CompanionCommandCore::validateReloadCommand(reloadInput);
		if (!reloadVerdict.accepted)
		{
			rejectReloadCommand(resultPath, reloadParsed, reloadVerdict.rejectCode, reloadVerdict.publicReason, inboxDigest);
			appendJournalEntry(journalPath, reloadParsed.commandId);
			logRejectOnce(reloadParsed.commandId, reloadVerdict.rejectCode);
			maybeLogNotAiControlledReject(
				reloadVerdict.rejectCode,
				reloadParsed.commandId,
				reloadParsed.actorUnitId,
				campaign,
				battle,
				controlJson,
				controlReadOk,
				sessionId);
			return;
		}

		logCommandDiagnostic("accepted command_id=" + reloadParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(reloadParsed.actorUnitId));

		BattleItem *weapon = findBattleItemByIdOnUnit(actor, reloadParsed.weaponBattleItemId);
		BattleItem *ammo = findBattleItemByIdOnUnit(actor, reloadParsed.ammoBattleItemId);
		const Position pos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		std::string rejectReason;
		if (!game->tryExecuteCompanionReload(actor, weapon, ammo, &rejectReason))
		{
			rejectReloadCommand(resultPath, reloadParsed, "RELOAD_START_FAILED", rejectReason, inboxDigest);
			appendJournalEntry(journalPath, reloadParsed.commandId);
			logRejectOnce(reloadParsed.commandId, "RELOAD_START_FAILED");
			return;
		}

		const std::string resultSnapshotSha256 =
			snapshotSha256ForTerminalCommandResult(battle, CompanionCommandCore::CMD_COMPLETED);
		writeResultFile(resultPath, buildReloadResultJson(reloadParsed, CompanionCommandCore::CMD_COMPLETED, std::string(),
			pos,
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(),
			resultSnapshotSha256, inboxDigest, 15));
		logTerminalOnce(reloadParsed.commandId, CompanionCommandCore::CMD_COMPLETED);
		appendJournalEntry(journalPath, reloadParsed.commandId);
		return;
	}

	if (inboxCommandType == "UNLOAD")
	{
		CompanionCommandCore::UnloadCommandParsed unloadParsed = {};
		if (!CompanionCommandCore::parseUnloadCommandJson(commandJson, &unloadParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectUnloadCommand(resultPath, unloadParsed, unloadParsed.rejectCode, unloadParsed.rejectCode, inboxDigest);
			logRejectOnce(unloadParsed.commandId.empty() ? "unknown" : unloadParsed.commandId, unloadParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(unloadParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = unloadParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = unloadParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = unloadParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		BattleUnit *actor = findUnitById(battle, unloadParsed.actorUnitId);
		const CompanionTacticalAuthorityCore::TacticalAuthorityDecision authority =
			tacticalAuthorityForActor(campaign, battle, actor, controlJson, sessionId);
		const bool liveActor = isCompanionMoveActor(actor, campaign);
		const std::set<int> &tacticalAiIds = battle->getCompanionTacticalAiSoldierIds();
		const CompanionTacticalAuthorityCore::TacticalAuthorityInput authorityInput =
			CompanionTacticalAuthorityCore::buildTacticalAuthorityInput(
				campaign != 0,
				tacticalAiIds,
				liveActor,
				unloadParsed.actorUnitId,
				controlJson,
				sessionId,
				campaign != 0 ? campaign->getCompanionCampaignId() : std::string(),
				battle->getCompanionTacticalBattleId());

		CompanionCommandCore::UnloadValidationInput unloadInput = {};
		fillUnloadValidationInput(
			&unloadInput,
			game,
			battle,
			campaign,
			battleInitialized,
			sessionId,
			unloadParsed,
			unloadParsed.actorUnitId,
			liveActor,
			actor != 0 && !actor->isOut(),
			authority.aiCommandPermitted,
			CompanionTacticalAuthorityCore::isStaleRelayAiAfterCampaignHumanAssignment(
				authorityInput, controlJson, sessionId),
			actor);

		const CompanionCommandCore::MoveValidationResult unloadVerdict =
			CompanionCommandCore::validateUnloadCommand(unloadInput);
		if (!unloadVerdict.accepted)
		{
			rejectUnloadCommand(resultPath, unloadParsed, unloadVerdict.rejectCode, unloadVerdict.publicReason, inboxDigest);
			appendJournalEntry(journalPath, unloadParsed.commandId);
			logRejectOnce(unloadParsed.commandId, unloadVerdict.rejectCode);
			maybeLogNotAiControlledReject(
				unloadVerdict.rejectCode,
				unloadParsed.commandId,
				unloadParsed.actorUnitId,
				campaign,
				battle,
				controlJson,
				controlReadOk,
				sessionId);
			return;
		}

		logCommandDiagnostic("accepted command_id=" + unloadParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(unloadParsed.actorUnitId));

		BattleItem *weapon = findBattleItemByIdOnUnit(actor, unloadParsed.weaponBattleItemId);
		const Position pos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		std::string rejectReason;
		if (!game->tryExecuteCompanionUnload(actor, weapon, unloadParsed.loadedAmmoBattleItemId, &rejectReason))
		{
			rejectUnloadCommand(resultPath, unloadParsed, "UNLOAD_START_FAILED", rejectReason, inboxDigest);
			appendJournalEntry(journalPath, unloadParsed.commandId);
			logRejectOnce(unloadParsed.commandId, "UNLOAD_START_FAILED");
			return;
		}

		const std::string resultSnapshotSha256 =
			snapshotSha256ForTerminalCommandResult(battle, CompanionCommandCore::CMD_COMPLETED);
		writeResultFile(resultPath, buildUnloadResultJson(unloadParsed, CompanionCommandCore::CMD_COMPLETED, std::string(),
			pos,
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(),
			resultSnapshotSha256, inboxDigest, 8));
		logTerminalOnce(unloadParsed.commandId, CompanionCommandCore::CMD_COMPLETED);
		appendJournalEntry(journalPath, unloadParsed.commandId);
		return;
	}

	if (inboxCommandType == "INVENTORY_MOVE")
	{
		CompanionCommandCore::InventoryMoveCommandParsed invParsed = {};
		if (!CompanionCommandCore::parseInventoryMoveCommandJson(commandJson, &invParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectInventoryMoveCommand(resultPath, invParsed, invParsed.rejectCode, invParsed.rejectCode, inboxDigest);
			logRejectOnce(invParsed.commandId.empty() ? "unknown" : invParsed.commandId, invParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(invParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = invParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = invParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = invParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		BattleUnit *actor = findUnitById(battle, invParsed.actorUnitId);
		const CompanionTacticalAuthorityCore::TacticalAuthorityDecision authority =
			tacticalAuthorityForActor(campaign, battle, actor, controlJson, sessionId);
		const bool liveActor = isCompanionMoveActor(actor, campaign);
		const std::set<int> &tacticalAiIds = battle->getCompanionTacticalAiSoldierIds();
		const CompanionTacticalAuthorityCore::TacticalAuthorityInput authorityInput =
			CompanionTacticalAuthorityCore::buildTacticalAuthorityInput(
				campaign != 0,
				tacticalAiIds,
				liveActor,
				invParsed.actorUnitId,
				controlJson,
				sessionId,
				campaign != 0 ? campaign->getCompanionCampaignId() : std::string(),
				battle->getCompanionTacticalBattleId());

		CompanionCommandCore::InventoryMoveValidationInput invInput = {};
		fillInventoryMoveValidationInput(
			&invInput,
			game,
			battle,
			campaign,
			battleInitialized,
			sessionId,
			invParsed,
			invParsed.actorUnitId,
			liveActor,
			actor != 0 && !actor->isOut(),
			authority.aiCommandPermitted,
			CompanionTacticalAuthorityCore::isStaleRelayAiAfterCampaignHumanAssignment(
				authorityInput, controlJson, sessionId),
			actor);

		const CompanionCommandCore::MoveValidationResult invVerdict =
			CompanionCommandCore::validateInventoryMoveCommand(invInput);
		if (!invVerdict.accepted)
		{
			rejectInventoryMoveCommand(resultPath, invParsed, invVerdict.rejectCode, invVerdict.publicReason, inboxDigest);
			appendJournalEntry(journalPath, invParsed.commandId);
			logRejectOnce(invParsed.commandId, invVerdict.rejectCode);
			maybeLogNotAiControlledReject(
				invVerdict.rejectCode,
				invParsed.commandId,
				invParsed.actorUnitId,
				campaign,
				battle,
				controlJson,
				controlReadOk,
				sessionId);
			return;
		}

		logCommandDiagnostic("accepted command_id=" + invParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(invParsed.actorUnitId));

		BattleItem *item = findBattleItemByIdOnUnit(actor, invParsed.itemBattleItemId);
		RuleInventory *destRule = game->getMod()->getInventory(invParsed.destinationSlot, false);
		const Position pos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);

		const int tuBefore = actor != 0 ? actor->getTimeUnits() : 0;
		std::string rejectReason;
		if (!game->tryExecuteCompanionInventoryMove(actor, item, destRule, invParsed.destinationX, invParsed.destinationY, &rejectReason))
		{
			rejectInventoryMoveCommand(resultPath, invParsed, "INVENTORY_MOVE_START_FAILED", rejectReason, inboxDigest);
			appendJournalEntry(journalPath, invParsed.commandId);
			logRejectOnce(invParsed.commandId, "INVENTORY_MOVE_START_FAILED");
			return;
		}

		const int tuAfter = actor != 0 ? actor->getTimeUnits() : 0;
		const int tuSpent = tuBefore - tuAfter;
		if (tuSpent < 0)
		{
			rejectInventoryMoveCommand(resultPath, invParsed, "INVENTORY_MOVE_START_FAILED",
				"Inconsistent TU accounting after inventory move.", inboxDigest);
			appendJournalEntry(journalPath, invParsed.commandId);
			logRejectOnce(invParsed.commandId, "INVENTORY_MOVE_START_FAILED");
			return;
		}

		const std::string resultSnapshotSha256 =
			snapshotSha256ForTerminalCommandResult(battle, CompanionCommandCore::CMD_COMPLETED);
		writeResultFile(resultPath, buildInventoryMoveResultJson(invParsed, CompanionCommandCore::CMD_COMPLETED, std::string(),
			pos,
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(),
			resultSnapshotSha256, inboxDigest, tuSpent));
		logTerminalOnce(invParsed.commandId, CompanionCommandCore::CMD_COMPLETED);
		appendJournalEntry(journalPath, invParsed.commandId);
		return;
	}

	if (inboxCommandType == "PICKUP")
	{
		CompanionCommandCore::PickupCommandParsed pickupParsed = {};
		if (!CompanionCommandCore::parsePickupCommandJson(commandJson, &pickupParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectPickupCommand(resultPath, pickupParsed, pickupParsed.rejectCode, pickupParsed.rejectCode, inboxDigest);
			logRejectOnce(pickupParsed.commandId.empty() ? "unknown" : pickupParsed.commandId, pickupParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(pickupParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = pickupParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = pickupParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = pickupParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		BattleUnit *actor = findUnitById(battle, pickupParsed.actorUnitId);
		const CompanionTacticalAuthorityCore::TacticalAuthorityDecision authority =
			tacticalAuthorityForActor(campaign, battle, actor, controlJson, sessionId);
		const bool liveActor = isCompanionMoveActor(actor, campaign);
		const std::set<int> &tacticalAiIds = battle->getCompanionTacticalAiSoldierIds();
		const CompanionTacticalAuthorityCore::TacticalAuthorityInput authorityInput =
			CompanionTacticalAuthorityCore::buildTacticalAuthorityInput(
				campaign != 0,
				tacticalAiIds,
				liveActor,
				pickupParsed.actorUnitId,
				controlJson,
				sessionId,
				campaign != 0 ? campaign->getCompanionCampaignId() : std::string(),
				battle->getCompanionTacticalBattleId());

		CompanionCommandCore::PickupValidationInput pickupInput = {};
		fillPickupValidationInput(
			&pickupInput,
			game,
			battle,
			campaign,
			battleInitialized,
			sessionId,
			pickupParsed,
			pickupParsed.actorUnitId,
			liveActor,
			actor != 0 && !actor->isOut(),
			authority.aiCommandPermitted,
			CompanionTacticalAuthorityCore::isStaleRelayAiAfterCampaignHumanAssignment(
				authorityInput, controlJson, sessionId),
			actor);

		const CompanionCommandCore::MoveValidationResult pickupVerdict =
			CompanionCommandCore::validatePickupCommand(pickupInput);
		if (!pickupVerdict.accepted)
		{
			rejectPickupCommand(resultPath, pickupParsed, pickupVerdict.rejectCode, pickupVerdict.publicReason, inboxDigest);
			appendJournalEntry(journalPath, pickupParsed.commandId);
			logRejectOnce(pickupParsed.commandId, pickupVerdict.rejectCode);
			maybeLogNotAiControlledReject(
				pickupVerdict.rejectCode,
				pickupParsed.commandId,
				pickupParsed.actorUnitId,
				campaign,
				battle,
				controlJson,
				controlReadOk,
				sessionId);
			return;
		}

		logCommandDiagnostic("accepted command_id=" + pickupParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(pickupParsed.actorUnitId));

		BattleItem *groundItem = findGroundItemFromActorExport(actor, pickupParsed.itemBattleItemId);
		RuleInventory *destRule = game->getMod()->getInventory(pickupParsed.destinationSlot, false);
		const Position groundPos(pickupParsed.groundX, pickupParsed.groundY, pickupParsed.groundZ);
		const Position pos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);

		const int tuBefore = actor != 0 ? actor->getTimeUnits() : 0;
		std::string rejectReason;
		if (!game->tryExecuteCompanionPickup(
			actor,
			groundItem,
			groundPos,
			destRule,
			pickupParsed.destinationX,
			pickupParsed.destinationY,
			&rejectReason))
		{
			rejectPickupCommand(resultPath, pickupParsed, "PICKUP_START_FAILED", rejectReason, inboxDigest);
			appendJournalEntry(journalPath, pickupParsed.commandId);
			logRejectOnce(pickupParsed.commandId, "PICKUP_START_FAILED");
			return;
		}

		const int tuAfter = actor != 0 ? actor->getTimeUnits() : 0;
		const int tuSpent = tuBefore - tuAfter;
		if (tuSpent < 0)
		{
			rejectPickupCommand(resultPath, pickupParsed, "PICKUP_START_FAILED",
				"Inconsistent TU accounting after pickup.", inboxDigest);
			appendJournalEntry(journalPath, pickupParsed.commandId);
			logRejectOnce(pickupParsed.commandId, "PICKUP_START_FAILED");
			return;
		}

		const std::string resultSnapshotSha256 =
			snapshotSha256ForTerminalCommandResult(battle, CompanionCommandCore::CMD_COMPLETED);
		writeResultFile(resultPath, buildPickupResultJson(pickupParsed, CompanionCommandCore::CMD_COMPLETED, std::string(),
			pos,
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(),
			resultSnapshotSha256, inboxDigest, tuSpent));
		logTerminalOnce(pickupParsed.commandId, CompanionCommandCore::CMD_COMPLETED);
		appendJournalEntry(journalPath, pickupParsed.commandId);
		return;
	}

	if (inboxCommandType == "DROP")
	{
		CompanionCommandCore::DropCommandParsed dropParsed = {};
		if (!CompanionCommandCore::parseDropCommandJson(commandJson, &dropParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectDropCommand(resultPath, dropParsed, dropParsed.rejectCode, dropParsed.rejectCode, inboxDigest);
			logRejectOnce(dropParsed.commandId.empty() ? "unknown" : dropParsed.commandId, dropParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(dropParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = dropParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = dropParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = dropParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		BattleUnit *actor = findUnitById(battle, dropParsed.actorUnitId);
		const CompanionTacticalAuthorityCore::TacticalAuthorityDecision authority =
			tacticalAuthorityForActor(campaign, battle, actor, controlJson, sessionId);
		const bool liveActor = isCompanionMoveActor(actor, campaign);
		const std::set<int> &tacticalAiIds = battle->getCompanionTacticalAiSoldierIds();
		const CompanionTacticalAuthorityCore::TacticalAuthorityInput authorityInput =
			CompanionTacticalAuthorityCore::buildTacticalAuthorityInput(
				campaign != 0,
				tacticalAiIds,
				liveActor,
				dropParsed.actorUnitId,
				controlJson,
				sessionId,
				campaign != 0 ? campaign->getCompanionCampaignId() : std::string(),
				battle->getCompanionTacticalBattleId());

		CompanionCommandCore::DropValidationInput dropInput = {};
		fillDropValidationInput(
			&dropInput,
			game,
			battle,
			campaign,
			battleInitialized,
			sessionId,
			dropParsed,
			dropParsed.actorUnitId,
			liveActor,
			actor != 0 && !actor->isOut(),
			authority.aiCommandPermitted,
			CompanionTacticalAuthorityCore::isStaleRelayAiAfterCampaignHumanAssignment(
				authorityInput, controlJson, sessionId),
			actor);

		const CompanionCommandCore::MoveValidationResult dropVerdict =
			CompanionCommandCore::validateDropCommand(dropInput);
		if (!dropVerdict.accepted)
		{
			rejectDropCommand(resultPath, dropParsed, dropVerdict.rejectCode, dropVerdict.publicReason, inboxDigest);
			appendJournalEntry(journalPath, dropParsed.commandId);
			logRejectOnce(dropParsed.commandId, dropVerdict.rejectCode);
			maybeLogNotAiControlledReject(
				dropVerdict.rejectCode,
				dropParsed.commandId,
				dropParsed.actorUnitId,
				campaign,
				battle,
				controlJson,
				controlReadOk,
				sessionId);
			return;
		}

		logCommandDiagnostic("accepted command_id=" + dropParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(dropParsed.actorUnitId));

		BattleItem *item = findBattleItemByIdOnUnit(actor, dropParsed.itemBattleItemId);
		const Position pos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);

		const int tuBefore = actor != 0 ? actor->getTimeUnits() : 0;
		std::string rejectReason;
		if (!game->tryExecuteCompanionDrop(actor, item, &rejectReason))
		{
			rejectDropCommand(resultPath, dropParsed, "DROP_START_FAILED", rejectReason, inboxDigest);
			appendJournalEntry(journalPath, dropParsed.commandId);
			logRejectOnce(dropParsed.commandId, "DROP_START_FAILED");
			return;
		}

		const int tuAfter = actor != 0 ? actor->getTimeUnits() : 0;
		const int tuSpent = tuBefore - tuAfter;
		if (tuSpent < 0)
		{
			rejectDropCommand(resultPath, dropParsed, "DROP_START_FAILED",
				"Inconsistent TU accounting after drop.", inboxDigest);
			appendJournalEntry(journalPath, dropParsed.commandId);
			logRejectOnce(dropParsed.commandId, "DROP_START_FAILED");
			return;
		}

		CompanionDropGroundPlacementCore::GroundPlacementEvidence dropPlacement = {};
		CompanionDropGroundPlacementCore::captureAfterSuccessfulDrop(
			item, actor, dropParsed.itemBattleItemId, &dropPlacement);
		const std::string resultSnapshotSha256 =
			snapshotSha256ForTerminalCommandResult(battle, CompanionCommandCore::CMD_COMPLETED);
		writeResultFile(resultPath, buildDropResultJson(dropParsed, CompanionCommandCore::CMD_COMPLETED, std::string(),
			pos,
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(),
			resultSnapshotSha256, inboxDigest, tuSpent,
			dropPlacement.present ? &dropPlacement : 0));
		logTerminalOnce(dropParsed.commandId, CompanionCommandCore::CMD_COMPLETED);
		appendJournalEntry(journalPath, dropParsed.commandId);
		return;
	}

	if (inboxCommandType == "PSI_PANIC")
	{
		CompanionCommandCore::PsiPanicCommandParsed psiParsed = {};
		if (!CompanionCommandCore::parsePsiPanicCommandJson(commandJson, &psiParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectPsiPanicCommand(resultPath, psiParsed, psiParsed.rejectCode, psiParsed.rejectCode, inboxDigest);
			logRejectOnce(psiParsed.commandId.empty() ? "unknown" : psiParsed.commandId, psiParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(psiParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = psiParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = psiParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = psiParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		BattleUnit *actor = findUnitById(battle, psiParsed.actorUnitId);
		const CompanionTacticalAuthorityCore::TacticalAuthorityDecision authority =
			tacticalAuthorityForActor(campaign, battle, actor, controlJson, sessionId);
		const bool liveActor = isCompanionMoveActor(actor, campaign);
		const std::set<int> &tacticalAiIds = battle->getCompanionTacticalAiSoldierIds();
		const CompanionTacticalAuthorityCore::TacticalAuthorityInput authorityInput =
			CompanionTacticalAuthorityCore::buildTacticalAuthorityInput(
				campaign != 0,
				tacticalAiIds,
				liveActor,
				psiParsed.actorUnitId,
				controlJson,
				sessionId,
				campaign != 0 ? campaign->getCompanionCampaignId() : std::string(),
				battle->getCompanionTacticalBattleId());

		CompanionCommandCore::PsiPanicValidationInput psiInput = {};
		fillPsiPanicValidationInput(
			&psiInput,
			game,
			battle,
			campaign,
			battleInitialized,
			sessionId,
			psiParsed,
			psiParsed.actorUnitId,
			liveActor,
			actor != 0 && !actor->isOut(),
			authority.aiCommandPermitted,
			CompanionTacticalAuthorityCore::isStaleRelayAiAfterCampaignHumanAssignment(
				authorityInput, controlJson, sessionId),
			actor);

		const CompanionCommandCore::MoveValidationResult psiVerdict =
			CompanionCommandCore::validatePsiPanicCommand(psiInput);
		if (!psiVerdict.accepted)
		{
			rejectPsiPanicCommand(resultPath, psiParsed, psiVerdict.rejectCode, psiVerdict.publicReason, inboxDigest);
			appendJournalEntry(journalPath, psiParsed.commandId);
			logRejectOnce(psiParsed.commandId, psiVerdict.rejectCode);
			maybeLogNotAiControlledReject(
				psiVerdict.rejectCode,
				psiParsed.commandId,
				psiParsed.actorUnitId,
				campaign,
				battle,
				controlJson,
				controlReadOk,
				sessionId);
			return;
		}

		logCommandDiagnostic("accepted command_id=" + psiParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(psiParsed.actorUnitId));
		BattleItem *psiAmp = findBattleItemByIdOnUnit(actor, psiParsed.psiAmpBattleItemId);
		const Position pos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		if (actor != 0 && actor->getActiveHand() != psiParsed.activeHand)
		{
			actor->setActiveHand(psiParsed.activeHand);
		}

		const int tuBefore = actor != 0 ? actor->getTimeUnits() : 0;
		std::string rejectReason;
		int tuSpent = 0;
		const bool executed = game->tryExecuteCompanionPsiPanic(
			actor, psiAmp, psiParsed.activeHand, psiParsed.targetUnitId, &rejectReason, &tuSpent, 0);

		if (!executed)
		{
			rejectPsiPanicCommand(resultPath, psiParsed, "PSI_PANIC_APPLICATION_FAILED", rejectReason, inboxDigest);
			appendJournalEntry(journalPath, psiParsed.commandId);
			logRejectOnce(psiParsed.commandId, "PSI_PANIC_APPLICATION_FAILED");
			return;
		}

		const int tuAfter = actor != 0 ? actor->getTimeUnits() : 0;
		if (tuSpent < 0)
		{
			tuSpent = tuBefore - tuAfter;
		}
		if (tuSpent < 0)
		{
			rejectPsiPanicCommand(resultPath, psiParsed, "PSI_PANIC_APPLICATION_FAILED",
				"Inconsistent TU accounting after panic attack.", inboxDigest);
			appendJournalEntry(journalPath, psiParsed.commandId);
			logRejectOnce(psiParsed.commandId, "PSI_PANIC_APPLICATION_FAILED");
			return;
		}

		const std::string resultSnapshotSha256 =
			snapshotSha256ForTerminalCommandResult(battle, CompanionCommandCore::CMD_COMPLETED);
		writeResultFile(resultPath, buildPsiPanicResultJson(psiParsed, CompanionCommandCore::CMD_COMPLETED, std::string(),
			pos,
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(),
			resultSnapshotSha256, inboxDigest, tuSpent));
		logTerminalOnce(psiParsed.commandId, CompanionCommandCore::CMD_COMPLETED);
		CompanionRelayPublicationFreshnessCore::noteTacticalBattleMutation();
		appendJournalEntry(journalPath, psiParsed.commandId);
		return;
	}

	if (inboxCommandType == "PSI_MIND_CONTROL")
	{
		CompanionCommandCore::PsiMindControlCommandParsed psiParsed = {};
		if (!CompanionCommandCore::parsePsiMindControlCommandJson(commandJson, &psiParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectPsiMindControlCommand(resultPath, psiParsed, psiParsed.rejectCode, psiParsed.rejectCode, inboxDigest);
			logRejectOnce(psiParsed.commandId.empty() ? "unknown" : psiParsed.commandId, psiParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(psiParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = psiParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = psiParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = psiParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		BattleUnit *actor = findUnitById(battle, psiParsed.actorUnitId);
		const CompanionTacticalAuthorityCore::TacticalAuthorityDecision authority =
			tacticalAuthorityForActor(campaign, battle, actor, controlJson, sessionId);
		const bool liveActor = isCompanionMoveActor(actor, campaign);
		const std::set<int> &tacticalAiIds = battle->getCompanionTacticalAiSoldierIds();
		const CompanionTacticalAuthorityCore::TacticalAuthorityInput authorityInput =
			CompanionTacticalAuthorityCore::buildTacticalAuthorityInput(
				campaign != 0,
				tacticalAiIds,
				liveActor,
				psiParsed.actorUnitId,
				controlJson,
				sessionId,
				campaign != 0 ? campaign->getCompanionCampaignId() : std::string(),
				battle->getCompanionTacticalBattleId());

		CompanionCommandCore::PsiMindControlValidationInput psiInput = {};
		fillPsiMindControlValidationInput(
			&psiInput,
			game,
			battle,
			campaign,
			battleInitialized,
			sessionId,
			psiParsed,
			psiParsed.actorUnitId,
			liveActor,
			actor != 0 && !actor->isOut(),
			authority.aiCommandPermitted,
			CompanionTacticalAuthorityCore::isStaleRelayAiAfterCampaignHumanAssignment(
				authorityInput, controlJson, sessionId),
			actor);

		const CompanionCommandCore::MoveValidationResult psiVerdict =
			CompanionCommandCore::validatePsiMindControlCommand(psiInput);
		if (!psiVerdict.accepted)
		{
			rejectPsiMindControlCommand(resultPath, psiParsed, psiVerdict.rejectCode, psiVerdict.publicReason, inboxDigest);
			appendJournalEntry(journalPath, psiParsed.commandId);
			logRejectOnce(psiParsed.commandId, psiVerdict.rejectCode);
			maybeLogNotAiControlledReject(
				psiVerdict.rejectCode,
				psiParsed.commandId,
				psiParsed.actorUnitId,
				campaign,
				battle,
				controlJson,
				controlReadOk,
				sessionId);
			return;
		}

		logCommandDiagnostic("accepted command_id=" + psiParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(psiParsed.actorUnitId));
		BattleItem *psiAmp = findBattleItemByIdOnUnit(actor, psiParsed.psiAmpBattleItemId);
		const Position pos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		if (actor != 0 && actor->getActiveHand() != psiParsed.activeHand)
		{
			actor->setActiveHand(psiParsed.activeHand);
		}

		const int tuBefore = actor != 0 ? actor->getTimeUnits() : 0;
		std::string rejectReason;
		int tuSpent = 0;
		const bool executed = game->tryExecuteCompanionPsiMindControl(
			actor, psiAmp, psiParsed.activeHand, psiParsed.targetUnitId, &rejectReason, &tuSpent, 0);

		if (!executed)
		{
			rejectPsiMindControlCommand(resultPath, psiParsed, "PSI_MIND_CONTROL_APPLICATION_FAILED", rejectReason, inboxDigest);
			appendJournalEntry(journalPath, psiParsed.commandId);
			logRejectOnce(psiParsed.commandId, "PSI_MIND_CONTROL_APPLICATION_FAILED");
			return;
		}

		const int tuAfter = actor != 0 ? actor->getTimeUnits() : 0;
		if (tuSpent < 0)
		{
			tuSpent = tuBefore - tuAfter;
		}
		if (tuSpent < 0)
		{
			rejectPsiMindControlCommand(resultPath, psiParsed, "PSI_MIND_CONTROL_APPLICATION_FAILED",
				"Inconsistent TU accounting after mind control attack.", inboxDigest);
			appendJournalEntry(journalPath, psiParsed.commandId);
			logRejectOnce(psiParsed.commandId, "PSI_MIND_CONTROL_APPLICATION_FAILED");
			return;
		}

		const std::string resultSnapshotSha256 =
			snapshotSha256ForTerminalCommandResult(battle, CompanionCommandCore::CMD_COMPLETED);
		writeResultFile(resultPath, buildPsiMindControlResultJson(psiParsed, CompanionCommandCore::CMD_COMPLETED, std::string(),
			pos,
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(),
			resultSnapshotSha256, inboxDigest, tuSpent));
		logTerminalOnce(psiParsed.commandId, CompanionCommandCore::CMD_COMPLETED);
		CompanionRelayPublicationFreshnessCore::noteTacticalBattleMutation();
		appendJournalEntry(journalPath, psiParsed.commandId);
		return;
	}

	if (inboxCommandType == "MIND_PROBE_USE")
	{
		CompanionCommandCore::MindProbeUseCommandParsed probeParsed = {};
		if (!CompanionCommandCore::parseMindProbeUseCommandJson(commandJson, &probeParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectMindProbeUseCommand(resultPath, probeParsed, probeParsed.rejectCode, probeParsed.rejectCode, inboxDigest);
			logRejectOnce(probeParsed.commandId.empty() ? "unknown" : probeParsed.commandId, probeParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(probeParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = probeParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = probeParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = probeParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		BattleUnit *actor = findUnitById(battle, probeParsed.actorUnitId);
		const CompanionTacticalAuthorityCore::TacticalAuthorityDecision authority =
			tacticalAuthorityForActor(campaign, battle, actor, controlJson, sessionId);
		const bool liveActor = isCompanionMoveActor(actor, campaign);
		const std::set<int> &tacticalAiIds = battle->getCompanionTacticalAiSoldierIds();
		const CompanionTacticalAuthorityCore::TacticalAuthorityInput authorityInput =
			CompanionTacticalAuthorityCore::buildTacticalAuthorityInput(
				campaign != 0,
				tacticalAiIds,
				liveActor,
				probeParsed.actorUnitId,
				controlJson,
				sessionId,
				campaign != 0 ? campaign->getCompanionCampaignId() : std::string(),
				battle->getCompanionTacticalBattleId());

		CompanionCommandCore::MindProbeUseValidationInput probeInput = {};
		fillMindProbeUseValidationInput(
			&probeInput,
			game,
			battle,
			campaign,
			battleInitialized,
			sessionId,
			probeParsed,
			probeParsed.actorUnitId,
			liveActor,
			actor != 0 && !actor->isOut(),
			authority.aiCommandPermitted,
			CompanionTacticalAuthorityCore::isStaleRelayAiAfterCampaignHumanAssignment(
				authorityInput, controlJson, sessionId),
			actor);

		const CompanionCommandCore::MoveValidationResult probeVerdict =
			CompanionCommandCore::validateMindProbeUseCommand(probeInput);
		if (!probeVerdict.accepted)
		{
			rejectMindProbeUseCommand(resultPath, probeParsed, probeVerdict.rejectCode, probeVerdict.publicReason, inboxDigest);
			appendJournalEntry(journalPath, probeParsed.commandId);
			logRejectOnce(probeParsed.commandId, probeVerdict.rejectCode);
			maybeLogNotAiControlledReject(
				probeVerdict.rejectCode,
				probeParsed.commandId,
				probeParsed.actorUnitId,
				campaign,
				battle,
				controlJson,
				controlReadOk,
				sessionId);
			return;
		}

		logCommandDiagnostic("accepted command_id=" + probeParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(probeParsed.actorUnitId));
		BattleItem *mindProbe = findBattleItemByIdOnUnit(actor, probeParsed.mindProbeBattleItemId);
		const Position pos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		if (actor != 0 && actor->getActiveHand() != probeParsed.activeHand)
		{
			actor->setActiveHand(probeParsed.activeHand);
		}

		const int tuBefore = actor != 0 ? actor->getTimeUnits() : 0;
		std::string rejectReason;
		int tuSpent = 0;
		const bool executed = game->tryExecuteCompanionMindProbeUse(
			actor, mindProbe, probeParsed.activeHand, probeParsed.targetUnitId, &rejectReason, &tuSpent);

		if (!executed)
		{
			rejectMindProbeUseCommand(resultPath, probeParsed, "MIND_PROBE_APPLICATION_FAILED", rejectReason, inboxDigest);
			appendJournalEntry(journalPath, probeParsed.commandId);
			logRejectOnce(probeParsed.commandId, "MIND_PROBE_APPLICATION_FAILED");
			return;
		}

		const int tuAfter = actor != 0 ? actor->getTimeUnits() : 0;
		if (tuSpent < 0)
		{
			tuSpent = tuBefore - tuAfter;
		}
		if (tuSpent < 0)
		{
			rejectMindProbeUseCommand(resultPath, probeParsed, "MIND_PROBE_APPLICATION_FAILED",
				"Inconsistent TU accounting after Mind Probe use.", inboxDigest);
			appendJournalEntry(journalPath, probeParsed.commandId);
			logRejectOnce(probeParsed.commandId, "MIND_PROBE_APPLICATION_FAILED");
			return;
		}

		const std::string resultSnapshotSha256 =
			snapshotSha256ForTerminalCommandResult(battle, CompanionCommandCore::CMD_COMPLETED);
		writeResultFile(resultPath, buildMindProbeUseResultJson(probeParsed, CompanionCommandCore::CMD_COMPLETED, std::string(),
			pos,
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(),
			resultSnapshotSha256, inboxDigest, tuSpent));
		logTerminalOnce(probeParsed.commandId, CompanionCommandCore::CMD_COMPLETED);
		CompanionRelayPublicationFreshnessCore::noteTacticalBattleMutation();
		appendJournalEntry(journalPath, probeParsed.commandId);
		return;
	}

	if (inboxCommandType == "MELEE_ATTACK")
	{
		CompanionCommandCore::MeleeAttackCommandParsed meleeParsed = {};
		if (!CompanionCommandCore::parseMeleeAttackCommandJson(commandJson, &meleeParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectMeleeAttackCommand(resultPath, meleeParsed, meleeParsed.rejectCode, meleeParsed.rejectCode, inboxDigest);
			logRejectOnce(meleeParsed.commandId.empty() ? "unknown" : meleeParsed.commandId, meleeParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(meleeParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = meleeParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = meleeParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = meleeParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		BattleUnit *actor = findUnitById(battle, meleeParsed.actorUnitId);
		const CompanionTacticalAuthorityCore::TacticalAuthorityDecision authority =
			tacticalAuthorityForActor(campaign, battle, actor, controlJson, sessionId);
		const bool liveActor = isCompanionMoveActor(actor, campaign);
		const std::set<int> &tacticalAiIds = battle->getCompanionTacticalAiSoldierIds();
		const CompanionTacticalAuthorityCore::TacticalAuthorityInput authorityInput =
			CompanionTacticalAuthorityCore::buildTacticalAuthorityInput(
				campaign != 0,
				tacticalAiIds,
				liveActor,
				meleeParsed.actorUnitId,
				controlJson,
				sessionId,
				campaign != 0 ? campaign->getCompanionCampaignId() : std::string(),
				battle->getCompanionTacticalBattleId());

		CompanionCommandCore::MeleeAttackValidationInput meleeInput = {};
		fillMeleeAttackValidationInput(
			&meleeInput,
			game,
			battle,
			campaign,
			battleInitialized,
			sessionId,
			meleeParsed,
			meleeParsed.actorUnitId,
			liveActor,
			actor != 0 && !actor->isOut(),
			authority.aiCommandPermitted,
			CompanionTacticalAuthorityCore::isStaleRelayAiAfterCampaignHumanAssignment(
				authorityInput, controlJson, sessionId),
			actor);

		const CompanionCommandCore::MoveValidationResult meleeVerdict =
			CompanionCommandCore::validateMeleeAttackCommand(meleeInput);
		if (!meleeVerdict.accepted)
		{
			rejectMeleeAttackCommand(resultPath, meleeParsed, meleeVerdict.rejectCode, meleeVerdict.publicReason, inboxDigest);
			appendJournalEntry(journalPath, meleeParsed.commandId);
			logRejectOnce(meleeParsed.commandId, meleeVerdict.rejectCode);
			maybeLogNotAiControlledReject(
				meleeVerdict.rejectCode,
				meleeParsed.commandId,
				meleeParsed.actorUnitId,
				campaign,
				battle,
				controlJson,
				controlReadOk,
				sessionId);
			return;
		}

		logCommandDiagnostic("accepted command_id=" + meleeParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(meleeParsed.actorUnitId));

		if (!CompanionSoldierOwnershipCore::isCompanionMeleeExecutionEnabledFromEnvironment())
		{
			rejectMeleeAttackCommand(
				resultPath,
				meleeParsed,
				"MELEE_EXECUTION_DISABLED",
				"Companion melee strike execution is disabled on this runtime (set OPENXCOM_COMPANION_MELEE_EXECUTION=1 to enable native strikes).",
				inboxDigest);
			appendJournalEntry(journalPath, meleeParsed.commandId);
			logRejectOnce(meleeParsed.commandId, "MELEE_EXECUTION_DISABLED");
			return;
		}

		beginInFlightCommand();
		captureDispatchAuthoritySnapshot(controlJson, controlReadOk, authority.aiCommandPermitted);
		g_active.kind = ActiveCommand::KIND_MELEE;
		g_active.commandId = meleeParsed.commandId;
		g_active.inboxDigest = inboxDigest;
		g_active.meleeParsed = meleeParsed;
		g_active.startPos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		g_active.tuAtAcceptance = actor != 0 ? actor->getTimeUnits() : -1;
		g_active.meleeAttackResolved = false;
		g_active.meleeHit = false;
		g_active.targetIncapacitated = false;
		g_active.targetKilled = false;
		g_active.meleeTargetStatus.clear();
		g_active.meleeActionResult.clear();

		BattleItem *meleeWeapon = findBattleItemByIdOnUnit(actor, meleeParsed.meleeWeaponBattleItemId);
		if (actor != 0 && actor->getActiveHand() != meleeParsed.activeHand)
		{
			actor->setActiveHand(meleeParsed.activeHand);
		}

		std::string rejectReason;
		if (!game->tryExecuteCompanionMeleeAttack(
			actor,
			meleeWeapon,
			meleeParsed.activeHand,
			meleeParsed.targetUnitId,
			&rejectReason,
			0,
			0,
			0,
			0,
			g_active.inFlightAuthorityObsGen))
		{
			g_active.inFlight = false;
			g_active.kind = ActiveCommand::KIND_NONE;
			rejectMeleeAttackCommand(resultPath, meleeParsed, "MELEE_ATTACK_FAILED", rejectReason, inboxDigest);
			appendJournalEntry(journalPath, meleeParsed.commandId);
			logRejectOnce(meleeParsed.commandId, "MELEE_ATTACK_FAILED");
			return;
		}

		if (!game->isBusy())
		{
			g_active.inFlight = false;
			g_active.kind = ActiveCommand::KIND_NONE;
			rejectMeleeAttackCommand(
				resultPath,
				meleeParsed,
				"MELEE_ATTACK_FAILED",
				"Melee attack requires a live Battlescape session (animated state stack).",
				inboxDigest);
			appendJournalEntry(journalPath, meleeParsed.commandId);
			logRejectOnce(meleeParsed.commandId, "MELEE_ATTACK_FAILED");
			return;
		}

		logCommandDiagnostic("melee executing command_id=" + meleeParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(meleeParsed.actorUnitId));
		writeResultFile(resultPath, buildMeleeAttackResultJson(meleeParsed, CompanionCommandCore::CMD_EXECUTING, std::string(),
			g_active.startPos, g_active.startPos,
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(),
			g_lastSnapshotSha256, inboxDigest, -1,
			false, false, false, false, std::string()));
		appendJournalEntry(journalPath, meleeParsed.commandId);
		return;
	}

	if (inboxCommandType == "HEAL" || inboxCommandType == "STIMULANT" || inboxCommandType == "PAINKILLER")
	{
		CompanionCommandCore::MedikitCommandParsed medikitParsed = {};
		if (!CompanionCommandCore::parseMedikitCommandJson(commandJson, &medikitParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectMedikitCommand(resultPath, medikitParsed, medikitParsed.rejectCode, medikitParsed.rejectCode, inboxDigest);
			logRejectOnce(medikitParsed.commandId.empty() ? "unknown" : medikitParsed.commandId, medikitParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(medikitParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = medikitParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = medikitParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = medikitParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		BattleUnit *actor = findUnitById(battle, medikitParsed.actorUnitId);
		const CompanionTacticalAuthorityCore::TacticalAuthorityDecision authority =
			tacticalAuthorityForActor(campaign, battle, actor, controlJson, sessionId);
		const bool liveActor = isCompanionMoveActor(actor, campaign);
		const std::set<int> &tacticalAiIds = battle->getCompanionTacticalAiSoldierIds();
		const CompanionTacticalAuthorityCore::TacticalAuthorityInput authorityInput =
			CompanionTacticalAuthorityCore::buildTacticalAuthorityInput(
				campaign != 0,
				tacticalAiIds,
				liveActor,
				medikitParsed.actorUnitId,
				controlJson,
				sessionId,
				campaign != 0 ? campaign->getCompanionCampaignId() : std::string(),
				battle->getCompanionTacticalBattleId());

		CompanionCommandCore::MedikitValidationInput medikitInput = {};
		fillMedikitValidationInput(
			&medikitInput,
			game,
			battle,
			campaign,
			battleInitialized,
			sessionId,
			medikitParsed,
			medikitParsed.actorUnitId,
			liveActor,
			actor != 0 && !actor->isOut(),
			authority.aiCommandPermitted,
			CompanionTacticalAuthorityCore::isStaleRelayAiAfterCampaignHumanAssignment(
				authorityInput, controlJson, sessionId),
			actor);

		const CompanionCommandCore::MoveValidationResult medikitVerdict =
			CompanionCommandCore::validateMedikitCommand(medikitInput);
		if (!medikitVerdict.accepted)
		{
			rejectMedikitCommand(resultPath, medikitParsed, medikitVerdict.rejectCode, medikitVerdict.publicReason, inboxDigest);
			appendJournalEntry(journalPath, medikitParsed.commandId);
			logRejectOnce(medikitParsed.commandId, medikitVerdict.rejectCode);
			maybeLogNotAiControlledReject(
				medikitVerdict.rejectCode,
				medikitParsed.commandId,
				medikitParsed.actorUnitId,
				campaign,
				battle,
				controlJson,
				controlReadOk,
				sessionId);
			return;
		}

		logCommandDiagnostic("accepted command_id=" + medikitParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(medikitParsed.actorUnitId));
		BattleItem *medikit = findBattleItemByIdOnUnit(actor, medikitParsed.medikitBattleItemId);
		const Position pos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		if (actor != 0 && actor->getActiveHand() != medikitParsed.activeHand)
		{
			actor->setActiveHand(medikitParsed.activeHand);
		}

		const int tuBefore = actor != 0 ? actor->getTimeUnits() : 0;
		std::string rejectReason;
		int tuSpent = 0;
		bool targetRevived = false;
		bool executed = false;
		if (medikitParsed.commandType == "HEAL")
		{
			executed = game->tryExecuteCompanionMedikitHeal(
				actor, medikit, medikitParsed.activeHand, medikitParsed.targetUnitId, medikitParsed.bodyPart,
				&rejectReason, &tuSpent, &targetRevived);
		}
		else if (medikitParsed.commandType == "STIMULANT")
		{
			executed = game->tryExecuteCompanionMedikitStimulant(
				actor, medikit, medikitParsed.activeHand, medikitParsed.targetUnitId,
				&rejectReason, &tuSpent, &targetRevived);
		}
		else if (medikitParsed.commandType == "PAINKILLER")
		{
			executed = game->tryExecuteCompanionMedikitPainKiller(
				actor, medikit, medikitParsed.activeHand, medikitParsed.targetUnitId,
				&rejectReason, &tuSpent);
		}

		if (!executed)
		{
			rejectMedikitCommand(resultPath, medikitParsed, "MEDIKIT_APPLICATION_FAILED", rejectReason, inboxDigest);
			appendJournalEntry(journalPath, medikitParsed.commandId);
			logRejectOnce(medikitParsed.commandId, "MEDIKIT_APPLICATION_FAILED");
			return;
		}

		const int tuAfter = actor != 0 ? actor->getTimeUnits() : 0;
		if (tuSpent < 0)
		{
			tuSpent = tuBefore - tuAfter;
		}
		if (tuSpent < 0)
		{
			rejectMedikitCommand(resultPath, medikitParsed, "MEDIKIT_APPLICATION_FAILED",
				"Inconsistent TU accounting after medikit application.", inboxDigest);
			appendJournalEntry(journalPath, medikitParsed.commandId);
			logRejectOnce(medikitParsed.commandId, "MEDIKIT_APPLICATION_FAILED");
			return;
		}

		const bool includeRevived = medikitParsed.commandType == "HEAL" || medikitParsed.commandType == "STIMULANT";
		const std::string resultSnapshotSha256 =
			snapshotSha256ForTerminalCommandResult(battle, CompanionCommandCore::CMD_COMPLETED);
		writeResultFile(resultPath, buildMedikitResultJson(medikitParsed, CompanionCommandCore::CMD_COMPLETED, std::string(),
			pos,
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(),
			resultSnapshotSha256, inboxDigest, tuSpent, includeRevived, targetRevived));
		logTerminalOnce(medikitParsed.commandId, CompanionCommandCore::CMD_COMPLETED);
		CompanionRelayPublicationFreshnessCore::noteTacticalBattleMutation();
		appendJournalEntry(journalPath, medikitParsed.commandId);
		return;
	}

	if (inboxCommandType == "THROW")
	{
		CompanionCommandCore::ThrowCommandParsed throwParsed = {};
		if (!CompanionCommandCore::parseThrowCommandJson(commandJson, &throwParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectThrowCommand(resultPath, throwParsed, throwParsed.rejectCode, throwParsed.rejectCode, inboxDigest);
			logRejectOnce(throwParsed.commandId.empty() ? "unknown" : throwParsed.commandId, throwParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(throwParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = throwParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = throwParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = throwParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		BattleUnit *actor = findUnitById(battle, throwParsed.actorUnitId);
		const CompanionTacticalAuthorityCore::TacticalAuthorityDecision authority =
			tacticalAuthorityForActor(campaign, battle, actor, controlJson, sessionId);
		const bool liveActor = isCompanionMoveActor(actor, campaign);
		const std::set<int> &tacticalAiIds = battle->getCompanionTacticalAiSoldierIds();
		const CompanionTacticalAuthorityCore::TacticalAuthorityInput authorityInput =
			CompanionTacticalAuthorityCore::buildTacticalAuthorityInput(
				campaign != 0,
				tacticalAiIds,
				liveActor,
				throwParsed.actorUnitId,
				controlJson,
				sessionId,
				campaign != 0 ? campaign->getCompanionCampaignId() : std::string(),
				battle->getCompanionTacticalBattleId());

		CompanionCommandCore::ThrowValidationInput throwInput = {};
		fillThrowValidationInput(
			&throwInput,
			game,
			battle,
			battleInitialized,
			sessionId,
			throwParsed,
			throwParsed.actorUnitId,
			liveActor,
			actor != 0 && !actor->isOut(),
			authority.aiCommandPermitted,
			CompanionTacticalAuthorityCore::isStaleRelayAiAfterCampaignHumanAssignment(
				authorityInput, controlJson, sessionId),
			actor);

		const CompanionCommandCore::MoveValidationResult throwVerdict =
			CompanionCommandCore::validateThrowCommand(throwInput);
		if (!throwVerdict.accepted)
		{
			rejectThrowCommand(resultPath, throwParsed, throwVerdict.rejectCode, throwVerdict.publicReason, inboxDigest);
			appendJournalEntry(journalPath, throwParsed.commandId);
			logRejectOnce(throwParsed.commandId, throwVerdict.rejectCode);
			maybeLogNotAiControlledReject(
				throwVerdict.rejectCode,
				throwParsed.commandId,
				throwParsed.actorUnitId,
				campaign,
				battle,
				controlJson,
				controlReadOk,
				sessionId);
			return;
		}

		logCommandDiagnostic("accepted command_id=" + throwParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(throwParsed.actorUnitId));

		beginInFlightCommand();
		captureDispatchAuthoritySnapshot(controlJson, controlReadOk, authority.aiCommandPermitted);
		g_active.kind = ActiveCommand::KIND_THROW;
		g_active.commandId = throwParsed.commandId;
		g_active.inboxDigest = inboxDigest;
		g_active.throwParsed = throwParsed;
		g_active.startPos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		g_active.snapProjectileLaunched = false;
		g_active.snapActionResult.clear();

		BattleItem *weapon = actor->getItem(throwParsed.activeHand);
		const Position target(throwParsed.targetX, throwParsed.targetY, throwParsed.targetZ);
		if (actor != 0 && actor->getActiveHand() != throwParsed.activeHand)
		{
			actor->setActiveHand(throwParsed.activeHand);
		}
		std::string rejectReason;
		if (!game->tryExecuteCompanionThrow(actor, target, weapon, &rejectReason, g_active.inFlightAuthorityObsGen))
		{
			g_active.inFlight = false;
			g_active.kind = ActiveCommand::KIND_NONE;
			rejectThrowCommand(resultPath, throwParsed, "THROW_START_FAILED", rejectReason, inboxDigest);
			appendJournalEntry(journalPath, throwParsed.commandId);
			logRejectOnce(throwParsed.commandId, "THROW_START_FAILED");
			return;
		}

		logSnapShotStartedOnce(throwParsed.commandId, throwParsed.actorUnitId);
		writeResultFile(resultPath, buildThrowResultJson(throwParsed, CompanionCommandCore::CMD_EXECUTING, std::string(),
			g_active.startPos, g_active.startPos, actor->getTimeUnits(), actor->isKneeled(), g_lastSnapshotSha256, inboxDigest));
		appendJournalEntry(journalPath, throwParsed.commandId);
		return;
	}

	if (inboxCommandType == "GUIDED_LAUNCH")
	{
		CompanionCommandCore::GuidedLaunchCommandParsed guidedLaunchParsed = {};
		if (!CompanionCommandCore::parseGuidedLaunchCommandJson(commandJson, &guidedLaunchParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectGuidedLaunchCommand(resultPath, guidedLaunchParsed, guidedLaunchParsed.rejectCode,
				guidedLaunchParsed.rejectCode, inboxDigest);
			logRejectOnce(guidedLaunchParsed.commandId.empty() ? "unknown" : guidedLaunchParsed.commandId,
				guidedLaunchParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(guidedLaunchParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = guidedLaunchParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = guidedLaunchParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = guidedLaunchParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		BattleUnit *actor = findUnitById(battle, guidedLaunchParsed.actorUnitId);
		const CompanionTacticalAuthorityCore::TacticalAuthorityDecision authority =
			tacticalAuthorityForActor(campaign, battle, actor, controlJson, sessionId);
		const bool liveActor = isCompanionMoveActor(actor, campaign);
		const std::set<int> &tacticalAiIds = battle->getCompanionTacticalAiSoldierIds();
		const CompanionTacticalAuthorityCore::TacticalAuthorityInput authorityInput =
			CompanionTacticalAuthorityCore::buildTacticalAuthorityInput(
				campaign != 0,
				tacticalAiIds,
				liveActor,
				guidedLaunchParsed.actorUnitId,
				controlJson,
				sessionId,
				campaign != 0 ? campaign->getCompanionCampaignId() : std::string(),
				battle->getCompanionTacticalBattleId());

		CompanionCommandCore::GuidedLaunchValidationInput launchInput = {};
		fillGuidedLaunchValidationInput(
			&launchInput,
			game,
			battle,
			battleInitialized,
			sessionId,
			guidedLaunchParsed,
			guidedLaunchParsed.actorUnitId,
			liveActor,
			actor != 0 && !actor->isOut(),
			authority.aiCommandPermitted,
			CompanionTacticalAuthorityCore::isStaleRelayAiAfterCampaignHumanAssignment(
				authorityInput, controlJson, sessionId),
			actor);

		const CompanionCommandCore::MoveValidationResult launchVerdict =
			CompanionCommandCore::validateGuidedLaunchCommand(launchInput);
		if (!launchVerdict.accepted)
		{
			rejectGuidedLaunchCommand(resultPath, guidedLaunchParsed, launchVerdict.rejectCode,
				launchVerdict.publicReason, inboxDigest);
			appendJournalEntry(journalPath, guidedLaunchParsed.commandId);
			logRejectOnce(guidedLaunchParsed.commandId, launchVerdict.rejectCode);
			maybeLogNotAiControlledReject(
				launchVerdict.rejectCode,
				guidedLaunchParsed.commandId,
				guidedLaunchParsed.actorUnitId,
				campaign,
				battle,
				controlJson,
				controlReadOk,
				sessionId);
			return;
		}

		logCommandDiagnostic("accepted command_id=" + guidedLaunchParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(guidedLaunchParsed.actorUnitId));

		beginInFlightCommand();
		captureDispatchAuthoritySnapshot(controlJson, controlReadOk, authority.aiCommandPermitted);
		g_active.kind = ActiveCommand::KIND_GUIDED_LAUNCH;
		g_active.commandId = guidedLaunchParsed.commandId;
		g_active.inboxDigest = inboxDigest;
		g_active.guidedLaunchParsed = guidedLaunchParsed;
		g_active.startPos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		g_active.snapProjectileLaunched = false;
		g_active.snapActionResult.clear();

		BattleItem *weapon = actor->getItem(guidedLaunchParsed.activeHand);
		if (actor != 0 && actor->getActiveHand() != guidedLaunchParsed.activeHand)
		{
			actor->setActiveHand(guidedLaunchParsed.activeHand);
		}
		std::string rejectReason;
		if (!game->tryExecuteCompanionLaunch(actor, guidedLaunchParsed.waypoints, weapon, &rejectReason,
			g_active.inFlightAuthorityObsGen))
		{
			g_active.inFlight = false;
			g_active.kind = ActiveCommand::KIND_NONE;
			rejectGuidedLaunchCommand(resultPath, guidedLaunchParsed, "GUIDED_LAUNCH_START_FAILED",
				rejectReason, inboxDigest);
			appendJournalEntry(journalPath, guidedLaunchParsed.commandId);
			logRejectOnce(guidedLaunchParsed.commandId, "GUIDED_LAUNCH_START_FAILED");
			return;
		}

		logSnapShotStartedOnce(guidedLaunchParsed.commandId, guidedLaunchParsed.actorUnitId);
		writeResultFile(resultPath, buildGuidedLaunchResultJson(
			guidedLaunchParsed,
			CompanionCommandCore::CMD_EXECUTING,
			std::string(),
			g_active.startPos,
			g_active.startPos,
			actor->getTimeUnits(),
			actor->isKneeled(),
			g_lastSnapshotSha256,
			inboxDigest));
		appendJournalEntry(journalPath, guidedLaunchParsed.commandId);
		return;
	}

	if (inboxCommandType == "SNAP_SHOT" || inboxCommandType == "AUTO_SHOT" || inboxCommandType == "AIMED_SHOT")
	{
		CompanionCommandCore::SnapShotCommandParsed snapParsed = {};
		const bool parsed = inboxCommandType == "AUTO_SHOT"
			? CompanionCommandCore::parseAutoShotCommandJson(commandJson, &snapParsed)
			: inboxCommandType == "AIMED_SHOT"
				? CompanionCommandCore::parseAimedShotCommandJson(commandJson, &snapParsed)
				: CompanionCommandCore::parseSnapShotCommandJson(commandJson, &snapParsed);
		if (!parsed)
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectSnapShotCommand(resultPath, snapParsed, snapParsed.rejectCode, snapParsed.rejectCode, inboxDigest);
			logRejectOnce(snapParsed.commandId.empty() ? "unknown" : snapParsed.commandId, snapParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(snapParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = snapParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = snapParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = snapParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		BattleUnit *actor = findUnitById(battle, snapParsed.actorUnitId);
		const CompanionTacticalAuthorityCore::TacticalAuthorityDecision authority =
			tacticalAuthorityForActor(campaign, battle, actor, controlJson, sessionId);
		const bool liveActor = isCompanionMoveActor(actor, campaign);
		const std::set<int> &tacticalAiIds = battle->getCompanionTacticalAiSoldierIds();
		const CompanionTacticalAuthorityCore::TacticalAuthorityInput authorityInput =
			CompanionTacticalAuthorityCore::buildTacticalAuthorityInput(
				campaign != 0,
				tacticalAiIds,
				liveActor,
				snapParsed.actorUnitId,
				controlJson,
				sessionId,
				campaign != 0 ? campaign->getCompanionCampaignId() : std::string(),
				battle->getCompanionTacticalBattleId());

		CompanionCommandCore::SnapShotValidationInput snapInput = {};
		fillSnapShotValidationInput(
			&snapInput,
			game,
			battle,
			battleInitialized,
			sessionId,
			snapParsed,
			snapParsed.actorUnitId,
			liveActor,
			actor != 0 && !actor->isOut(),
			authority.aiCommandPermitted,
			CompanionTacticalAuthorityCore::isStaleRelayAiAfterCampaignHumanAssignment(
				authorityInput, controlJson, sessionId),
			actor);

		CompanionCommandCore::MoveValidationResult snapVerdict = {};
		if (inboxCommandType == "AUTO_SHOT")
		{
			snapVerdict = CompanionCommandCore::validateAutoShotCommand(snapInput);
		}
		else if (inboxCommandType == "AIMED_SHOT")
		{
			snapVerdict = CompanionCommandCore::validateAimedShotCommand(snapInput);
		}
		else
		{
			snapVerdict = CompanionCommandCore::validateSnapShotCommand(snapInput);
		}
		if (!snapVerdict.accepted)
		{
			BattleItem *preflightWeapon = actor != 0 ? actor->getItem(snapParsed.activeHand) : 0;
			const BattleActionType preflightAction = battleActionTypeForDirectedFireKind(
				directedFireKindForCommandType(inboxCommandType));
			const int preflightFireTu = actor != 0 && preflightWeapon != 0
				? actor->getActionTUs(preflightAction, preflightWeapon)
				: -1;
			const CompanionTuVisibilityCore::TuAccountingFields tuReject = tuFieldsForInsufficientReject(
				actor, game, preflightFireTu, snapVerdict.rejectCode);
			rejectSnapShotCommand(
				resultPath, snapParsed, snapVerdict.rejectCode, snapVerdict.publicReason, inboxDigest,
				snapVerdict.rejectCode == "INSUFFICIENT_TU" ? &tuReject : 0);
			appendJournalEntry(journalPath, snapParsed.commandId);
			logRejectOnce(snapParsed.commandId, snapVerdict.rejectCode);
			maybeLogNotAiControlledReject(
				snapVerdict.rejectCode,
				snapParsed.commandId,
				snapParsed.actorUnitId,
				campaign,
				battle,
				controlJson,
				controlReadOk,
				sessionId);
			return;
		}

		logCommandDiagnostic("accepted command_id=" + snapParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(snapParsed.actorUnitId));

		BattleItem *weapon = actor != 0 ? actor->getItem(snapParsed.activeHand) : 0;
		const BattleActionType actionType = battleActionTypeForDirectedFireKind(
			directedFireKindForCommandType(inboxCommandType));
		const int preAcceptFireTu = actor != 0 && weapon != 0 ? actor->getActionTUs(actionType, weapon) : -1;

		beginInFlightCommand();
		captureDispatchAuthoritySnapshot(controlJson, controlReadOk, authority.aiCommandPermitted);
		g_active.kind = directedFireKindForCommandType(inboxCommandType);
		g_active.commandId = snapParsed.commandId;
		g_active.inboxDigest = inboxDigest;
		g_active.snapParsed = snapParsed;
		g_active.startPos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		g_active.snapProjectileLaunched = false;
		g_active.snapActionResult.clear();
		g_active.tuAtAcceptance = actor != 0 ? actor->getTimeUnits() : -1;
		g_active.directedFireTuCost = preAcceptFireTu;

		const Position target(snapParsed.targetX, snapParsed.targetY, snapParsed.targetZ);
		g_active.directedFireFacingStepsEstimate =
			actor != 0
				? CompanionTuVisibilityCore::estimateDirectedFireFacingSteps(actor, target)
				: -1;
		std::string rejectReason;
		if (actor != 0 && actor->getActiveHand() != snapParsed.activeHand)
		{
			actor->setActiveHand(snapParsed.activeHand);
		}
		if (!game->tryExecuteCompanionDirectedFire(actor, target, weapon, actionType, &rejectReason, g_active.inFlightAuthorityObsGen))
		{
			g_active.inFlight = false;
			g_active.kind = ActiveCommand::KIND_NONE;
			const std::string startFailedCode = inboxCommandType + "_START_FAILED";
			rejectSnapShotCommand(resultPath, snapParsed, startFailedCode, rejectReason, inboxDigest);
			appendJournalEntry(journalPath, snapParsed.commandId);
			logRejectOnce(snapParsed.commandId, startFailedCode);
			return;
		}

		logSnapShotStartedOnce(snapParsed.commandId, snapParsed.actorUnitId);
		CompanionTuVisibilityCore::TuAccountingFields acceptTu;
		acceptTu.timeUnitsAtAcceptance = g_active.tuAtAcceptance;
		acceptTu.actionTuCost = g_active.directedFireTuCost;
		acceptTu.facingTuStepsEstimated = g_active.directedFireFacingStepsEstimate;
		if (g_active.directedFireFacingStepsEstimate >= 0)
		{
			acceptTu.facingTuEstimate = g_active.directedFireFacingStepsEstimate;
		}
		acceptTu.observationNote =
			"Post-acceptance facing spends up to facing_tu_steps_estimated (1 TU per step) before projectile init.";
		std::string executingJson = buildSnapShotResultJson(snapParsed, CompanionCommandCore::CMD_EXECUTING, std::string(),
			g_active.startPos, g_active.startPos, actor->getTimeUnits(), actor->isKneeled(), g_lastSnapshotSha256, inboxDigest);
		executingJson = applyResultJsonExtensions(executingJson, CompanionCommandCore::CMD_EXECUTING, std::string(), &acceptTu);
		writeResultFile(resultPath, executingJson);
		appendJournalEntry(journalPath, snapParsed.commandId);
		return;
	}

	if (inboxCommandType == "STAND")
	{
		CompanionCommandCore::StandCommandParsed standParsed = {};
		if (!CompanionCommandCore::parseStandCommandJson(commandJson, &standParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectStandCommand(resultPath, standParsed, standParsed.rejectCode, standParsed.rejectCode, inboxDigest);
			logRejectOnce(standParsed.commandId.empty() ? "unknown" : standParsed.commandId, standParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(standParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = standParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = standParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = standParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		BattleUnit *actor = findUnitById(battle, standParsed.actorUnitId);
		const CompanionTacticalAuthorityCore::TacticalAuthorityDecision authority =
			tacticalAuthorityForActor(campaign, battle, actor, controlJson, sessionId);
		const bool liveActor = isCompanionMoveActor(actor, campaign);
		const std::set<int> &tacticalAiIds = battle->getCompanionTacticalAiSoldierIds();
		const CompanionTacticalAuthorityCore::TacticalAuthorityInput authorityInput =
			CompanionTacticalAuthorityCore::buildTacticalAuthorityInput(
				campaign != 0,
				tacticalAiIds,
				liveActor,
				standParsed.actorUnitId,
				controlJson,
				sessionId,
				campaign != 0 ? campaign->getCompanionCampaignId() : std::string(),
				battle->getCompanionTacticalBattleId());

		CompanionCommandCore::StandValidationInput standInput = {};
		fillBindingValidationInput(
			&standInput,
			game,
			battle,
			battleInitialized,
			sessionId,
			standParsed.snapshotSha256,
			standParsed.sessionId,
			standParsed.turn,
			standParsed.stateVersion,
			standParsed.actorUnitId,
			liveActor,
			actor != 0 && !actor->isOut(),
			authority.aiCommandPermitted,
			CompanionTacticalAuthorityCore::isStaleRelayAiAfterCampaignHumanAssignment(
				authorityInput, controlJson, sessionId));
		standInput.actorKneeling = actor != 0 && actor->isKneeled();
		standInput.actorCanKneelPosture = actor != 0 && actor->getType() == "SOLDIER" && !actor->isFloating();
		standInput.insufficientTuForStandUp = actor != 0 && standInput.actorCanKneelPosture &&
			standInput.actorKneeling && !game->checkReservedTU(actor, 8, true);

		const CompanionCommandCore::MoveValidationResult standVerdict =
			CompanionCommandCore::validateStandCommand(standInput);
		if (!standVerdict.accepted)
		{
			const CompanionTuVisibilityCore::TuAccountingFields standTuReject = tuFieldsForInsufficientReject(
				actor, game, 8, standVerdict.rejectCode);
			rejectStandCommand(
				resultPath, standParsed, standVerdict.rejectCode, standVerdict.publicReason, inboxDigest,
				standVerdict.rejectCode == "INSUFFICIENT_TU" ? &standTuReject : 0);
			appendJournalEntry(journalPath, standParsed.commandId);
			logRejectOnce(standParsed.commandId, standVerdict.rejectCode);
			maybeLogNotAiControlledReject(
				standVerdict.rejectCode,
				standParsed.commandId,
				standParsed.actorUnitId,
				campaign,
				battle,
				controlJson,
				controlReadOk,
				sessionId);
			return;
		}

		logCommandDiagnostic("accepted command_id=" + standParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(standParsed.actorUnitId));

		const Position startPos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		const int tuBefore = actor != 0 ? actor->getTimeUnits() : 0;
		std::string rejectReason;
		if (!game->tryExecuteCompanionStandUp(actor, &rejectReason))
		{
			rejectStandCommand(resultPath, standParsed, "STAND_START_FAILED", rejectReason, inboxDigest);
			appendJournalEntry(journalPath, standParsed.commandId);
			logRejectOnce(standParsed.commandId, "STAND_START_FAILED");
			return;
		}

		logStandStartedOnce(standParsed.commandId, standParsed.actorUnitId);
		const int tuAfter = actor != 0 ? actor->getTimeUnits() : 0;
		if (tuBefore - tuAfter != 8)
		{
			logCommandDiagnostic("unexpected stand TU delta command_id=" + standParsed.commandId.substr(0, 8) +
				"... before=" + std::to_string(tuBefore) + " after=" + std::to_string(tuAfter));
		}
		std::string resultSnapshotSha256 =
			snapshotSha256ForTerminalCommandResult(battle, CompanionCommandCore::CMD_COMPLETED);

		writeResultFile(resultPath, buildKneelResultJson(standParsed, CompanionCommandCore::CMD_COMPLETED, std::string(),
			startPos, tuAfter, actor != 0 && actor->isKneeled(), resultSnapshotSha256, inboxDigest));
		CompanionRelayPublicationFreshnessCore::noteTacticalBattleMutation();
		logTerminalOnce(standParsed.commandId, CompanionCommandCore::CMD_COMPLETED);
		appendJournalEntry(journalPath, standParsed.commandId);
		return;
	}

	if (inboxCommandType == "TURN_FACE")
	{
		CompanionCommandCore::TurnFaceCommandParsed turnFaceParsed = {};
		if (!CompanionCommandCore::parseTurnFaceCommandJson(commandJson, &turnFaceParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectTurnFaceCommand(resultPath, turnFaceParsed, turnFaceParsed.rejectCode, turnFaceParsed.rejectCode, inboxDigest);
			logRejectOnce(turnFaceParsed.commandId.empty() ? "unknown" : turnFaceParsed.commandId, turnFaceParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(turnFaceParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = turnFaceParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = turnFaceParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = turnFaceParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		BattleUnit *actor = findUnitById(battle, turnFaceParsed.actorUnitId);
		const CompanionTacticalAuthorityCore::TacticalAuthorityDecision authority =
			tacticalAuthorityForActor(campaign, battle, actor, controlJson, sessionId);
		const bool liveActor = isCompanionMoveActor(actor, campaign);
		const std::set<int> &tacticalAiIds = battle->getCompanionTacticalAiSoldierIds();
		const CompanionTacticalAuthorityCore::TacticalAuthorityInput authorityInput =
			CompanionTacticalAuthorityCore::buildTacticalAuthorityInput(
				campaign != 0,
				tacticalAiIds,
				liveActor,
				turnFaceParsed.actorUnitId,
				controlJson,
				sessionId,
				campaign != 0 ? campaign->getCompanionCampaignId() : std::string(),
				battle->getCompanionTacticalBattleId());

		const Position target(turnFaceParsed.targetX, turnFaceParsed.targetY, turnFaceParsed.targetZ);
		const Position actorPos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		const int facingStepsEstimate = actor != 0
			? CompanionTuVisibilityCore::estimateDirectedFireFacingSteps(actor, target) : 0;

		CompanionCommandCore::TurnFaceValidationInput turnInput = {};
		fillBindingValidationInput(
			&turnInput,
			game,
			battle,
			battleInitialized,
			sessionId,
			turnFaceParsed.snapshotSha256,
			turnFaceParsed.sessionId,
			turnFaceParsed.turn,
			turnFaceParsed.stateVersion,
			turnFaceParsed.actorUnitId,
			liveActor,
			actor != 0 && !actor->isOut(),
			authority.aiCommandPermitted,
			CompanionTacticalAuthorityCore::isStaleRelayAiAfterCampaignHumanAssignment(
				authorityInput, controlJson, sessionId));
		turnInput.targetX = turnFaceParsed.targetX;
		turnInput.targetY = turnFaceParsed.targetY;
		turnInput.targetZ = turnFaceParsed.targetZ;
		turnInput.actorPosX = actorPos.x;
		turnInput.actorPosY = actorPos.y;
		turnInput.actorPosZ = actorPos.z;
		turnInput.mapSizeX = battle->getMapSizeX();
		turnInput.mapSizeY = battle->getMapSizeY();
		turnInput.mapSizeZ = battle->getMapSizeZ();
		turnInput.targetSameHorizontalAsActor =
			actor != 0 && target.x == actorPos.x && target.y == actorPos.y;
		turnInput.insufficientTuForTurn = actor != 0 && facingStepsEstimate > 0 &&
			(facingStepsEstimate > actor->getTimeUnits() ||
			 !game->checkReservedTU(actor, facingStepsEstimate, true));

		const CompanionCommandCore::MoveValidationResult turnVerdict =
			CompanionCommandCore::validateTurnFaceCommand(turnInput);
		if (!turnVerdict.accepted)
		{
			const CompanionTuVisibilityCore::TuAccountingFields turnTuReject = tuFieldsForInsufficientReject(
				actor, game, facingStepsEstimate, turnVerdict.rejectCode);
			rejectTurnFaceCommand(
				resultPath, turnFaceParsed, turnVerdict.rejectCode, turnVerdict.publicReason, inboxDigest,
				turnVerdict.rejectCode == "INSUFFICIENT_TU" ? &turnTuReject : 0);
			appendJournalEntry(journalPath, turnFaceParsed.commandId);
			logRejectOnce(turnFaceParsed.commandId, turnVerdict.rejectCode);
			maybeLogNotAiControlledReject(
				turnVerdict.rejectCode,
				turnFaceParsed.commandId,
				turnFaceParsed.actorUnitId,
				campaign,
				battle,
				controlJson,
				controlReadOk,
				sessionId);
			return;
		}

		logCommandDiagnostic("accepted command_id=" + turnFaceParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(turnFaceParsed.actorUnitId));

		const Position startPos = actorPos;
		const int tuBefore = actor != 0 ? actor->getTimeUnits() : 0;
		const int dirBefore = actor != 0 ? actor->getDirection() : 0;
		std::string rejectReason;
		int tuSpent = 0;
		int finalDirection = -1;
		if (!game->tryExecuteCompanionTurnFace(actor, target, &rejectReason, &tuSpent, &finalDirection))
		{
			rejectTurnFaceCommand(resultPath, turnFaceParsed, "TURN_FACE_START_FAILED", rejectReason, inboxDigest);
			appendJournalEntry(journalPath, turnFaceParsed.commandId);
			logRejectOnce(turnFaceParsed.commandId, "TURN_FACE_START_FAILED");
			return;
		}

		if (actor != 0 && (actor->getTimeUnits() != tuBefore - tuSpent ||
		                   actor->getDirection() != finalDirection))
		{
			logCommandDiagnostic("unexpected TURN_FACE outcome command_id=" + turnFaceParsed.commandId.substr(0, 8) +
				"... tuSpent=" + std::to_string(tuSpent) + " dir=" + std::to_string(finalDirection));
		}
		if (actor != 0 && actor->getPosition() != startPos)
		{
			rejectTurnFaceCommand(resultPath, turnFaceParsed, "TURN_FACE_START_FAILED",
				"Turn caused unexpected movement.", inboxDigest);
			appendJournalEntry(journalPath, turnFaceParsed.commandId);
			logRejectOnce(turnFaceParsed.commandId, "TURN_FACE_START_FAILED");
			return;
		}

		logTurnFaceStartedOnce(turnFaceParsed.commandId, turnFaceParsed.actorUnitId);
		const int tuAfter = actor != 0 ? actor->getTimeUnits() : 0;
		std::string resultSnapshotSha256 =
			snapshotSha256ForTerminalCommandResult(battle, CompanionCommandCore::CMD_COMPLETED);

		writeResultFile(resultPath, buildTurnFaceResultJson(turnFaceParsed, CompanionCommandCore::CMD_COMPLETED,
			std::string(), startPos, tuAfter, actor != 0 && actor->isKneeled(), resultSnapshotSha256, inboxDigest,
			tuSpent, finalDirection >= 0 ? finalDirection : dirBefore));
		CompanionRelayPublicationFreshnessCore::noteTacticalBattleMutation();
		logTerminalOnce(turnFaceParsed.commandId, CompanionCommandCore::CMD_COMPLETED);
		appendJournalEntry(journalPath, turnFaceParsed.commandId);
		return;
	}

	if (inboxCommandType == "KNEEL")
	{
		CompanionCommandCore::KneelCommandParsed kneelParsed = {};
		if (!CompanionCommandCore::parseKneelCommandJson(commandJson, &kneelParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectKneelCommand(resultPath, kneelParsed, kneelParsed.rejectCode, kneelParsed.rejectCode, inboxDigest);
			logRejectOnce(kneelParsed.commandId.empty() ? "unknown" : kneelParsed.commandId, kneelParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(kneelParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = kneelParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = kneelParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = kneelParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		BattleUnit *actor = findUnitById(battle, kneelParsed.actorUnitId);
		const CompanionTacticalAuthorityCore::TacticalAuthorityDecision authority =
			tacticalAuthorityForActor(campaign, battle, actor, controlJson, sessionId);
		const bool liveActor = isCompanionMoveActor(actor, campaign);
		const std::set<int> &tacticalAiIds = battle->getCompanionTacticalAiSoldierIds();
		const CompanionTacticalAuthorityCore::TacticalAuthorityInput authorityInput =
			CompanionTacticalAuthorityCore::buildTacticalAuthorityInput(
				campaign != 0,
				tacticalAiIds,
				liveActor,
				kneelParsed.actorUnitId,
				controlJson,
				sessionId,
				campaign != 0 ? campaign->getCompanionCampaignId() : std::string(),
				battle->getCompanionTacticalBattleId());

		CompanionCommandCore::KneelValidationInput kneelInput = {};
		fillBindingValidationInput(
			&kneelInput,
			game,
			battle,
			battleInitialized,
			sessionId,
			kneelParsed.snapshotSha256,
			kneelParsed.sessionId,
			kneelParsed.turn,
			kneelParsed.stateVersion,
			kneelParsed.actorUnitId,
			liveActor,
			actor != 0 && !actor->isOut(),
			authority.aiCommandPermitted,
			CompanionTacticalAuthorityCore::isStaleRelayAiAfterCampaignHumanAssignment(
				authorityInput, controlJson, sessionId));
		kneelInput.actorAlreadyKneeled = actor != 0 && actor->isKneeled();
		kneelInput.actorCanKneelPosture = actor != 0 && actor->getType() == "SOLDIER" && !actor->isFloating();
		kneelInput.insufficientTuForKneelDown = actor != 0 && kneelInput.actorCanKneelPosture &&
			!kneelInput.actorAlreadyKneeled && !game->checkReservedTU(actor, 4, true);

		const CompanionCommandCore::MoveValidationResult kneelVerdict =
			CompanionCommandCore::validateKneelCommand(kneelInput);
		if (!kneelVerdict.accepted)
		{
			const CompanionTuVisibilityCore::TuAccountingFields kneelTuReject = tuFieldsForInsufficientReject(
				actor, game, 4, kneelVerdict.rejectCode);
			rejectKneelCommand(
				resultPath, kneelParsed, kneelVerdict.rejectCode, kneelVerdict.publicReason, inboxDigest,
				kneelVerdict.rejectCode == "INSUFFICIENT_TU" ? &kneelTuReject : 0);
			appendJournalEntry(journalPath, kneelParsed.commandId);
			logRejectOnce(kneelParsed.commandId, kneelVerdict.rejectCode);
			maybeLogNotAiControlledReject(
				kneelVerdict.rejectCode,
				kneelParsed.commandId,
				kneelParsed.actorUnitId,
				campaign,
				battle,
				controlJson,
				controlReadOk,
				sessionId);
			return;
		}

		logCommandDiagnostic("accepted command_id=" + kneelParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(kneelParsed.actorUnitId));

		const Position startPos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		const int tuBefore = actor != 0 ? actor->getTimeUnits() : 0;
		std::string rejectReason;
		if (!game->tryExecuteCompanionKneelDown(actor, &rejectReason))
		{
			rejectKneelCommand(resultPath, kneelParsed, "KNEEL_START_FAILED", rejectReason, inboxDigest);
			appendJournalEntry(journalPath, kneelParsed.commandId);
			logRejectOnce(kneelParsed.commandId, "KNEEL_START_FAILED");
			return;
		}

		logKneelStartedOnce(kneelParsed.commandId, kneelParsed.actorUnitId);
		const int tuAfter = actor != 0 ? actor->getTimeUnits() : 0;
		if (tuBefore - tuAfter != 4)
		{
			logCommandDiagnostic("unexpected kneel TU delta command_id=" + kneelParsed.commandId.substr(0, 8) +
				"... before=" + std::to_string(tuBefore) + " after=" + std::to_string(tuAfter));
		}

		std::string resultSnapshotSha256 =
			snapshotSha256ForTerminalCommandResult(battle, CompanionCommandCore::CMD_COMPLETED);

		writeResultFile(resultPath, buildKneelResultJson(kneelParsed, CompanionCommandCore::CMD_COMPLETED, std::string(),
			startPos, tuAfter, actor != 0 && actor->isKneeled(), resultSnapshotSha256, inboxDigest));
		CompanionRelayPublicationFreshnessCore::noteTacticalBattleMutation();
		logTerminalOnce(kneelParsed.commandId, CompanionCommandCore::CMD_COMPLETED);
		appendJournalEntry(journalPath, kneelParsed.commandId);
		return;
	}

	if (inboxCommandType == "MC_KNEEL")
	{
		CompanionCommandCore::KneelCommandParsed mcKneelParsed = {};
		if (!CompanionCommandCore::parseMcKneelCommandJson(commandJson, &mcKneelParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectKneelCommand(resultPath, mcKneelParsed, mcKneelParsed.rejectCode, mcKneelParsed.rejectCode, inboxDigest);
			logRejectOnce(mcKneelParsed.commandId.empty() ? "unknown" : mcKneelParsed.commandId, mcKneelParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(mcKneelParsed.commandId);
		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = mcKneelParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = mcKneelParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = mcKneelParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		if (g_active.inFlight && g_active.commandId != mcKneelParsed.commandId)
		{
			rejectKneelCommand(resultPath, mcKneelParsed, "PRIOR_COMMAND_NON_TERMINAL",
				"A prior command is still executing.", inboxDigest);
			appendJournalEntry(journalPath, mcKneelParsed.commandId);
			logRejectOnce(mcKneelParsed.commandId, "PRIOR_COMMAND_NON_TERMINAL");
			return;
		}

		BattleUnit *actor = findUnitById(battle, mcKneelParsed.actorUnitId);
		CompanionTacticalMcHostileAuthorityCore::McRemoteAuthorityInput authority = {};
		fillMcRemoteAuthorityInput(
			&authority, game, battle, campaign, battleInitialized, controlJson, controlReadOk, sessionId,
			mcKneelParsed, actor);
		CompanionTacticalMcHostilePostureExecutionCore::McKneelValidationInput kneelInput = {};
		kneelInput.authority = authority;
		kneelInput.actorAlreadyKneeled = actor != 0 && actor->isKneeled();
		kneelInput.actorCanChangePosture =
			actor != 0 && !actor->isFloating() && actor->getType() == "SOLDIER";
		kneelInput.insufficientTuForKneelDown = actor != 0 && kneelInput.actorCanChangePosture &&
			!kneelInput.actorAlreadyKneeled && !game->checkReservedTU(actor, 4, true);

		const CompanionCommandCore::MoveValidationResult kneelVerdict =
			CompanionTacticalMcHostilePostureExecutionCore::validateMcKneelExecutionPreflight(kneelInput);
		if (!kneelVerdict.accepted)
		{
			const CompanionTuVisibilityCore::TuAccountingFields kneelTuReject = tuFieldsForInsufficientReject(
				actor, game, 4, kneelVerdict.rejectCode);
			rejectKneelCommand(
				resultPath, mcKneelParsed, kneelVerdict.rejectCode, kneelVerdict.publicReason, inboxDigest,
				kneelVerdict.rejectCode == "INSUFFICIENT_TU" ? &kneelTuReject : 0);
			appendJournalEntry(journalPath, mcKneelParsed.commandId);
			logRejectOnce(mcKneelParsed.commandId, kneelVerdict.rejectCode);
			return;
		}

		const Position startPos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		std::string rejectReason;
		if (!game->tryExecuteCompanionMcKneelDown(actor, &rejectReason))
		{
			rejectKneelCommand(resultPath, mcKneelParsed, "KNEEL_START_FAILED", rejectReason, inboxDigest);
			appendJournalEntry(journalPath, mcKneelParsed.commandId);
			logRejectOnce(mcKneelParsed.commandId, "KNEEL_START_FAILED");
			return;
		}

		logKneelStartedOnce(mcKneelParsed.commandId, mcKneelParsed.actorUnitId);
		const int tuAfter = actor != 0 ? actor->getTimeUnits() : 0;
		std::string resultSnapshotSha256 =
			snapshotSha256ForTerminalCommandResult(battle, CompanionCommandCore::CMD_COMPLETED);
		writeResultFile(resultPath, buildKneelResultJson(mcKneelParsed, CompanionCommandCore::CMD_COMPLETED, std::string(),
			startPos, tuAfter, actor != 0 && actor->isKneeled(), resultSnapshotSha256, inboxDigest));
		CompanionRelayPublicationFreshnessCore::noteTacticalBattleMutation();
		logTerminalOnce(mcKneelParsed.commandId, CompanionCommandCore::CMD_COMPLETED);
		appendJournalEntry(journalPath, mcKneelParsed.commandId);
		return;
	}

	if (inboxCommandType == "MC_STAND")
	{
		CompanionCommandCore::StandCommandParsed mcStandParsed = {};
		if (!CompanionCommandCore::parseMcStandCommandJson(commandJson, &mcStandParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectStandCommand(resultPath, mcStandParsed, mcStandParsed.rejectCode, mcStandParsed.rejectCode, inboxDigest);
			logRejectOnce(mcStandParsed.commandId.empty() ? "unknown" : mcStandParsed.commandId, mcStandParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(mcStandParsed.commandId);
		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = mcStandParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = mcStandParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = mcStandParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		if (g_active.inFlight && g_active.commandId != mcStandParsed.commandId)
		{
			rejectStandCommand(resultPath, mcStandParsed, "PRIOR_COMMAND_NON_TERMINAL",
				"A prior command is still executing.", inboxDigest);
			appendJournalEntry(journalPath, mcStandParsed.commandId);
			logRejectOnce(mcStandParsed.commandId, "PRIOR_COMMAND_NON_TERMINAL");
			return;
		}

		BattleUnit *actor = findUnitById(battle, mcStandParsed.actorUnitId);
		CompanionTacticalMcHostileAuthorityCore::McRemoteAuthorityInput authority = {};
		fillMcRemoteAuthorityInput(
			&authority, game, battle, campaign, battleInitialized, controlJson, controlReadOk, sessionId,
			mcStandParsed, actor);
		CompanionTacticalMcHostilePostureExecutionCore::McStandValidationInput standInput = {};
		standInput.authority = authority;
		standInput.actorKneeling = actor != 0 && actor->isKneeled();
		standInput.actorCanChangePosture =
			actor != 0 && !actor->isFloating() && actor->getType() == "SOLDIER";
		standInput.insufficientTuForStandUp = actor != 0 && standInput.actorCanChangePosture &&
			standInput.actorKneeling && !game->checkReservedTU(actor, 8, true);

		const CompanionCommandCore::MoveValidationResult standVerdict =
			CompanionTacticalMcHostilePostureExecutionCore::validateMcStandExecutionPreflight(standInput);
		if (!standVerdict.accepted)
		{
			const CompanionTuVisibilityCore::TuAccountingFields standTuReject = tuFieldsForInsufficientReject(
				actor, game, 8, standVerdict.rejectCode);
			rejectStandCommand(
				resultPath, mcStandParsed, standVerdict.rejectCode, standVerdict.publicReason, inboxDigest,
				standVerdict.rejectCode == "INSUFFICIENT_TU" ? &standTuReject : 0);
			appendJournalEntry(journalPath, mcStandParsed.commandId);
			logRejectOnce(mcStandParsed.commandId, standVerdict.rejectCode);
			return;
		}

		const Position startPos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		std::string rejectReason;
		if (!game->tryExecuteCompanionMcStandUp(actor, &rejectReason))
		{
			rejectStandCommand(resultPath, mcStandParsed, "STAND_START_FAILED", rejectReason, inboxDigest);
			appendJournalEntry(journalPath, mcStandParsed.commandId);
			logRejectOnce(mcStandParsed.commandId, "STAND_START_FAILED");
			return;
		}

		logStandStartedOnce(mcStandParsed.commandId, mcStandParsed.actorUnitId);
		const int tuAfter = actor != 0 ? actor->getTimeUnits() : 0;
		std::string resultSnapshotSha256 =
			snapshotSha256ForTerminalCommandResult(battle, CompanionCommandCore::CMD_COMPLETED);
		writeResultFile(resultPath, buildKneelResultJson(mcStandParsed, CompanionCommandCore::CMD_COMPLETED, std::string(),
			startPos, tuAfter, actor != 0 && actor->isKneeled(), resultSnapshotSha256, inboxDigest));
		CompanionRelayPublicationFreshnessCore::noteTacticalBattleMutation();
		logTerminalOnce(mcStandParsed.commandId, CompanionCommandCore::CMD_COMPLETED);
		appendJournalEntry(journalPath, mcStandParsed.commandId);
		return;
	}

	if (inboxCommandType == "MC_TURN_FACE")
	{
		CompanionCommandCore::TurnFaceCommandParsed mcTurnParsed = {};
		if (!CompanionCommandCore::parseMcTurnFaceCommandJson(commandJson, &mcTurnParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectTurnFaceCommand(resultPath, mcTurnParsed, mcTurnParsed.rejectCode, mcTurnParsed.rejectCode, inboxDigest);
			logRejectOnce(mcTurnParsed.commandId.empty() ? "unknown" : mcTurnParsed.commandId, mcTurnParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(mcTurnParsed.commandId);
		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = mcTurnParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = mcTurnParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = mcTurnParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		if (g_active.inFlight && g_active.commandId != mcTurnParsed.commandId)
		{
			rejectTurnFaceCommand(resultPath, mcTurnParsed, "PRIOR_COMMAND_NON_TERMINAL",
				"A prior command is still executing.", inboxDigest);
			appendJournalEntry(journalPath, mcTurnParsed.commandId);
			logRejectOnce(mcTurnParsed.commandId, "PRIOR_COMMAND_NON_TERMINAL");
			return;
		}

		BattleUnit *actor = findUnitById(battle, mcTurnParsed.actorUnitId);
		const Position target(mcTurnParsed.targetX, mcTurnParsed.targetY, mcTurnParsed.targetZ);
		const Position actorPos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		const int facingStepsEstimate = actor != 0
			? CompanionTuVisibilityCore::estimateDirectedFireFacingSteps(actor, target) : 0;

		CompanionTacticalMcHostileAuthorityCore::McRemoteAuthorityInput authority = {};
		fillMcRemoteAuthorityInput(
			&authority, game, battle, campaign, battleInitialized, controlJson, controlReadOk, sessionId,
			mcTurnParsed, actor);
		CompanionTacticalMcHostilePostureExecutionCore::McTurnFaceValidationInput turnInput = {};
		turnInput.authority = authority;
		turnInput.targetX = mcTurnParsed.targetX;
		turnInput.targetY = mcTurnParsed.targetY;
		turnInput.targetZ = mcTurnParsed.targetZ;
		turnInput.mapSizeX = battle->getMapSizeX();
		turnInput.mapSizeY = battle->getMapSizeY();
		turnInput.mapSizeZ = battle->getMapSizeZ();
		turnInput.targetSameHorizontalAsActor =
			actor != 0 && target.x == actorPos.x && target.y == actorPos.y;
		turnInput.insufficientTuForTurn = actor != 0 && facingStepsEstimate > 0 &&
			(facingStepsEstimate > actor->getTimeUnits() ||
			 !game->checkReservedTU(actor, facingStepsEstimate, true));

		const CompanionCommandCore::MoveValidationResult turnVerdict =
			CompanionTacticalMcHostilePostureExecutionCore::validateMcTurnFaceExecutionPreflight(turnInput);
		if (!turnVerdict.accepted)
		{
			const CompanionTuVisibilityCore::TuAccountingFields turnTuReject = tuFieldsForInsufficientReject(
				actor, game, facingStepsEstimate, turnVerdict.rejectCode);
			rejectTurnFaceCommand(
				resultPath, mcTurnParsed, turnVerdict.rejectCode, turnVerdict.publicReason, inboxDigest,
				turnVerdict.rejectCode == "INSUFFICIENT_TU" ? &turnTuReject : 0);
			appendJournalEntry(journalPath, mcTurnParsed.commandId);
			logRejectOnce(mcTurnParsed.commandId, turnVerdict.rejectCode);
			return;
		}

		const Position startPos = actorPos;
		const int dirBefore = actor != 0 ? actor->getDirection() : 0;
		std::string rejectReason;
		int tuSpent = 0;
		int finalDirection = -1;
		if (!game->tryExecuteCompanionMcTurnFace(actor, target, &rejectReason, &tuSpent, &finalDirection))
		{
			rejectTurnFaceCommand(resultPath, mcTurnParsed, "TURN_FACE_START_FAILED", rejectReason, inboxDigest);
			appendJournalEntry(journalPath, mcTurnParsed.commandId);
			logRejectOnce(mcTurnParsed.commandId, "TURN_FACE_START_FAILED");
			return;
		}
		if (actor != 0 && actor->getPosition() != startPos)
		{
			rejectTurnFaceCommand(resultPath, mcTurnParsed, "TURN_FACE_START_FAILED",
				"Turn caused unexpected movement.", inboxDigest);
			appendJournalEntry(journalPath, mcTurnParsed.commandId);
			logRejectOnce(mcTurnParsed.commandId, "TURN_FACE_START_FAILED");
			return;
		}

		logTurnFaceStartedOnce(mcTurnParsed.commandId, mcTurnParsed.actorUnitId);
		const int tuAfter = actor != 0 ? actor->getTimeUnits() : 0;
		std::string resultSnapshotSha256 =
			snapshotSha256ForTerminalCommandResult(battle, CompanionCommandCore::CMD_COMPLETED);
		writeResultFile(resultPath, buildTurnFaceResultJson(mcTurnParsed, CompanionCommandCore::CMD_COMPLETED,
			std::string(), startPos, tuAfter, actor != 0 && actor->isKneeled(), resultSnapshotSha256, inboxDigest,
			tuSpent, finalDirection >= 0 ? finalDirection : dirBefore));
		CompanionRelayPublicationFreshnessCore::noteTacticalBattleMutation();
		logTerminalOnce(mcTurnParsed.commandId, CompanionCommandCore::CMD_COMPLETED);
		appendJournalEntry(journalPath, mcTurnParsed.commandId);
		return;
	}

	if (inboxCommandType == "HWP_TURN")
	{
		if (!CompanionTacticalHwpAuthorityCore::hwpTurnRelayExecutionSupported())
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			CompanionCommandCore::HwpTurnCommandParsed unsupported = {};
			unsupported.rejectCode = "HWP_EXECUTION_NOT_SUPPORTED";
			unsupported.commandType = "HWP_TURN";
			CompanionJsonLite::extractJsonStringField(commandJson, "command_id", &unsupported.commandId);
			rejectHwpTurnCommand(resultPath, unsupported, "HWP_EXECUTION_NOT_SUPPORTED",
				"HWP_TURN relay execution is not enabled.", inboxDigest, Position(0, 0, 0), 0, -1);
			logRejectOnce(unsupported.commandId.empty() ? "unknown" : unsupported.commandId,
				"HWP_EXECUTION_NOT_SUPPORTED");
			return;
		}

		CompanionCommandCore::HwpTurnCommandParsed hwpTurnParsed = {};
		if (!CompanionCommandCore::parseHwpTurnCommandJson(commandJson, &hwpTurnParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectHwpTurnCommand(resultPath, hwpTurnParsed, hwpTurnParsed.rejectCode, hwpTurnParsed.rejectCode,
				inboxDigest, Position(0, 0, 0), 0, -1);
			logRejectOnce(hwpTurnParsed.commandId.empty() ? "unknown" : hwpTurnParsed.commandId, hwpTurnParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(hwpTurnParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = hwpTurnParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = hwpTurnParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = hwpTurnParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		if (g_active.inFlight && g_active.commandId != hwpTurnParsed.commandId)
		{
			rejectHwpTurnCommand(resultPath, hwpTurnParsed, "PRIOR_COMMAND_NON_TERMINAL",
				"A prior command is still executing.", inboxDigest, Position(0, 0, 0), 0, -1);
			appendJournalEntry(journalPath, hwpTurnParsed.commandId);
			logRejectOnce(hwpTurnParsed.commandId, "PRIOR_COMMAND_NON_TERMINAL");
			return;
		}

		BattleUnit *actor = findUnitById(battle, hwpTurnParsed.actorUnitId);
		const Position target(hwpTurnParsed.targetX, hwpTurnParsed.targetY, hwpTurnParsed.targetZ);
		const Position actorPos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		const bool turnPartIsTurret = hwpTurnParsed.turnPart == "turret";
		const CompanionHwpTurnExecutionCore::HwpTurnPart turnPart = turnPartIsTurret
			? CompanionHwpTurnExecutionCore::HwpTurnPart::Turret
			: CompanionHwpTurnExecutionCore::HwpTurnPart::Body;
		const int facingStepsEstimate = actor != 0
			? CompanionHwpTurnExecutionCore::estimateTurnSteps(actor, target, turnPart) : 0;

		CompanionTacticalHwpAuthorityCore::HwpTurnValidationInput turnInput = {};
		fillHwpRemoteAuthorityInput(
			&turnInput.authority,
			game,
			battle,
			campaign,
			battleInitialized,
			controlJson,
			controlReadOk,
			sessionId,
			hwpTurnParsed,
			actor);
		turnInput.contract.targetX = hwpTurnParsed.targetX;
		turnInput.contract.targetY = hwpTurnParsed.targetY;
		turnInput.contract.targetZ = hwpTurnParsed.targetZ;
		turnInput.contract.mapSizeX = battle->getMapSizeX();
		turnInput.contract.mapSizeY = battle->getMapSizeY();
		turnInput.contract.mapSizeZ = battle->getMapSizeZ();
		turnInput.contract.targetSameHorizontalAsActor =
			actor != 0 && target.x == actorPos.x && target.y == actorPos.y;
		turnInput.contract.turnPartIsTurret = turnPartIsTurret;
		turnInput.contract.strafeDisabledForTurret = turnPartIsTurret && !Options::strafe;
		turnInput.contract.actorHasNoTurret = actor != 0 && actor->getTurretType() < 0;
		turnInput.contract.insufficientTuForTurn = actor != 0 && facingStepsEstimate > 0 &&
			(facingStepsEstimate > actor->getTimeUnits() ||
			 !game->checkReservedTU(actor, facingStepsEstimate, true));

		const CompanionCommandCore::MoveValidationResult verdict =
			CompanionTacticalHwpAuthorityCore::validateHwpTurnExecutionPreflight(turnInput);
		if (!verdict.accepted)
		{
			const CompanionTuVisibilityCore::TuAccountingFields turnTuReject = tuFieldsForInsufficientReject(
				actor, game, facingStepsEstimate, verdict.rejectCode);
			rejectHwpTurnCommand(
				resultPath, hwpTurnParsed, verdict.rejectCode, verdict.publicReason, inboxDigest,
				actorPos, actor, -1,
				verdict.rejectCode == "INSUFFICIENT_TU" ? &turnTuReject : 0);
			appendJournalEntry(journalPath, hwpTurnParsed.commandId);
			logRejectOnce(hwpTurnParsed.commandId, verdict.rejectCode);
			return;
		}

		logCommandDiagnostic("accepted HWP_TURN command_id=" + hwpTurnParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(hwpTurnParsed.actorUnitId) + " part=" + hwpTurnParsed.turnPart);

		const Position startPos = actorPos;
		const int tuBefore = actor != 0 ? actor->getTimeUnits() : 0;
		std::string rejectReason;
		int tuSpent = 0;
		int finalDirection = -1;
		int finalTurretDirection = -1;
		if (!game->tryExecuteCompanionHwpTurn(
			actor, target, turnPartIsTurret, &rejectReason, &tuSpent, &finalDirection, &finalTurretDirection))
		{
			const int tuSpentObserved = actor != 0 ? tuBefore - actor->getTimeUnits() : -1;
			rejectHwpTurnCommand(resultPath, hwpTurnParsed, "HWP_TURN_START_FAILED", rejectReason, inboxDigest,
				startPos, actor, tuSpentObserved >= 0 ? tuSpentObserved : -1);
			appendJournalEntry(journalPath, hwpTurnParsed.commandId);
			logRejectOnce(hwpTurnParsed.commandId, "HWP_TURN_START_FAILED");
			return;
		}

		if (actor != 0 && actor->getPosition() != startPos)
		{
			const int tuSpentObserved = tuBefore - actor->getTimeUnits();
			rejectHwpTurnCommand(resultPath, hwpTurnParsed, "HWP_TURN_START_FAILED",
				"Turn caused unexpected movement.", inboxDigest, startPos, actor, tuSpentObserved);
			appendJournalEntry(journalPath, hwpTurnParsed.commandId);
			logRejectOnce(hwpTurnParsed.commandId, "HWP_TURN_START_FAILED");
			return;
		}

		const int tuAfter = actor != 0 ? actor->getTimeUnits() : 0;
		std::string resultSnapshotSha256 =
			snapshotSha256ForTerminalCommandResult(battle, CompanionCommandCore::CMD_COMPLETED);
		writeResultFile(resultPath, buildHwpTurnResultJson(hwpTurnParsed, CompanionCommandCore::CMD_COMPLETED,
			std::string(), startPos, actor, tuSpent, resultSnapshotSha256, inboxDigest));
		CompanionRelayPublicationFreshnessCore::noteTacticalBattleMutation();
		logTerminalOnce(hwpTurnParsed.commandId, CompanionCommandCore::CMD_COMPLETED);
		appendJournalEntry(journalPath, hwpTurnParsed.commandId);
		return;
	}

	if (inboxCommandType == "HWP_FIRE")
	{
		if (!CompanionTacticalHwpAuthorityCore::hwpFireRelayExecutionSupported())
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			CompanionCommandCore::HwpFireCommandParsed unsupported = {};
			unsupported.rejectCode = "HWP_EXECUTION_NOT_SUPPORTED";
			unsupported.commandType = "HWP_FIRE";
			CompanionJsonLite::extractJsonStringField(commandJson, "command_id", &unsupported.commandId);
			rejectHwpFireCommand(resultPath, unsupported, "HWP_EXECUTION_NOT_SUPPORTED",
				"HWP_FIRE relay execution is not enabled.", inboxDigest, Position(0, 0, 0), 0, 0, -1);
			logRejectOnce(unsupported.commandId.empty() ? "unknown" : unsupported.commandId,
				"HWP_EXECUTION_NOT_SUPPORTED");
			return;
		}

		CompanionCommandCore::HwpFireCommandParsed hwpFireParsed = {};
		if (!CompanionCommandCore::parseHwpFireCommandJson(commandJson, &hwpFireParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectHwpFireCommand(resultPath, hwpFireParsed, hwpFireParsed.rejectCode, hwpFireParsed.rejectCode,
				inboxDigest, Position(0, 0, 0), 0, 0, -1);
			logRejectOnce(hwpFireParsed.commandId.empty() ? "unknown" : hwpFireParsed.commandId, hwpFireParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(hwpFireParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = hwpFireParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = hwpFireParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = hwpFireParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		if (g_active.inFlight && g_active.commandId != hwpFireParsed.commandId)
		{
			rejectHwpFireCommand(resultPath, hwpFireParsed, "PRIOR_COMMAND_NON_TERMINAL",
				"A prior command is still executing.", inboxDigest, Position(0, 0, 0), 0, 0, -1);
			appendJournalEntry(journalPath, hwpFireParsed.commandId);
			logRejectOnce(hwpFireParsed.commandId, "PRIOR_COMMAND_NON_TERMINAL");
			return;
		}

		BattleUnit *actor = findUnitById(battle, hwpFireParsed.actorUnitId);
		const Position target(hwpFireParsed.targetX, hwpFireParsed.targetY, hwpFireParsed.targetZ);
		const Position actorPos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);

		CompanionTacticalHwpAuthorityCore::HwpFireValidationInput fireInput = {};
		fillHwpRemoteAuthorityInput(
			&fireInput.authority,
			game,
			battle,
			campaign,
			battleInitialized,
			controlJson,
			controlReadOk,
			sessionId,
			hwpFireParsed,
			actor);
		const CompanionCommandCore::MoveValidationResult contractVerdict =
			CompanionHwpFireExecutionCore::buildHwpFireContractValidation(
				game, actor, target, hwpFireParsed.fireMode, hwpFireParsed.weaponBattleItemId);
		const CompanionCommandCore::MoveValidationResult authorityVerdict =
			CompanionTacticalHwpAuthorityCore::evaluateHwpRemoteCommandAuthority(fireInput.authority);
		if (!contractVerdict.accepted)
		{
			rejectHwpFireCommand(resultPath, hwpFireParsed, contractVerdict.rejectCode, contractVerdict.publicReason,
				inboxDigest, actorPos, actor,
				CompanionHwpFireExecutionCore::findBattleItemOnActorById(
					actor, hwpFireParsed.weaponBattleItemId),
				actor != 0 ? actor->getTimeUnits() : -1);
			appendJournalEntry(journalPath, hwpFireParsed.commandId);
			logRejectOnce(hwpFireParsed.commandId, contractVerdict.rejectCode);
			return;
		}
		if (!authorityVerdict.accepted)
		{
			rejectHwpFireCommand(resultPath, hwpFireParsed, authorityVerdict.rejectCode, authorityVerdict.publicReason,
				inboxDigest, actorPos, actor,
				CompanionHwpFireExecutionCore::findBattleItemOnActorById(
					actor, hwpFireParsed.weaponBattleItemId),
				actor != 0 ? actor->getTimeUnits() : -1);
			appendJournalEntry(journalPath, hwpFireParsed.commandId);
			logRejectOnce(hwpFireParsed.commandId, authorityVerdict.rejectCode);
			return;
		}

		std::string preflightReject;
		int facingSteps = -1;
		if (!CompanionHwpFireExecutionCore::preflightHwpFire(
				game, actor, target, hwpFireParsed.fireMode, hwpFireParsed.weaponBattleItemId,
				&preflightReject, &facingSteps))
		{
			rejectHwpFireCommand(resultPath, hwpFireParsed, "HWP_FIRE_PREFLIGHT_FAILED", preflightReject, inboxDigest,
				actorPos, actor,
				CompanionHwpFireExecutionCore::findBattleItemOnActorById(
					actor, hwpFireParsed.weaponBattleItemId),
				actor != 0 ? actor->getTimeUnits() : -1);
			appendJournalEntry(journalPath, hwpFireParsed.commandId);
			logRejectOnce(hwpFireParsed.commandId, "HWP_FIRE_PREFLIGHT_FAILED");
			return;
		}

		logCommandDiagnostic("accepted HWP_FIRE command_id=" + hwpFireParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(hwpFireParsed.actorUnitId) + " mode=" + hwpFireParsed.fireMode);

		BattleItem *weapon = CompanionHwpFireExecutionCore::findBattleItemOnActorById(
			actor, hwpFireParsed.weaponBattleItemId);
		const BattleActionType actionType = hwpFireParsed.fireMode == "aimed" ? BA_AIMEDSHOT : BA_SNAPSHOT;
		const int preAcceptFireTu = actor != 0 && weapon != 0 ? actor->getActionTUs(actionType, weapon) : -1;
		const int ammoAtAcceptance = weapon != 0 && weapon->needsAmmo() && weapon->getAmmoItem() != 0
			? weapon->getAmmoItem()->getAmmoQuantity() : -1;

		beginInFlightCommand();
		g_active.kind = ActiveCommand::KIND_HWP_FIRE;
		g_active.commandId = hwpFireParsed.commandId;
		g_active.inboxDigest = inboxDigest;
		g_active.hwpFireParsed = hwpFireParsed;
		g_active.hwpFireAuthority = fireInput.authority;
		g_active.hwpFireWeaponAtAcceptance = weapon;
		g_active.hwpFireAmmoAtAcceptance = ammoAtAcceptance;
		g_active.startPos = actorPos;
		g_active.snapProjectileLaunched = false;
		g_active.snapActionResult.clear();
		g_active.tuAtAcceptance = actor != 0 ? actor->getTimeUnits() : -1;
		g_active.directedFireTuCost = preAcceptFireTu;
		g_active.directedFireFacingStepsEstimate = facingSteps;

		CompanionHwpFireExecutionCore::HwpFireStartOutcome startOutcome = {};
		std::string startReject;
		if (!CompanionHwpFireExecutionCore::tryStartHwpFire(
				game, actor, target, hwpFireParsed.fireMode, hwpFireParsed.weaponBattleItemId,
				&startReject, &startOutcome))
		{
			g_active.inFlight = false;
			g_active.kind = ActiveCommand::KIND_NONE;
			rejectHwpFireCommand(resultPath, hwpFireParsed, "HWP_FIRE_START_FAILED", startReject, inboxDigest,
				actorPos, actor, weapon, g_active.tuAtAcceptance);
			appendJournalEntry(journalPath, hwpFireParsed.commandId);
			logRejectOnce(hwpFireParsed.commandId, "HWP_FIRE_START_FAILED");
			return;
		}

		beginInFlightCommand();
		g_active.kind = ActiveCommand::KIND_HWP_FIRE;

		logHwpFireStartedOnce(hwpFireParsed.commandId, hwpFireParsed.actorUnitId, hwpFireParsed.fireMode);
		CompanionTuVisibilityCore::TuAccountingFields acceptTu;
		acceptTu.timeUnitsAtAcceptance = g_active.tuAtAcceptance;
		acceptTu.actionTuCost = g_active.directedFireTuCost;
		acceptTu.facingTuStepsEstimated = g_active.directedFireFacingStepsEstimate;
		if (g_active.directedFireFacingStepsEstimate >= 0)
		{
			acceptTu.facingTuEstimate = g_active.directedFireFacingStepsEstimate;
		}
		acceptTu.observationNote =
			"Post-acceptance turret facing spends up to facing_tu_steps_estimated before projectile init.";
		std::string executingJson = buildHwpFireResultJson(
			hwpFireParsed,
			CompanionCommandCore::CMD_EXECUTING,
			std::string(),
			g_active.startPos,
			actor,
			weapon,
			ammoAtAcceptance,
			g_active.tuAtAcceptance,
			false,
			g_lastSnapshotSha256,
			inboxDigest);
		executingJson = applyResultJsonExtensions(executingJson, CompanionCommandCore::CMD_EXECUTING, std::string(), &acceptTu);
		writeResultFile(resultPath, executingJson);
		appendJournalEntry(journalPath, hwpFireParsed.commandId);
		return;
	}

	if (inboxCommandType == "HWP_GUIDED_LAUNCH")
	{
		if (!CompanionTacticalHwpAuthorityCore::hwpGuidedLaunchRelayExecutionSupported())
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			CompanionCommandCore::HwpGuidedLaunchCommandParsed unsupported = {};
			unsupported.rejectCode = "HWP_EXECUTION_NOT_SUPPORTED";
			unsupported.commandType = "HWP_GUIDED_LAUNCH";
			CompanionJsonLite::extractJsonStringField(commandJson, "command_id", &unsupported.commandId);
			rejectHwpGuidedLaunchCommand(resultPath, unsupported, "HWP_EXECUTION_NOT_SUPPORTED",
				"HWP_GUIDED_LAUNCH relay execution is not enabled.", inboxDigest, Position(0, 0, 0), 0, 0, -1);
			logRejectOnce(unsupported.commandId.empty() ? "unknown" : unsupported.commandId,
				"HWP_EXECUTION_NOT_SUPPORTED");
			return;
		}

		CompanionCommandCore::HwpGuidedLaunchCommandParsed hwpGuidedParsed = {};
		if (!CompanionCommandCore::parseHwpGuidedLaunchCommandJson(commandJson, &hwpGuidedParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectHwpGuidedLaunchCommand(resultPath, hwpGuidedParsed, hwpGuidedParsed.rejectCode, hwpGuidedParsed.rejectCode,
				inboxDigest, Position(0, 0, 0), 0, 0, -1);
			logRejectOnce(hwpGuidedParsed.commandId.empty() ? "unknown" : hwpGuidedParsed.commandId,
				hwpGuidedParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(hwpGuidedParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = hwpGuidedParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = hwpGuidedParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = hwpGuidedParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		if (g_active.inFlight && g_active.commandId != hwpGuidedParsed.commandId)
		{
			rejectHwpGuidedLaunchCommand(resultPath, hwpGuidedParsed, "PRIOR_COMMAND_NON_TERMINAL",
				"A prior command is still executing.", inboxDigest, Position(0, 0, 0), 0, 0, -1);
			appendJournalEntry(journalPath, hwpGuidedParsed.commandId);
			logRejectOnce(hwpGuidedParsed.commandId, "PRIOR_COMMAND_NON_TERMINAL");
			return;
		}

		BattleUnit *actor = findUnitById(battle, hwpGuidedParsed.actorUnitId);
		const Position actorPos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);

		CompanionTacticalHwpAuthorityCore::HwpGuidedLaunchValidationInput guidedInput = {};
		fillHwpRemoteAuthorityInput(
			&guidedInput.authority,
			game,
			battle,
			campaign,
			battleInitialized,
			controlJson,
			controlReadOk,
			sessionId,
			hwpGuidedParsed,
			actor);
		const CompanionCommandCore::MoveValidationResult contractVerdict =
			CompanionHwpGuidedLaunchExecutionCore::buildHwpGuidedLaunchContractValidation(
				game, actor, hwpGuidedParsed.waypoints, hwpGuidedParsed.weaponBattleItemId);
		const CompanionCommandCore::MoveValidationResult authorityVerdict =
			CompanionTacticalHwpAuthorityCore::evaluateHwpRemoteCommandAuthority(guidedInput.authority);
		if (!contractVerdict.accepted)
		{
			rejectHwpGuidedLaunchCommand(resultPath, hwpGuidedParsed, contractVerdict.rejectCode,
				contractVerdict.publicReason, inboxDigest, actorPos, actor,
				CompanionHwpFireExecutionCore::findBattleItemOnActorById(
					actor, hwpGuidedParsed.weaponBattleItemId),
				actor != 0 ? actor->getTimeUnits() : -1);
			appendJournalEntry(journalPath, hwpGuidedParsed.commandId);
			logRejectOnce(hwpGuidedParsed.commandId, contractVerdict.rejectCode);
			return;
		}
		if (!authorityVerdict.accepted)
		{
			rejectHwpGuidedLaunchCommand(resultPath, hwpGuidedParsed, authorityVerdict.rejectCode,
				authorityVerdict.publicReason, inboxDigest, actorPos, actor,
				CompanionHwpFireExecutionCore::findBattleItemOnActorById(
					actor, hwpGuidedParsed.weaponBattleItemId),
				actor != 0 ? actor->getTimeUnits() : -1);
			appendJournalEntry(journalPath, hwpGuidedParsed.commandId);
			logRejectOnce(hwpGuidedParsed.commandId, authorityVerdict.rejectCode);
			return;
		}

		std::string preflightReject;
		if (!CompanionHwpGuidedLaunchExecutionCore::preflightHwpGuidedLaunch(
				game, actor, hwpGuidedParsed.waypoints, hwpGuidedParsed.weaponBattleItemId, &preflightReject))
		{
			rejectHwpGuidedLaunchCommand(resultPath, hwpGuidedParsed, "HWP_GUIDED_LAUNCH_PREFLIGHT_FAILED",
				preflightReject, inboxDigest, actorPos, actor,
				CompanionHwpFireExecutionCore::findBattleItemOnActorById(
					actor, hwpGuidedParsed.weaponBattleItemId),
				actor != 0 ? actor->getTimeUnits() : -1);
			appendJournalEntry(journalPath, hwpGuidedParsed.commandId);
			logRejectOnce(hwpGuidedParsed.commandId, "HWP_GUIDED_LAUNCH_PREFLIGHT_FAILED");
			return;
		}

		BattleItem *weapon = CompanionHwpFireExecutionCore::findBattleItemOnActorById(
			actor, hwpGuidedParsed.weaponBattleItemId);
		const int launchTu = actor != 0 && weapon != 0 ? actor->getActionTUs(BA_LAUNCH, weapon) : -1;
		const int ammoAtAcceptance = weapon != 0 && weapon->needsAmmo() && weapon->getAmmoItem() != 0
			? weapon->getAmmoItem()->getAmmoQuantity() : -1;

		beginInFlightCommand();
		g_active.kind = ActiveCommand::KIND_HWP_GUIDED_LAUNCH;
		g_active.commandId = hwpGuidedParsed.commandId;
		g_active.inboxDigest = inboxDigest;
		g_active.hwpGuidedLaunchParsed = hwpGuidedParsed;
		g_active.hwpGuidedLaunchAuthority = guidedInput.authority;
		g_active.hwpGuidedLaunchWeaponAtAcceptance = weapon;
		g_active.hwpGuidedLaunchAmmoAtAcceptance = ammoAtAcceptance;
		g_active.startPos = actorPos;
		g_active.snapProjectileLaunched = false;
		g_active.snapActionResult.clear();
		g_active.tuAtAcceptance = actor != 0 ? actor->getTimeUnits() : -1;
		g_active.directedFireTuCost = launchTu;

		CompanionHwpGuidedLaunchExecutionCore::HwpGuidedLaunchStartOutcome startOutcome = {};
		std::string startReject;
		if (!CompanionHwpGuidedLaunchExecutionCore::tryStartHwpGuidedLaunch(
				game, actor, hwpGuidedParsed.waypoints, hwpGuidedParsed.weaponBattleItemId,
				&startReject, &startOutcome))
		{
			g_active.inFlight = false;
			g_active.kind = ActiveCommand::KIND_NONE;
			rejectHwpGuidedLaunchCommand(resultPath, hwpGuidedParsed, "HWP_GUIDED_LAUNCH_START_FAILED",
				startReject, inboxDigest, actorPos, actor, weapon, g_active.tuAtAcceptance);
			appendJournalEntry(journalPath, hwpGuidedParsed.commandId);
			logRejectOnce(hwpGuidedParsed.commandId, "HWP_GUIDED_LAUNCH_START_FAILED");
			return;
		}

		beginInFlightCommand();
		g_active.kind = ActiveCommand::KIND_HWP_GUIDED_LAUNCH;

		const std::string executingJson = buildHwpGuidedLaunchResultJson(
			hwpGuidedParsed,
			CompanionCommandCore::CMD_EXECUTING,
			std::string(),
			g_active.startPos,
			actor,
			weapon,
			ammoAtAcceptance,
			g_active.tuAtAcceptance,
			false,
			g_lastSnapshotSha256,
			inboxDigest);
		writeResultFile(resultPath, executingJson);
		appendJournalEntry(journalPath, hwpGuidedParsed.commandId);
		return;
	}

#include "CompanionMcEquipmentInboxHandlers.inc"
#include "CompanionMcEquipmentInboxHandlers2.inc"

	if (inboxCommandType == "MC_SNAP_SHOT" || inboxCommandType == "MC_AUTO_SHOT" || inboxCommandType == "MC_AIMED_SHOT")
	{
		if (!CompanionTacticalMcHostileFireExecutionCore::mcFireRelayExecutionSupported())
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			CompanionCommandCore::SnapShotCommandParsed unsupported = {};
			unsupported.rejectCode = "MC_EXECUTION_NOT_SUPPORTED";
			unsupported.commandType = inboxCommandType;
			CompanionJsonLite::extractJsonStringField(commandJson, "command_id", &unsupported.commandId);
			rejectSnapShotCommand(resultPath, unsupported, "MC_EXECUTION_NOT_SUPPORTED",
				"MC hostile fire relay execution is not enabled.", inboxDigest);
			logRejectOnce(unsupported.commandId.empty() ? "unknown" : unsupported.commandId,
				"MC_EXECUTION_NOT_SUPPORTED");
			return;
		}

		CompanionCommandCore::SnapShotCommandParsed mcFireParsed = {};
		const bool mcFireParsedOk = inboxCommandType == "MC_AUTO_SHOT"
			? CompanionCommandCore::parseMcAutoShotCommandJson(commandJson, &mcFireParsed)
			: inboxCommandType == "MC_AIMED_SHOT"
				? CompanionCommandCore::parseMcAimedShotCommandJson(commandJson, &mcFireParsed)
				: CompanionCommandCore::parseMcSnapShotCommandJson(commandJson, &mcFireParsed);
		if (!mcFireParsedOk)
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectSnapShotCommand(resultPath, mcFireParsed, mcFireParsed.rejectCode, mcFireParsed.rejectCode, inboxDigest);
			logRejectOnce(mcFireParsed.commandId.empty() ? "unknown" : mcFireParsed.commandId, mcFireParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(mcFireParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = mcFireParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = mcFireParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = mcFireParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		if (g_active.inFlight && g_active.commandId != mcFireParsed.commandId)
		{
			rejectSnapShotCommand(resultPath, mcFireParsed, "PRIOR_COMMAND_NON_TERMINAL",
				"A prior command is still executing.", inboxDigest);
			appendJournalEntry(journalPath, mcFireParsed.commandId);
			logRejectOnce(mcFireParsed.commandId, "PRIOR_COMMAND_NON_TERMINAL");
			return;
		}

		BattleUnit *actor = findUnitById(battle, mcFireParsed.actorUnitId);
		CompanionTacticalMcHostileFireExecutionCore::McDirectedFireValidationInput fireInput = {};
		fillMcRemoteAuthorityInput(
			&fireInput.authority, game, battle, campaign, battleInitialized, controlJson, controlReadOk, sessionId,
			mcFireParsed, actor);
		fireInput.contract = CompanionTacticalMcHostileFireExecutionCore::buildMcDirectedFireContractInput(
			game, battle, actor, mcFireParsed);
		const CompanionCommandCore::MoveValidationResult fireVerdict =
			CompanionTacticalMcHostileFireExecutionCore::validateMcDirectedFireExecutionPreflight(
				fireInput,
				mcFireUnsupportedModeReason(inboxCommandType),
				mcFireInsufficientTuReason(inboxCommandType));
		if (!fireVerdict.accepted)
		{
			BattleItem *preflightWeapon = actor != 0 ? actor->getItem(mcFireParsed.activeHand) : 0;
			const BattleActionType preflightAction = battleActionTypeForDirectedFireKind(
				directedFireKindForCommandType(inboxCommandType));
			const int preflightFireTu = actor != 0 && preflightWeapon != 0
				? actor->getActionTUs(preflightAction, preflightWeapon)
				: -1;
			const CompanionTuVisibilityCore::TuAccountingFields tuReject = tuFieldsForInsufficientReject(
				actor, game, preflightFireTu, fireVerdict.rejectCode);
			rejectSnapShotCommand(
				resultPath, mcFireParsed, fireVerdict.rejectCode, fireVerdict.publicReason, inboxDigest,
				fireVerdict.rejectCode == "INSUFFICIENT_TU" ? &tuReject : 0);
			appendJournalEntry(journalPath, mcFireParsed.commandId);
			logRejectOnce(mcFireParsed.commandId, fireVerdict.rejectCode);
			return;
		}

		logCommandDiagnostic("accepted MC fire command_id=" + mcFireParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(mcFireParsed.actorUnitId) + " type=" + inboxCommandType);

		BattleItem *weapon = actor != 0 ? actor->getItem(mcFireParsed.activeHand) : 0;
		const BattleActionType actionType = battleActionTypeForDirectedFireKind(
			directedFireKindForCommandType(inboxCommandType));
		const int preAcceptFireTu = actor != 0 && weapon != 0 ? actor->getActionTUs(actionType, weapon) : -1;
		const Position target(mcFireParsed.targetX, mcFireParsed.targetY, mcFireParsed.targetZ);

		beginInFlightCommand();
		g_active.kind = directedFireKindForCommandType(inboxCommandType);
		g_active.commandId = mcFireParsed.commandId;
		g_active.inboxDigest = inboxDigest;
		g_active.snapParsed = mcFireParsed;
		g_active.mcFireAuthority = fireInput.authority;
		g_active.startPos = actor != 0 ? actor->getPosition() : Position(0, 0, 0);
		g_active.snapProjectileLaunched = false;
		g_active.snapActionResult.clear();
		g_active.tuAtAcceptance = actor != 0 ? actor->getTimeUnits() : -1;
		g_active.directedFireTuCost = preAcceptFireTu;
		g_active.directedFireFacingStepsEstimate =
			CompanionTacticalMcHostileFireExecutionCore::estimateFacingStepsForMcFire(actor, target);

		if (actor != 0 && actor->getActiveHand() != mcFireParsed.activeHand)
		{
			actor->setActiveHand(mcFireParsed.activeHand);
		}
		std::string rejectReason;
		const std::string startFailedCode = inboxCommandType + "_START_FAILED";
		if (!CompanionTacticalMcHostileFireExecutionCore::tryStartMcDirectedFire(
				game, actor, target, weapon, actionType, &rejectReason))
		{
			g_active.inFlight = false;
			g_active.kind = ActiveCommand::KIND_NONE;
			rejectSnapShotCommand(resultPath, mcFireParsed, startFailedCode, rejectReason, inboxDigest);
			appendJournalEntry(journalPath, mcFireParsed.commandId);
			logRejectOnce(mcFireParsed.commandId, startFailedCode);
			return;
		}

		beginInFlightCommand();
		g_active.kind = directedFireKindForCommandType(inboxCommandType);

		logSnapShotStartedOnce(mcFireParsed.commandId, mcFireParsed.actorUnitId);
		CompanionTuVisibilityCore::TuAccountingFields acceptTu;
		acceptTu.timeUnitsAtAcceptance = g_active.tuAtAcceptance;
		acceptTu.actionTuCost = g_active.directedFireTuCost;
		acceptTu.facingTuStepsEstimated = g_active.directedFireFacingStepsEstimate;
		if (g_active.directedFireFacingStepsEstimate >= 0)
		{
			acceptTu.facingTuEstimate = g_active.directedFireFacingStepsEstimate;
		}
		acceptTu.observationNote =
			"Post-acceptance facing spends up to facing_tu_steps_estimated (1 TU per step) before projectile init.";
		std::string executingJson = buildSnapShotResultJson(mcFireParsed, CompanionCommandCore::CMD_EXECUTING, std::string(),
			g_active.startPos, g_active.startPos, actor->getTimeUnits(), actor->isKneeled(), g_lastSnapshotSha256, inboxDigest);
		executingJson = applyResultJsonExtensions(executingJson, CompanionCommandCore::CMD_EXECUTING, std::string(), &acceptTu);
		writeResultFile(resultPath, executingJson);
		appendJournalEntry(journalPath, mcFireParsed.commandId);
		return;
	}

	if (inboxCommandType == "MC_MOVE")
	{
		if (!CompanionTacticalMcHostileAuthorityCore::mcMoveRelayExecutionSupported())
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			CompanionCommandCore::MoveCommandParsed unsupported = {};
			unsupported.rejectCode = "MC_EXECUTION_NOT_SUPPORTED";
			unsupported.commandType = "MC_MOVE";
			CompanionJsonLite::extractJsonStringField(commandJson, "command_id", &unsupported.commandId);
			rejectCommand(resultPath, unsupported, "MC_EXECUTION_NOT_SUPPORTED",
				"MC_MOVE relay execution is not enabled.", inboxDigest);
			logRejectOnce(unsupported.commandId.empty() ? "unknown" : unsupported.commandId,
				"MC_EXECUTION_NOT_SUPPORTED");
			return;
		}

		CompanionCommandCore::MoveCommandParsed mcParsed = {};
		if (!CompanionCommandCore::parseMcMoveCommandJson(commandJson, &mcParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectCommand(resultPath, mcParsed, mcParsed.rejectCode, mcParsed.rejectCode, inboxDigest);
			logRejectOnce(mcParsed.commandId.empty() ? "unknown" : mcParsed.commandId, mcParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(mcParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = mcParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = mcParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = mcParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		if (g_active.inFlight && g_active.commandId != mcParsed.commandId)
		{
			rejectCommand(resultPath, mcParsed, "PRIOR_COMMAND_NON_TERMINAL",
				"A prior command is still executing.", inboxDigest);
			appendJournalEntry(journalPath, mcParsed.commandId);
			logRejectOnce(mcParsed.commandId, "PRIOR_COMMAND_NON_TERMINAL");
			return;
		}

		BattleUnit *actor = findUnitById(battle, mcParsed.actorUnitId);
		CompanionTacticalMcHostileAuthorityCore::McMoveValidationInput moveInput = {};
		fillMcRemoteAuthorityInput(
			&moveInput.authority,
			game,
			battle,
			campaign,
			battleInitialized,
			controlJson,
			controlReadOk,
			sessionId,
			mcParsed,
			actor);
		moveInput.destX = mcParsed.destX;
		moveInput.destY = mcParsed.destY;
		moveInput.destZ = mcParsed.destZ;
		moveInput.mapSizeX = battle->getMapSizeX();
		moveInput.mapSizeY = battle->getMapSizeY();
		moveInput.mapSizeZ = battle->getMapSizeZ();

		const CompanionCommandCore::MoveValidationResult verdict =
			CompanionTacticalMcHostileAuthorityCore::validateMcMoveExecutionPreflight(moveInput);
		if (!verdict.accepted)
		{
			rejectCommand(resultPath, mcParsed, verdict.rejectCode, verdict.publicReason, inboxDigest);
			appendJournalEntry(journalPath, mcParsed.commandId);
			logRejectOnce(mcParsed.commandId, verdict.rejectCode);
			return;
		}

		logCommandDiagnostic("accepted MC_MOVE command_id=" + mcParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(mcParsed.actorUnitId));

		CompanionTacticalMcHostileMoveExecutionCore::McMoveStartOutcome startOutcome = {};
		if (!CompanionTacticalMcHostileMoveExecutionCore::tryStartMcMove(game, moveInput, &startOutcome))
		{
			const std::string rejectCode = startOutcome.rejectCode.empty() ? "MOVE_START_FAILED" : startOutcome.rejectCode;
			const std::string rejectReason = startOutcome.rejectReason.empty()
				? "MC move could not start."
				: startOutcome.rejectReason;
			rejectCommand(resultPath, mcParsed, rejectCode, rejectReason, inboxDigest);
			appendJournalEntry(journalPath, mcParsed.commandId);
			logRejectOnce(mcParsed.commandId, rejectCode);
			return;
		}

		beginInFlightCommand();
		g_active.kind = ActiveCommand::KIND_MC_MOVE;
		g_active.commandId = mcParsed.commandId;
		g_active.inboxDigest = inboxDigest;
		g_active.moveParsed = mcParsed;
		g_active.mcMoveAuthority = moveInput.authority;
		g_active.walkActionResult.clear();
		g_active.startPos = startOutcome.startPos;
		g_active.tuAtAcceptance = startOutcome.tuAtAcceptance;
		g_active.moveAcceptedWhileKneeled = actor != 0 && actor->isKneeled();

		logMoveStartedOnce(mcParsed.commandId, mcParsed.actorUnitId);

		writeResultFile(resultPath, buildMoveResultJson(mcParsed, CompanionCommandCore::CMD_EXECUTING, std::string(),
			startOutcome.startPos, startOutcome.startPos,
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(), false, g_lastSnapshotSha256, inboxDigest));
		appendJournalEntry(journalPath, mcParsed.commandId);
		return;
	}

	if (inboxCommandType == "HWP_MOVE")
	{
		if (!CompanionTacticalHwpAuthorityCore::hwpMoveRelayExecutionSupported())
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			CompanionCommandCore::MoveCommandParsed unsupported = {};
			unsupported.rejectCode = "HWP_EXECUTION_NOT_SUPPORTED";
			unsupported.commandType = "HWP_MOVE";
			CompanionJsonLite::extractJsonStringField(commandJson, "command_id", &unsupported.commandId);
			rejectCommand(resultPath, unsupported, "HWP_EXECUTION_NOT_SUPPORTED",
				"HWP_MOVE relay execution is not enabled.", inboxDigest);
			logRejectOnce(unsupported.commandId.empty() ? "unknown" : unsupported.commandId,
				"HWP_EXECUTION_NOT_SUPPORTED");
			return;
		}

		CompanionCommandCore::MoveCommandParsed hwpParsed = {};
		if (!CompanionCommandCore::parseHwpMoveCommandJson(commandJson, &hwpParsed))
		{
			std::string inboxDigest;
			CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
			rejectCommand(resultPath, hwpParsed, hwpParsed.rejectCode, hwpParsed.rejectCode, inboxDigest);
			logRejectOnce(hwpParsed.commandId.empty() ? "unknown" : hwpParsed.commandId, hwpParsed.rejectCode);
			return;
		}

		logInboxDetectedOnce(hwpParsed.commandId);

		std::string inboxDigest;
		if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
		{
			return;
		}

		// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
		{
			ClaimGateContext gate;
			gate.commandId = hwpParsed.commandId;
			gate.inboxDigest = inboxDigest;
			gate.commandSessionId = hwpParsed.sessionId;
			gate.commandType = inboxCommandType;
			gate.turn = hwpParsed.turn;
			gate.liveSessionId = sessionId;
			gate.battleInitialized = battleInitialized;
			gate.resultPath = resultPath;
			gate.conflictPath = conflictPath;
			if (!acquireCommandClaim(gate))
			{
				return;
			}
		}

		if (g_active.inFlight && g_active.commandId != hwpParsed.commandId)
		{
			rejectCommand(resultPath, hwpParsed, "PRIOR_COMMAND_NON_TERMINAL",
				"A prior command is still executing.", inboxDigest);
			appendJournalEntry(journalPath, hwpParsed.commandId);
			logRejectOnce(hwpParsed.commandId, "PRIOR_COMMAND_NON_TERMINAL");
			return;
		}

		BattleUnit *actor = findUnitById(battle, hwpParsed.actorUnitId);
		CompanionTacticalHwpAuthorityCore::HwpMoveValidationInput moveInput = {};
		fillHwpRemoteAuthorityInput(
			&moveInput.authority,
			game,
			battle,
			campaign,
			battleInitialized,
			controlJson,
			controlReadOk,
			sessionId,
			hwpParsed,
			actor);
		moveInput.destX = hwpParsed.destX;
		moveInput.destY = hwpParsed.destY;
		moveInput.destZ = hwpParsed.destZ;
		moveInput.mapSizeX = battle->getMapSizeX();
		moveInput.mapSizeY = battle->getMapSizeY();
		moveInput.mapSizeZ = battle->getMapSizeZ();

		const CompanionCommandCore::MoveValidationResult verdict =
			CompanionTacticalHwpAuthorityCore::validateHwpMoveExecutionPreflight(moveInput);
		if (!verdict.accepted)
		{
			rejectCommand(resultPath, hwpParsed, verdict.rejectCode, verdict.publicReason, inboxDigest);
			appendJournalEntry(journalPath, hwpParsed.commandId);
			logRejectOnce(hwpParsed.commandId, verdict.rejectCode);
			return;
		}

		logCommandDiagnostic("accepted HWP_MOVE command_id=" + hwpParsed.commandId.substr(0, 8) +
			"... actor=" + std::to_string(hwpParsed.actorUnitId));

		CompanionTacticalHwpMoveExecutionCore::HwpMoveStartOutcome startOutcome = {};
		if (!CompanionTacticalHwpMoveExecutionCore::tryStartHwpMove(game, moveInput, &startOutcome))
		{
			const std::string rejectCode = startOutcome.rejectCode.empty() ? "MOVE_START_FAILED" : startOutcome.rejectCode;
			const std::string rejectReason = startOutcome.rejectReason.empty()
				? "HWP move could not start."
				: startOutcome.rejectReason;
			rejectCommand(resultPath, hwpParsed, rejectCode, rejectReason, inboxDigest);
			appendJournalEntry(journalPath, hwpParsed.commandId);
			logRejectOnce(hwpParsed.commandId, rejectCode);
			return;
		}

		beginInFlightCommand();
		g_active.kind = ActiveCommand::KIND_HWP_MOVE;
		g_active.commandId = hwpParsed.commandId;
		g_active.inboxDigest = inboxDigest;
		g_active.moveParsed = hwpParsed;
		g_active.hwpMoveAuthority = moveInput.authority;
		g_active.walkActionResult.clear();
		g_active.startPos = startOutcome.startPos;
		g_active.tuAtAcceptance = startOutcome.tuAtAcceptance;
		g_active.moveAcceptedWhileKneeled = actor != 0 && actor->isKneeled();

		logMoveStartedOnce(hwpParsed.commandId, hwpParsed.actorUnitId);

		writeResultFile(resultPath, buildMoveResultJson(hwpParsed, CompanionCommandCore::CMD_EXECUTING, std::string(),
			startOutcome.startPos, startOutcome.startPos,
			actor != 0 ? actor->getTimeUnits() : 0,
			actor != 0 && actor->isKneeled(), false, g_lastSnapshotSha256, inboxDigest));
		appendJournalEntry(journalPath, hwpParsed.commandId);
		return;
	}

	CompanionCommandCore::MoveCommandParsed parsed = {};
	if (!CompanionCommandCore::parseMoveCommandJson(commandJson, &parsed))
	{
		std::string inboxDigest;
		CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest);
		rejectCommand(resultPath, parsed, parsed.rejectCode, parsed.rejectCode, inboxDigest);
		logRejectOnce(parsed.commandId.empty() ? "unknown" : parsed.commandId, parsed.rejectCode);
		return;
	}

	logInboxDetectedOnce(parsed.commandId);

	std::string inboxDigest;
	if (!CompanionCommandRuntimeSupport::computeInboxCommandDigestHex(commandJson, &inboxDigest))
	{
		return;
	}

	// Stage 4 (R03): the single pre-effect claim gate. Nothing below runs without a verified claim.
	{
		ClaimGateContext gate;
		gate.commandId = parsed.commandId;
		gate.inboxDigest = inboxDigest;
		gate.commandSessionId = parsed.sessionId;
		gate.commandType = inboxCommandType;
		gate.turn = parsed.turn;
		gate.liveSessionId = sessionId;
		gate.battleInitialized = battleInitialized;
		gate.resultPath = resultPath;
		gate.conflictPath = conflictPath;
		if (!acquireCommandClaim(gate))
		{
			return;
		}
	}

	BattleUnit *actor = findUnitById(battle, parsed.actorUnitId);
	const CompanionTacticalAuthorityCore::TacticalAuthorityDecision authority =
		tacticalAuthorityForActor(campaign, battle, actor, controlJson, sessionId);
	const bool liveActor = isCompanionMoveActor(actor, campaign);
	const std::set<int> &tacticalAiIds = battle->getCompanionTacticalAiSoldierIds();
	const CompanionTacticalAuthorityCore::TacticalAuthorityInput authorityInput =
		CompanionTacticalAuthorityCore::buildTacticalAuthorityInput(
			campaign != 0,
			tacticalAiIds,
			liveActor,
			parsed.actorUnitId,
			controlJson,
			sessionId,
			campaign != 0 ? campaign->getCompanionCampaignId() : std::string(),
			battle->getCompanionTacticalBattleId());

	CompanionCommandCore::MoveValidationInput input = {};
	fillBindingValidationInput(
		&input,
		game,
		battle,
		battleInitialized,
		sessionId,
		parsed.snapshotSha256,
		parsed.sessionId,
		parsed.turn,
		parsed.stateVersion,
		parsed.actorUnitId,
		liveActor,
		actor != 0 && !actor->isOut(),
		authority.aiCommandPermitted,
		CompanionTacticalAuthorityCore::isStaleRelayAiAfterCampaignHumanAssignment(
			authorityInput, controlJson, sessionId));
	input.destX = parsed.destX;
	input.destY = parsed.destY;
	input.destZ = parsed.destZ;
	input.mapSizeX = battle->getMapSizeX();
	input.mapSizeY = battle->getMapSizeY();
	input.mapSizeZ = battle->getMapSizeZ();

	const CompanionCommandCore::MoveValidationResult verdict = CompanionCommandCore::validateMoveCommand(input);
	if (!verdict.accepted)
	{
		rejectCommand(resultPath, parsed, verdict.rejectCode, verdict.publicReason, inboxDigest);
		appendJournalEntry(journalPath, parsed.commandId);
		logRejectOnce(parsed.commandId, verdict.rejectCode);
		maybeLogNotAiControlledReject(
			verdict.rejectCode,
			parsed.commandId,
			parsed.actorUnitId,
			campaign,
			battle,
			controlJson,
			controlReadOk,
			sessionId);
		return;
	}

	logCommandDiagnostic("accepted command_id=" + parsed.commandId.substr(0, 8) + "... actor=" + std::to_string(parsed.actorUnitId));

	beginInFlightCommand();
	captureDispatchAuthoritySnapshot(controlJson, controlReadOk, authority.aiCommandPermitted);
		g_active.kind = ActiveCommand::KIND_MOVE;
		g_active.commandId = parsed.commandId;
		g_active.inboxDigest = inboxDigest;
		g_active.moveParsed = parsed;
		g_active.walkActionResult.clear();
		g_active.tuAtAcceptance = actor != 0 ? actor->getTimeUnits() : -1;
		g_active.moveAcceptedWhileKneeled = actor != 0 && actor->isKneeled();

		std::string rejectReason;
	const Position dest(parsed.destX, parsed.destY, parsed.destZ);
	if (!game->tryExecuteCompanionMove(actor, dest, &rejectReason))
	{
		g_active.inFlight = false;
		g_active.kind = ActiveCommand::KIND_NONE;
		rejectCommand(resultPath, parsed, "MOVE_START_FAILED", rejectReason, inboxDigest);
		appendJournalEntry(journalPath, parsed.commandId);
		logRejectOnce(parsed.commandId, "MOVE_START_FAILED");
		return;
	}

	g_active.startPos = actor->getPosition();
	logMoveStartedOnce(parsed.commandId, parsed.actorUnitId);

	writeResultFile(resultPath, buildMoveResultJson(parsed, CompanionCommandCore::CMD_EXECUTING, std::string(),
		actor->getPosition(), actor->getPosition(), actor->getTimeUnits(), actor->isKneeled(), false, g_lastSnapshotSha256, inboxDigest));
	appendJournalEntry(journalPath, parsed.commandId);
}

} // namespace CompanionCommandRuntime

} // namespace OpenXcom
