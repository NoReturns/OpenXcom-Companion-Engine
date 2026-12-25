#pragma once
/*
 * Open X-Com Companion — local command file polling and results (M1-19).
 */
#include <string>

namespace OpenXcom
{

class BattlescapeGame;
class BattleUnit;
class SavedBattleGame;
class SavedGame;

namespace CompanionCommandRuntime
{

void noteSnapshotExportSha256(const std::string &sha256LowerHex);
void noteSnapshotExportStateVersion(int latestEventSeq);

bool isMoveInFlight();

/// Roster SNAP/AUTO/AIMED fire in flight with an actor that is not out. An incapacitated actor is excluded:
/// its terminal does not wait for idle, so it keeps settling at native state boundaries.
bool isRosterDirectedFireInFlight(SavedBattleGame *battle);

/// Roster THROW or GUIDED_LAUNCH in flight with an actor that is not out. MC and HWP variants are excluded.
bool isRosterThrowOrGuidedLaunchInFlight(SavedBattleGame *battle);

/// Roster MELEE_ATTACK in flight with an actor that is not out.
bool isRosterMeleeInFlight(SavedBattleGame *battle);

/// Roster directed fire, THROW, GUIDED_LAUNCH and MELEE_ATTACK. Untagged native actions never consult roster revocation. A stale tag
/// fails closed. Native states consult it between steps and launches, never to end a trajectory.
bool shouldStopRosterFire(SavedBattleGame *battle, long long fireGeneration);

/// Unit id for companion EXECUTING command, or -1 when idle.
int getInFlightActorUnitId();

/// Native projectile lift-off for an in-flight companion SNAP_SHOT (same actor).
void notifySnapShotProjectileLaunched(int actorUnitId, long long fireGeneration);

/// Native grenade release or missile lift-off for an in-flight companion THROW or GUIDED_LAUNCH (same actor).
void notifyThrowProjectileLaunched(int actorUnitId, long long actionGeneration);

/// Records native pre-fire failure result while companion SNAP_SHOT is in flight.
void noteSnapShotBattleActionPop(int actorUnitId, const std::string &actionResult, long long fireGeneration);

/// Records native pre-throw failure result while companion THROW or GUIDED_LAUNCH is in flight.
void noteThrowBattleActionPop(int actorUnitId, const std::string &actionResult, long long actionGeneration);

/// Records native walk abort result while companion MOVE is in flight.
void noteWalkBattleActionPop(int actorUnitId, const std::string &actionResult);

/// Records the native accuracy roll of the companion MELEE_ATTACK in flight (same actor and generation).
/// The target's state is read when the command settles, after damage and casualties.
void noteMeleeAttackResolved(int actorUnitId, long long actionGeneration, bool meleeHit);

/// Records native pre-melee failure while companion MELEE_ATTACK is in flight (same actor and generation).
void noteMeleeBattleActionPop(int actorUnitId, const std::string &actionResult, long long actionGeneration);

/// Resets in-flight state when battle session/tactical scope changes; preserves terminal evidence.
void onBattleCompanionBindingContext(SavedBattleGame *battle);

/// Archives inbox commands that cannot match the export just written (F6 lifecycle).
void archiveStaleInboxAfterSnapshotExport(SavedBattleGame *battle, const std::string &snapshotSha256LowerHex);

void tick(BattlescapeGame *game, SavedBattleGame *battle, SavedGame *campaign, bool battleInitialized);

/// REMEDIATION-P0 Stage 4 (§6.6.2, §18.5): services a Node withdraw request outside battle
/// (Geoscape, Basescape). In battle, tick() services it.
void serviceWithdrawOutsideBattle();

/// Stage 4 revision 4 (§19.3): production starts the persistence worker thread from main();
/// without it, persistence runs inline (harnesses). Shutdown drains it for at most 2 s.
void enablePersistenceWorker();
void shutdownPersistenceWorker();

/// Test harness only — clears in-flight bookkeeping between bounded relay cases.
void abandonInFlightCommandForTestHarness();

/// Test harness only — true when a worker observation applies to the current in-flight generation.
bool hasApplicableInFlightAuthorityObservationForTestHarness();

/// Test harness only — in-process projected tactical-result.json (may lead on-disk result).
std::string projectedResultJsonForTestHarness();

/// Test harness only — current in-flight authority observation generation (0 when idle).
long long inFlightAuthorityObsGenerationForTestHarness();

/// Test harness only — append-only claim log is open and commands may be claimed.
bool isClaimLogReadyForTestHarness();
/// Test harness only (AUDIT-10 Package 01) — read-only lifecycle seams; production never calls them.
/// Number of inbox reads the tick has acted on (monotonic for the process).
long long inboxObservationCountForTestHarness();
/// Bytes of the inbox most recently acted on (empty after a harness abandon).
std::string lastObservedInboxForTestHarness();
/// command_id of the in-flight command, empty when idle.
std::string inFlightCommandIdForTestHarness();
/// Poll sequence of the applicable in-flight authority observation, 0 when none applies.
long long inFlightAuthorityObservationSeqForTestHarness();
/// Test harness only (AUDIT-10 P03-D1): native cancellations requested for in-flight authority loss
/// (monotonic for the process); one per revoked command.
long long inFlightNativeCancelRequestCountForTestHarness();

/// Test harness only (AUDIT-10 Package 02) � read-only view of result projection acknowledgment.
struct ResultProjectionStatusForTestHarness
{
	std::string intendedJson;   ///< current intended projection (submission, not publication)
	std::string publishedJson;  ///< bytes a completed job established on disk
	bool inFlight;              ///< an admitted projection's outcome is not observed yet
	bool admissionPending;      ///< intended projection waiting for queue admission
	bool retryScheduled;        ///< a failed intended projection awaits its bounded retry
	bool recoveryRequired;      ///< retries exhausted for the intended projection
	int consecutiveFailures;
	unsigned long lastOsError;
	long long attempts;
	long long failures;
	long long retries;
	std::string startupDecision; ///< result-file reconciliation at the last claim-log open
	ResultProjectionStatusForTestHarness()
		: inFlight(false), admissionPending(false), retryScheduled(false), recoveryRequired(false),
		  consecutiveFailures(0), lastOsError(0), attempts(0), failures(0), retries(0) {}
};
ResultProjectionStatusForTestHarness resultProjectionStatusForTestHarness();

} // namespace CompanionCommandRuntime

} // namespace OpenXcom
