#pragma once
/*
 * Open X-Com Companion — tactical command durability (REMEDIATION-P0 Stage 4, R03).
 *
 * Verified persistence, journal/anchor integrity, the pre-effect claim, receipt precedence and
 * the session-scoped rejection ledger. Design: companion/docs/REMEDIATION-P0-STAGE4-DURABILITY-DESIGN.md
 * §6.3, §6.4 and §18.4. Everything here is file-system work only: nothing mutates game state.
 */
#include <string>
#include <vector>

namespace OpenXcom
{

namespace CompanionCommandDurabilityCore
{

// ---------------------------------------------------------------------------------------------
// Test-only fault injection. Compiled in only with COMPANION_FAULT_INJECTION (harness builds).
// Production builds expand every hook to a constant, so they contain neither the hook names nor
// the environment lookup (verified by the Stage 4 fault-hook absence check).
// ---------------------------------------------------------------------------------------------
#ifdef COMPANION_FAULT_INJECTION
bool faultPoint(const char *name);
void faultKillPoint(const char *name);
#define COMPANION_FAULT(name) (::OpenXcom::CompanionCommandDurabilityCore::faultPoint(name))
#define COMPANION_FAULT_KILL(name) (::OpenXcom::CompanionCommandDurabilityCore::faultKillPoint(name))
#define COMPANION_FAULT_PREFIX(name) (name)
#else
#define COMPANION_FAULT(name) (false)
#define COMPANION_FAULT_KILL(name) ((void)0)
#define COMPANION_FAULT_PREFIX(name) (static_cast<const char *>(0))
#endif

// ---------------------------------------------------------------------------------------------
// Verified persistence (§6.3.3): unique temp, close check, flush, write-through rename, read-back.
// ---------------------------------------------------------------------------------------------
enum DurableWriteOutcome
{
	DURABLE_WRITE_OK,
	DURABLE_WRITE_FAILED,   ///< definitely not applied: the target still holds the prior bytes
	DURABLE_WRITE_UNCERTAIN ///< the target is neither the prior bytes nor the intended bytes
};

struct DurableWriteReport
{
	DurableWriteOutcome outcome;
	bool postReadable;
	std::string postBytes;
};

bool readFileBytes(const std::string &path, std::string *out);
bool fileExists(const std::string &path);

/// `faultPrefix` selects the fault-injection points (`<prefix>_write_fail`, `<prefix>_rename_fail`,
/// `<prefix>_rename_fail_applied`, `<prefix>_readback_fail`); empty disables them.
DurableWriteReport writeFileVerified(
	const std::string &path,
	const std::string &content,
	bool preExisted,
	const std::string &preBytes,
	const char *faultPrefix);

/// Flushed write without the read-back classification (anchor, rejection ledger, engine state).
bool writeFileFlushed(const std::string &path, const std::string &content, bool flush);

/// Write-through rename of an existing file (inbox quarantine/consumption).
bool renameWriteThrough(const std::string &from, const std::string &to);

// ---------------------------------------------------------------------------------------------
// Directory layout.
// ---------------------------------------------------------------------------------------------
struct CommandDirectory
{
	std::string dir;
	std::string commandPath;
	std::string resultPath;
	std::string journalPath;
	std::string anchorPath;
	std::string engineStatePath;
	std::string sessionRejectionsPath;
	std::string withdrawPath;
	std::string backupsDir;
};

CommandDirectory commandDirectoryFor(const std::string &snapshotDir);

// ---------------------------------------------------------------------------------------------
// Anchor (§6.3.1, §18.4.2, §18.4.4).
// ---------------------------------------------------------------------------------------------
struct JournalAnchor
{
	std::string journalInstance;
	std::string createdAt;
	long long entriesAtCreation;
	long long highWaterClaimSeq;
	std::string highWaterCommandId;
};

bool parseAnchorJson(const std::string &json, JournalAnchor *out);
std::string serializeAnchorJson(const JournalAnchor &anchor);

// ---------------------------------------------------------------------------------------------
// Execution evidence (§18.4.1).
// ---------------------------------------------------------------------------------------------
struct ResultEvidence
{
	bool present;
	bool parsed;
	std::string commandId;
	std::string status;
	std::string inboxSha256;
	std::string sessionId;
	std::string commandType;
};

ResultEvidence readResultEvidence(const std::string &resultJson);

/// Ids that have a `consumed-<id>-*` or `foreign-session-<id>-*` / `withdrawn-<id>-*` backup.
std::vector<std::string> listBackupEvidenceIds(const std::string &backupsDir);
bool backupEvidenceExistsFor(const std::string &backupsDir, const std::string &commandId);

// ---------------------------------------------------------------------------------------------
// Journal integrity (§6.3.6 corrected by §18.4.2–§18.4.4).
// ---------------------------------------------------------------------------------------------
enum JournalIntegrity
{
	JOURNAL_INTEGRITY_OK,
	JOURNAL_INTEGRITY_NEW,          ///< nothing exists and nothing betrays prior use
	JOURNAL_INTEGRITY_ADOPT,        ///< journal present, anchor absent, no contradicting evidence
	JOURNAL_INTEGRITY_RECOVERY_REQUIRED
};

struct JournalIntegrityInput
{
	bool anchorPresent;
	std::string anchorBytes;
	bool journalPresent;
	std::string journalBytes;
	ResultEvidence result;
	std::vector<std::string> backupEvidenceIds;
	bool sessionRejectionsPresent;
};

struct JournalIntegrityVerdict
{
	JournalIntegrity integrity;
	std::string reason; ///< machine token for diagnostics / engine state
};

JournalIntegrityVerdict classifyJournalIntegrity(const JournalIntegrityInput &input);

// ---------------------------------------------------------------------------------------------
// Claim gate decision (§6.3.2, §6.4 table, §18.4.1).
// ---------------------------------------------------------------------------------------------
enum ClaimGateDecision
{
	CLAIM_GATE_PROCEED,            ///< no evidence for the id: continue to G5 and claim
	CLAIM_GATE_NO_OP,              ///< matching (or narrowly legacy-matching) receipt exists
	CLAIM_GATE_CONFLICT_PRESERVE,  ///< terminal for the id with a different digest
	CLAIM_GATE_REPROMOTE_PINNED,   ///< journaled, this process pins the terminal: re-promote it
	CLAIM_GATE_WAIT_IN_FLIGHT,     ///< journaled and executing in this process
	CLAIM_GATE_RESOLVE_LAST_CLAIM, ///< journaled, unresolved last_claim names this id (§6.3.7)
	CLAIM_GATE_CONSUMED_NOTE,      ///< consumed earlier, receipt overwritten later: NO_OP + sidecar note
	CLAIM_GATE_RECOVERY_REQUIRED,  ///< execution evidence without a claim (id-scoped; never executes)
	CLAIM_GATE_WAIT_OTHER_CLAIM,   ///< G3: another id holds the unresolved claim
	CLAIM_GATE_SESSION_REJECTED    ///< refused earlier for its own session (§18.4.5): never executes
};

struct ClaimGateInput
{
	std::string commandId;
	std::string inboxSha256;
	std::string sessionId;   ///< the command's session_id
	std::string commandType;
	bool journaled;
	bool lastClaimPresent;
	std::string lastClaimCommandId;
	std::string lastClaimPhase;
	bool pinnedTerminalForId;
	bool inFlightForId;
	ResultEvidence result;
	bool backupEvidenceForId;
	bool sessionRejectedForId;
	bool engineStateTombstonedForId;
};

ClaimGateDecision evaluateClaimGate(const ClaimGateInput &input);
const char *claimGateDecisionToken(ClaimGateDecision decision);

bool isTerminalResultStatus(const std::string &status);
bool isUnresolvedClaimPhase(const std::string &phase);

// ---------------------------------------------------------------------------------------------
// Claim acquisition (§6.3.3).
// ---------------------------------------------------------------------------------------------
enum ClaimOutcome
{
	CLAIM_ACQUIRED,
	CLAIM_EXISTING,
	CLAIM_FAILED,
	CLAIM_UNCERTAIN
};

struct ClaimRequest
{
	std::string journalPath;
	std::string preBytes;  ///< journal bytes read for the gate
	bool preExisted;
	std::string commandId;
	std::string sessionId;
	std::string commandType;
	int turn;
	std::string inboxSha256;
	std::string claimedAt;
};

struct ClaimReport
{
	ClaimOutcome outcome;
	long long claimSeq;
	std::string postBytes;
	bool postReadable;
};

ClaimReport acquireClaim(const ClaimRequest &request);

/// Re-read classification for a CLAIM_UNCERTAIN id (§6.3.3 UNCERTAIN row).
enum UncertainClaimResolution
{
	UNCERTAIN_CLAIM_TOMBSTONED,      ///< id present: terminal REJECTED CLAIM_UNVERIFIED
	UNCERTAIN_CLAIM_FAILED,          ///< id absent and journal equals pre: retry later (deferred_storage)
	UNCERTAIN_CLAIM_RECOVERY,        ///< unreadable
	UNCERTAIN_CLAIM_STILL_UNCERTAIN  ///< readable, id absent, journal changed otherwise
};

UncertainClaimResolution resolveUncertainClaim(
	const std::string &journalPath, const std::string &preBytes, bool preExisted, const std::string &commandId);

/// Updates `last_claim.phase` (and `result_sha256`) for `commandId`. Not flushed (§18.4.6): a lost
/// update leaves the phase `claimed`, which is conservative.
bool updateLastClaimPhase(
	const std::string &journalPath, const std::string &commandId, const std::string &phase, const std::string &resultSha256);

/// Tombstone an unclaimed id (withdraw, uncertain-claim resolution): consume it with a
/// `tombstoned_not_executed` last_claim. Verified like a claim.
ClaimReport tombstoneCommandId(const ClaimRequest &request);

/// Journal then anchor (§18.4.2). Returns false with no partial anchor on failure.
bool initializeJournalAndAnchor(const std::string &journalPath, const std::string &anchorPath, const std::string &nowIso);

/// Adoption: write the anchor for an existing journal (§18.4.3), journal instance added if absent.
bool adoptJournal(const std::string &journalPath, const std::string &anchorPath, const std::string &nowIso);

/// Flushed anchor high-water after a verified promotion (§18.4.4).
bool advanceAnchorHighWater(const std::string &anchorPath, long long claimSeq, const std::string &commandId);

// ---------------------------------------------------------------------------------------------
// Result promotion with receipt precedence (§6.3.5, §18.4.7).
// ---------------------------------------------------------------------------------------------
enum PromoteOutcome
{
	PROMOTE_OK,
	PROMOTE_IDENTICAL,          ///< already promoted byte-identically
	PROMOTE_REFUSED_RECEIPT,    ///< would replace the current claim's verified receipt
	PROMOTE_FAILED,
	PROMOTE_UNCERTAIN
};

struct PromoteRequest
{
	std::string resultPath;
	std::string json;
	/// Receipt protected by precedence: the current claim's id and digest (empty disables).
	std::string protectedCommandId;
	std::string protectedInboxSha256;
};

PromoteOutcome promoteResultFile(const PromoteRequest &request);

// ---------------------------------------------------------------------------------------------
// Session-scoped rejection ledger (§18.4.5).
// ---------------------------------------------------------------------------------------------
struct SessionRejection
{
	std::string sessionId;
	std::string commandId;
	std::string inboxSha256;
	std::string reason;
	std::string at;
};

bool parseSessionRejections(const std::string &json, std::vector<SessionRejection> *out);
std::string serializeSessionRejections(const std::vector<SessionRejection> &rows);
bool sessionRejectionsContain(
	const std::vector<SessionRejection> &rows, const std::string &sessionId, const std::string &commandId);
/// Appends and flushes. Returns false (nothing terminal may follow) on failure.
bool recordSessionRejection(const std::string &path, const SessionRejection &row);

// ---------------------------------------------------------------------------------------------
// Engine state (§6.3.1, §18.5.1).
// ---------------------------------------------------------------------------------------------
struct EngineProcessIdentity
{
	unsigned long pid;
	long long creationMs;
};

EngineProcessIdentity currentEngineProcessIdentity();

struct EngineStateRecord
{
	std::string sessionId;
	std::string commandId;
	std::string inboxSha256;
	std::string state;   ///< idle | claimed | deferred_storage | claim_uncertain | recovery_required | ...
	std::string reason;
	std::string withdrawAckJson; ///< raw JSON object or empty
	std::string updatedAt;
};

std::string serializeEngineState(const EngineProcessIdentity &identity, const EngineStateRecord &record);
bool parseEngineStateTombstone(const std::string &json, const std::string &commandId);

// ---------------------------------------------------------------------------------------------
// Uncertain terminal (§6.4).
// ---------------------------------------------------------------------------------------------
std::string buildUncertainTerminalJson(
	const std::string &commandId,
	const std::string &commandType,
	const std::string &sessionId,
	const std::string &inboxSha256,
	bool sessionEnded);

/// Inserts `"outcome_certainty": "verified"` into an engine-authored terminal result if absent.
std::string withVerifiedCertainty(const std::string &resultJson);

std::string sha256HexOf(const std::string &bytes);
std::string escapeJsonString(const std::string &value);
std::string nowIsoUtc();
std::string newJournalInstanceId();

} // namespace CompanionCommandDurabilityCore

} // namespace OpenXcom
