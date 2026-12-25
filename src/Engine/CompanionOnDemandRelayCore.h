#pragma once
/*
 * Open X-Com Companion — on-demand send/retrieve relay queue (M1-25E).
 */
#include <string>

namespace OpenXcom
{

class SavedGame;
class Mod;

namespace CompanionOnDemandRelayCore
{

const int RELAY_BUTTON_WIDTH = 88;
const int RELAY_BUTTON_HEIGHT = 14;

enum RelayControlHit
{
	RELAY_CONTROL_HIT_NONE = 0,
	RELAY_CONTROL_HIT_SEND,
	RELAY_CONTROL_HIT_RETRIEVE
};
const int RELAY_STATUS_WIDTH = 200;
const int RELAY_STATUS_HEIGHT = 10;
const int RELAY_CONTROLS_X = 228;
const int RELAY_SEND_Y = 4;
const int RELAY_RETRIEVE_Y = 20;
const int RELAY_STATUS_Y = 36;

enum RelayUiPhase
{
	RELAY_UI_IDLE,
	RELAY_UI_SENDING,
	RELAY_UI_SENT,
	RELAY_UI_SEND_FAILED,
	RELAY_UI_NOT_READY,
	RELAY_UI_RETRIEVING,
	RELAY_UI_COMPLETED,
	RELAY_UI_NO_NEW_ORDERS,
	RELAY_UI_RETRIEVE_FAILED,
	RELAY_UI_MANUAL_UPLOAD_REQUIRED,
	RELAY_UI_DEFERRED,
	RELAY_UI_UNKNOWN
};

struct RelayStatusView
{
	std::string request_id;
	std::string action;
	std::string phase;
	std::string outcome;
	std::string error_code;
	std::string last_command_id;
	std::string last_command_status;
	std::string last_command_reject_code;
	std::string retrieve_outcome;
	std::string last_retrieve_request_id;
	std::string last_retrieve_phase;
	std::string last_retrieve_error_code;
	bool terminal;
	bool parsed;
	long long updated_at_ms;
	long long last_retrieve_updated_at_ms;

	RelayStatusView();
};

/** Strategic send only: marker is written inside tryEnqueueSend after in-flight guards. */
struct StrategicSendMarkerPrep
{
	std::string content_sha256;
	std::string campaign_id;
	long long exported_at_ms;
};

/** Live SEND uses save/mod (export after guards). Tests may set fixture_marker_prep only. */
struct StrategicSendEnqueueContext
{
	SavedGame *save;
	Mod *mod;
	const StrategicSendMarkerPrep *fixture_marker_prep;
};

long long companionWallClockMs();
bool companionSnapshotPathConfigured();
bool resolveRelayDir(std::string *outDir);
bool resolveRequestPath(std::string *outPath);
bool hasPendingOnDemandRelayRequest();
bool resolveStatusPath(std::string *outPath);
bool readStatusPhase(const std::string &statusJson, std::string *outPhase, bool *outTerminal);
bool parseRelayStatusJson(const std::string &statusJson, RelayStatusView *out);
bool shouldAcceptRelayStatusUpdate(const RelayStatusView &existing, const RelayStatusView &incoming, bool hasExisting);
bool isTerminalSnapshotMismatch(const RelayStatusView &status);
RelayUiPhase mapPhaseString(const std::string &phase, const std::string &action);
RelayUiPhase mapStatusViewToUiPhase(const RelayStatusView &status);
bool isRelayBusyPhase(RelayUiPhase phase);
/** True while an in-flight relay should suppress SEND “needs publication” highlight (not terminal sent). */
bool suppressSendPublicationHighlight(RelayUiPhase phase);
bool tryEnqueueAction(const char *action, std::string *outRequestId, std::string *outError);
bool tryEnqueueSend(const char *sendScope, const char *briefingRequestId,
	std::string *outRequestId, std::string *outError,
	const std::string *predeterminedRequestId = 0,
	const StrategicSendEnqueueContext *strategicEnqueue = 0);
bool reportTerminalSendFailure(const char *message, const char *errorCode);
void formatStatusLabel(RelayUiPhase phase, std::string *out);
void formatRelayStatusLabel(const RelayStatusView &status, std::string *out);
bool relayControlRectHitTest(int absX, int absY, int rectX, int rectY, int rectW, int rectH, bool visible);
RelayControlHit relayControlHitTarget(int absX, int absY,
	int sendX, int sendY, int sendW, int sendH, bool sendVisible,
	int retrieveX, int retrieveY, int retrieveW, int retrieveH, bool retrieveVisible);
bool reconcilePendingOnDemandRelay(long long wallNowMs);

/*
 * Worker/engine heartbeat timing contract (RETRIEVE-FIX-02).
 * Shared with companion/m0-publish (lib/daemon-tick-telemetry.cjs, lib/on-demand-daemon-health.cjs,
 * docs/retrieve-fix-02-timing-contract.md). Change both sides together.
 *
 * Worker obligations:
 *   - Writes .companion-on-demand-daemon-health.json with state ready|busy at least every
 *     WORKER_IDLE_HEARTBEAT_TARGET_MS while idle.
 *   - Should block for at most WORKER_MAX_UNCLAIMED_BLOCK_MS without a claim (process-query cache
 *     synchronous fallback after expiry: 1 inventory + 2 identity queries, ~0.3-0.5 s each).
 *     This is a design budget the worker reports breaches of, not a worker-side timeout.
 *   - Before blocking GitHub work for a RETRIEVE, writes busy + retrieve_request_id +
 *     retrieve_deadline_ms; the claim covers that request until the deadline.
 *   - On clean or failed exit writes state stopped|exited_unexpected|startup_failed.
 *
 * Engine obligations:
 *   - Heartbeat age <= DAEMON_HEALTH_STALE_MS: worker serving.
 *   - Stale but younger than DAEMON_HEALTH_OFFLINE_CONFIRM_MS: suspect; keep the request pending.
 *   - Offline (terminate the request with RELAY_OFFLINE) only on genuine evidence: no worker
 *     markers at all, a terminal worker state, a dead worker PID, a future timestamp, heartbeat
 *     staleness beyond DAEMON_HEALTH_OFFLINE_CONFIRM_MS (claims honoured to their deadline), or an
 *     unreadable health record for longer than that window.
 *   - A RETRIEVE nobody claims within RETRIEVE_PICKUP_TIMEOUT_MS fails even with a fresh heartbeat.
 */
const long long RELAY_OFFLINE_GRACE_MS = 2500;
const long long DAEMON_HEALTH_STALE_MS = 4000;
const long long WORKER_IDLE_HEARTBEAT_TARGET_MS = 1000;
const long long WORKER_MAX_UNCLAIMED_BLOCK_MS = 15000;
const long long DAEMON_HEALTH_OFFLINE_CONFIRM_MS = 20000;
const long long RETRIEVE_PICKUP_TIMEOUT_MS = 30000;

enum DaemonServingState
{
	DAEMON_SERVING = 0,
	DAEMON_SUSPECT,
	DAEMON_OFFLINE
};

struct DaemonServingAssessment
{
	DaemonServingState state;
	/** Short machine-readable reason (fresh, claimed, stale_unconfirmed, pid_dead, ...). */
	std::string reason;
	long long heartbeat_age_ms;
	/** Health record names this RETRIEVE as claimed (busy + retrieve_request_id), any deadline. */
	bool retrieve_claimed;
	DaemonServingAssessment();
};

/** Process liveness probe; returns true when the PID is a live process. */
typedef bool (*ProcessAliveProbe)(int pid);
/** Test hook: replace the Win32 liveness probe (0 restores the default). */
void setProcessAliveProbeForTesting(ProcessAliveProbe probe);
/** Classify worker health for a pending request (pure apart from the health/ready file reads). */
DaemonServingAssessment assessDaemonServing(const std::string &relayDir, long long wallNowMs,
	const std::string &retrieveRequestId, long long requestCreatedAtMs);
/** Append one {"kind":...} line to companion-on-demand-relay-transactions.jsonl (diagnostics). */
void appendRelayUiEventDiagnostic(const char *kind, const std::string &extraJsonFields);
/**
 * True when a routine automatic RETRIEVE should leave the displayed status alone: the current
 * status is a terminal RETRIEVE carrying a concrete order outcome (last_command_id + status).
 */
bool shouldKeepOutcomeLabelForAutoPoll(const RelayStatusView &status);


} // namespace CompanionOnDemandRelayCore

} // namespace OpenXcom
