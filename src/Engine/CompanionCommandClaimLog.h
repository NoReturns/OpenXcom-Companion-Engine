#pragma once
/*
 * Open X-Com Companion — append-only command claim and receipt log (REMEDIATION-P0 Stage 4,
 * revision 4, checkpoint 4F-A). Design: companion/docs/REMEDIATION-P0-STAGE4-DURABILITY-DESIGN.md §19.2.
 *
 * The log is the authority for execution claims, withdraw tombstones, session refusals and
 * terminal receipts. One line per record: `<json> <c16>\n`, where c16 is the first 16 hex digits
 * of SHA-256 over the JSON bytes. Records are appended and flushed; a record counts as
 * acknowledged only after FlushFileBuffers (fsync) succeeds.
 *
 * Everything here is file-system work and pure classification; nothing mutates game state. The
 * I/O functions are called from the persistence worker, never from the game thread.
 */
#include "CompanionCommandDurabilityCore.h"

#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace OpenXcom
{

namespace CompanionCommandClaimLog
{

// ---------------------------------------------------------------------------------------------
// Paths
// ---------------------------------------------------------------------------------------------
struct ClaimLogPaths
{
	std::string dir;
	std::string logPath;        ///< tactical-command-claims.log (authoritative)
	std::string anchorPath;     ///< tactical-command-claims.anchor (advisory detection aid)
	std::string witnessPath;    ///< independently durable committed-prefix witness
	std::string rollbackExportMarkerPath; ///< written by the rollback preflight tool
};

ClaimLogPaths claimLogPathsFor(const CompanionCommandDurabilityCore::CommandDirectory &d);

// ---------------------------------------------------------------------------------------------
// Records
// ---------------------------------------------------------------------------------------------
struct LogRecord
{
	std::string kind; ///< header | import | import_last_claim | claim | terminal | tombstone | session_rejection | torn_tail_quarantined
	long long seq;
	std::string logInstance;
	// command identity
	std::string id;
	std::string sessionId;
	std::string commandType;
	int turn;
	std::string inboxSha256;
	// receipts
	std::string status;
	std::string certainty;
	std::string reason;
	std::string resultJson;     ///< complete verified terminal result (stored base64)
	std::string resultSha256;
	std::string phase;          ///< import_last_claim only
	std::string source;         ///< import: journal | journal_rollforward
	std::string at;
	// header
	std::string createdAt;
	std::string origin;         ///< new | migrated
	std::string journalSha256;
	std::string journalInstance;
	long long journalEntries;
	// torn_tail_quarantined
	std::string preservedAs;
	long long tornBytes;
	std::string tornSha256;

	LogRecord() : seq(0), turn(0), journalEntries(0), tornBytes(0) {}
};

std::string serializeRecordJson(const LogRecord &record);
/// `<json> <c16>\n`
std::string frameRecordLine(const std::string &json);
/// Verifies the checksum and parses a complete line (without the trailing newline).
bool parseRecordLine(const std::string &line, LogRecord *out, std::string *error);

std::string base64Encode(const std::string &bytes);
bool base64Decode(const std::string &text, std::string *out);

// ---------------------------------------------------------------------------------------------
// In-memory index
// ---------------------------------------------------------------------------------------------
struct TerminalReceipt
{
	long long seq;
	std::string inboxSha256;
	std::string status;
	std::string certainty;
	std::string resultJson;
	std::string resultSha256;
	bool tombstone;
	TerminalReceipt() : seq(0), tombstone(false) {}
};

struct LastClaimView
{
	bool present;
	std::string commandId;
	std::string sessionId;
	std::string commandType;
	int turn;
	std::string inboxSha256;
	long long seq;
	std::string phase; ///< claimed | terminal_promoted | terminal_uncertain_promoted | tombstoned_not_executed
	std::string resultSha256;
	LastClaimView() : present(false), turn(0), seq(0) {}
};

struct LogIndex
{
	std::string instance;
	std::string origin;
	std::string journalSha256;
	long long lastSeq;
	std::set<std::string> consumed;
	std::set<std::string> importedFromJournal;
	std::map<std::string, TerminalReceipt> receipts;
	std::set<std::pair<std::string, std::string> > sessionRejections; ///< (session, id)
	LastClaimView lastClaim;
	LogIndex() : lastSeq(0) {}

	bool isConsumed(const std::string &id) const { return consumed.count(id) != 0; }
	bool sessionRejected(const std::string &session, const std::string &id) const
	{
		return sessionRejections.count(std::make_pair(session, id)) != 0;
	}
	const TerminalReceipt *receiptFor(const std::string &id) const;
	/// No claim is open: a new claim or tombstone may be appended (G3).
	bool slotFree() const;
};

/// Applies one verified record in sequence. Returns false (with a reason) when the record is
/// inconsistent with the log so far: that is corruption, never something to repair.
bool validateNextRecord(const LogIndex &index, const LogRecord &record, std::string *reason);
bool applyRecord(LogIndex *index, const LogRecord &record, std::string *reason);

// ---------------------------------------------------------------------------------------------
// Replay
// ---------------------------------------------------------------------------------------------
enum LoadStatus
{
	LOG_LOADED,
	LOG_ABSENT,
	LOG_CORRUPT,    ///< a complete record failed verification or consistency: recovery-required
	LOG_TORN_TAIL   ///< all complete records verified; a final fragment has no newline
};

struct TornFragment
{
	std::string bytes;
	bool kindAndIdParsed;
	std::string kind;
	std::string id;
	long long seq;
	TornFragment() : kindAndIdParsed(false), seq(0) {}
};

struct LoadResult
{
	LoadStatus status;
	std::string reason;
	LogIndex index;
	unsigned long long validBytes;
	std::string prefixDigest;
	unsigned long long witnessedBytes;
	std::string witnessedDigest;
	TornFragment torn;
	LoadResult() : status(LOG_ABSENT), validBytes(0), witnessedBytes(0) {}
};

LoadResult replayLogBytes(const std::string &bytes);
LoadResult readAndReplayLog(const std::string &logPath);

// ---------------------------------------------------------------------------------------------
// Advisory anchor
// ---------------------------------------------------------------------------------------------
struct ClaimLogAnchor
{
	std::string logInstance;
	long long highWaterSeq;
	ClaimLogAnchor() : highWaterSeq(0) {}
};

bool parseClaimLogAnchor(const std::string &json, ClaimLogAnchor *out);
std::string serializeClaimLogAnchor(const ClaimLogAnchor &anchor, const std::string &updatedAt);

// ---------------------------------------------------------------------------------------------
// Startup classification (pure)
// ---------------------------------------------------------------------------------------------
enum StartupDecision
{
	STARTUP_READY,
	STARTUP_INITIALIZE_NEW,
	STARTUP_MIGRATE,
	STARTUP_RECOVERY_REQUIRED
};

struct StartupInput
{
	LoadResult load;
	bool anchorPresent;
	bool anchorParsed;
	ClaimLogAnchor anchor;
	bool journalPresent;
	std::string journalBytes;
	/// classifyJournalIntegrity over the legacy journal, anchor and evidence (used when no log exists).
	CompanionCommandDurabilityCore::JournalIntegrityVerdict legacyVerdict;
	StartupInput() : anchorPresent(false), anchorParsed(false), journalPresent(false) {}
};

struct StartupPlan
{
	StartupDecision decision;
	std::string reason;
	StartupPlan() : decision(STARTUP_RECOVERY_REQUIRED) {}
};

StartupPlan classifyStartup(const StartupInput &input);
const char *startupDecisionToken(StartupDecision decision);

// ---------------------------------------------------------------------------------------------
// Construction of initial logs
// ---------------------------------------------------------------------------------------------
std::string buildNewLogContent(const std::string &instance, const std::string &nowIso);

/// Header + import per consumed id + import_last_claim + session_rejection rows. Fails (false)
/// when the journal does not parse.
bool buildMigrationLogContent(
	const std::string &instance,
	const std::string &nowIso,
	const std::string &journalBytes,
	const std::vector<CompanionCommandDurabilityCore::SessionRejection> &legacyRejections,
	std::string *content);


// ---------------------------------------------------------------------------------------------
// Worker-side I/O
// ---------------------------------------------------------------------------------------------
/// Complete initial log: unique temp, flush, write-through rename (atomic appearance).
bool writeInitialLog(const std::string &logPath, const std::string &content);

enum AppendOutcome
{
	APPEND_ACKNOWLEDGED, ///< written and flushed
	APPEND_FAILED,       ///< verified absent (nothing written, or our partial bytes removed)
	APPEND_UNCERTAIN,    ///< retry durability on the same verified handle
	APPEND_RECOVERY_REQUIRED ///< file identity or the committed prefix is in doubt
};

class OwnedLog;

/// Worker-only append. The log flush and durable witness both precede acknowledgement.
AppendOutcome appendOwnedLog(OwnedLog &log, unsigned long long expectedOffset,
	const std::string &line, bool retry);

/// Appends one framed line at `expectedOffset` (the verified log length) and flushes. On any
/// failure the file is re-read to classify the outcome; a partial write of our own bytes is
/// truncated back to `expectedOffset`.
AppendOutcome appendRecordLine(const std::string &logPath, unsigned long long expectedOffset, const std::string &line);

/// Re-examines an earlier APPEND_UNCERTAIN: flush again if the bytes are present.
AppendOutcome reclassifyUncertainAppend(const std::string &logPath, unsigned long long expectedOffset, const std::string &line);

/// Torn tail: preserve the fragment (flushed) as `<log>.torn-<epoch>`, then truncate the log to
/// `validBytes` (flushed). Returns the preserved name.
bool quarantineTornTail(const std::string &logPath, unsigned long long validBytes, const std::string &fragment,
	std::string *preservedName);

/// Advisory write: temp + plain rename, no flush, no write-through. On failure @p osError (when
/// given) receives the platform error of the failing step (Windows GetLastError, POSIX errno), so a
/// caller can classify a refused rename (AUDIT-10 Package 02, diagnostics only).
bool writeAdvisoryFile(const std::string &path, const std::string &content, unsigned long *osError = 0,
	bool allowSharedDestination = false);
bool renamePlain(const std::string &from, const std::string &to);

/// Result-file projection (advisory: the terminal receipt is already in the log). Keeps the
/// receipt-precedence rule: a terminal for the protected id and digest is never replaced.
enum ProjectionOutcome
{
	PROJECTION_WRITTEN,
	PROJECTION_IDENTICAL,
	PROJECTION_REFUSED_RECEIPT,
	PROJECTION_FAILED
};
ProjectionOutcome projectResultFile(const std::string &resultPath, const std::string &json,
	const std::string &protectedCommandId, const std::string &protectedInboxSha256, unsigned long *osError = 0);

/// Moves `commandPath` to `<backupsDir>/<prefix><id>-<epoch>.json` when it still holds the bytes
/// with `inboxSha256` (a replacement inbox is left alone). Plain rename: the log already records
/// the id, so the move is advisory. Returns true when the inbox is gone or not this command's.
bool quarantineInboxPlain(const std::string &commandPath, const std::string &backupsDir, const std::string &prefix,
	const std::string &commandId, const std::string &inboxSha256);

/// `<prefix><id>-*.json` exists in backups/ for an evidence prefix (targeted lookup).
bool targetedBackupEvidence(const std::string &backupsDir, const std::string &commandId);

unsigned long long fileSizeOrZero(const std::string &path);

// ---------------------------------------------------------------------------------------------
// Startup orchestration (worker side): lock and replay, initialise or migrate, then verify the
// durable witness. Never deletes evidence; the
// legacy journal, legacy anchor and legacy session-rejection ledger are only read.
// ---------------------------------------------------------------------------------------------
struct OpenOutcome
{
	bool ready;
	bool retryable;             ///< storage failure (deferred_storage), not an integrity verdict
	StartupDecision decision;
	std::string reason;
	LoadResult load;            ///< the replayed log when ready
	std::shared_ptr<OwnedLog> ownedLog; ///< verified open handle; accessed only by persistence jobs
	OpenOutcome() : ready(false), retryable(false), decision(STARTUP_RECOVERY_REQUIRED) {}
};

OpenOutcome openClaimLog(const CompanionCommandDurabilityCore::CommandDirectory &d,
	const std::string &nowIso, const std::string &newInstance);

/// Appends one record (seq and instance filled from `index`) and applies it to `index` once the
/// append is acknowledged. `logBytes` is the verified log length, advanced on success.
AppendOutcome appendAndApply(const std::string &logPath, LogIndex *index, unsigned long long *logBytes,
	LogRecord record, std::string *reason);

} // namespace CompanionCommandClaimLog

} // namespace OpenXcom
