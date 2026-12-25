#pragma once
/*
 * Open X-Com Companion — tactical command journal JSON (M1-27D).
 */
#include <string>
#include <vector>

namespace OpenXcom
{

namespace CompanionCommandJournalCore
{

enum AppendJournalResult
{
	JOURNAL_APPEND_OK,
	JOURNAL_APPEND_DUPLICATE,
	JOURNAL_APPEND_INVALID_COMMAND_ID,
	JOURNAL_APPEND_MALFORMED_EXISTING,
	JOURNAL_APPEND_WRITE_FAILED
};

enum JournalReadiness
{
	JOURNAL_READABLE_EMPTY,
	JOURNAL_READABLE,
	JOURNAL_UNREADABLE
};

/// Stage 4 (R03) additive claim record. Absent in journals written by older engines.
struct LastClaimRecord
{
	std::string commandId;
	std::string sessionId;
	std::string commandType;
	int turn;
	std::string inboxSha256;
	long long claimSeq;
	std::string claimedAt;
	std::string phase; ///< claimed | terminal_promoted | tombstoned_not_executed | terminal_uncertain_promoted
	std::string resultSha256;
};

struct CommandJournalDocument
{
	int schemaVersion;
	std::vector<std::string> commandIds;
	/// Stage 4 additive fields (schema_version stays 1; old engines ignore them).
	std::string journalInstance; ///< empty: absent (new-format field never written or stripped)
	long long claimSeq;
	bool hasLastClaim;
	LastClaimRecord lastClaim;
};

bool parseCommandJournalJson(const std::string &json, CommandJournalDocument *out);

std::string serializeCommandJournalJson(const CommandJournalDocument &doc);

bool journalDocumentContainsCommandId(const CommandJournalDocument &doc, const std::string &commandId);

AppendJournalResult appendCommandId(CommandJournalDocument *doc, const std::string &commandId);

AppendJournalResult appendCommandJournalEntry(const std::string &journalPath, const std::string &commandId);

JournalReadiness classifyExistingJournalJson(const std::string &journalJson);

bool journalJsonContainsCommandId(const std::string &journalJson, const std::string &commandId);

} // namespace CompanionCommandJournalCore

} // namespace OpenXcom
