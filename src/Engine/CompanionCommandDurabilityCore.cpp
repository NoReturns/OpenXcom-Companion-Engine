/*
 * Open X-Com Companion — tactical command durability (REMEDIATION-P0 Stage 4, R03).
 * See CompanionCommandDurabilityCore.h.
 */
#include "CompanionCommandDurabilityCore.h"
#include "CompanionCommandCore.h"
#include "CompanionCommandJournalCore.h"
#include "CompanionJsonLite.h"
#include "CompanionSha256.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <random>
#include <sstream>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace OpenXcom
{

namespace CompanionCommandDurabilityCore
{

namespace
{

using CompanionCommandJournalCore::CommandJournalDocument;
using CompanionCommandJournalCore::LastClaimRecord;

const char *const BACKUP_PREFIXES[] = { "consumed-", "foreign-session-", "withdrawn-" };

std::string joinDir(const std::string &dir, const std::string &name)
{
#ifdef _WIN32
	const char sep = '\\';
#else
	const char sep = '/';
#endif
	if (dir.empty())
	{
		return name;
	}
	const char last = dir[dir.size() - 1];
	if (last == '\\' || last == '/')
	{
		return dir + name;
	}
	return dir + sep + name;
}

std::string jsonEscape(const std::string &value)
{
	std::string out;
	out.reserve(value.size());
	for (std::string::size_type i = 0; i < value.size(); ++i)
	{
		const char ch = value[i];
		if (ch == '"' || ch == '\\')
		{
			out += '\\';
			out += ch;
		}
		else if (static_cast<unsigned char>(ch) < 0x20)
		{
			out += ' ';
		}
		else
		{
			out += ch;
		}
	}
	return out;
}

/// Copies the JSON object or array starting at `pos`, honouring strings.
bool extractJsonContainerAt(const std::string &json, std::string::size_type pos, std::string *out)
{
	if (pos >= json.size() || (json[pos] != '{' && json[pos] != '['))
	{
		return false;
	}
	int depth = 0;
	bool inString = false;
	for (std::string::size_type i = pos; i < json.size(); ++i)
	{
		const char ch = json[i];
		if (inString)
		{
			if (ch == '\\')
			{
				++i;
			}
			else if (ch == '"')
			{
				inString = false;
			}
			continue;
		}
		if (ch == '"')
		{
			inString = true;
		}
		else if (ch == '{' || ch == '[')
		{
			++depth;
		}
		else if (ch == '}' || ch == ']')
		{
			--depth;
			if (depth == 0)
			{
				*out = json.substr(pos, i - pos + 1);
				return true;
			}
		}
	}
	return false;
}

/// Top-level objects of a JSON array text.
bool splitJsonArrayObjects(const std::string &arrayText, std::vector<std::string> *out)
{
	if (arrayText.empty() || arrayText[0] != '[')
	{
		return false;
	}
	std::string::size_type pos = 1;
	while (pos < arrayText.size())
	{
		const char ch = arrayText[pos];
		if (ch == '{')
		{
			std::string object;
			if (!extractJsonContainerAt(arrayText, pos, &object))
			{
				return false;
			}
			out->push_back(object);
			pos += object.size();
			continue;
		}
		if (ch == ']')
		{
			return true;
		}
		if (ch != ',' && ch != ' ' && ch != '\n' && ch != '\r' && ch != '\t')
		{
			return false;
		}
		++pos;
	}
	return false;
}

std::string uniqueTempPath(const std::string &path)
{
	static unsigned long counter = 0;
	++counter;
	std::ostringstream name;
#ifdef _WIN32
	name << path << ".companion." << GetCurrentProcessId() << "." << GetTickCount64() << "." << counter << ".tmp";
#else
	name << path << ".companion." << getpid() << "." << counter << ".tmp";
#endif
	return name.str();
}

bool writeNewFile(const std::string &tmp, const std::string &content, bool flush)
{
#ifdef _WIN32
	HANDLE handle = CreateFileA(tmp.c_str(), GENERIC_WRITE, 0, 0, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, 0);
	if (handle == INVALID_HANDLE_VALUE)
	{
		return false;
	}
	BOOL ok = TRUE;
	if (!content.empty())
	{
		DWORD written = 0;
		ok = WriteFile(handle, content.data(), static_cast<DWORD>(content.size()), &written, 0) &&
			written == static_cast<DWORD>(content.size());
	}
	if (ok && flush)
	{
		ok = FlushFileBuffers(handle);
	}
	if (!CloseHandle(handle))
	{
		ok = FALSE;
	}
	if (!ok)
	{
		DeleteFileA(tmp.c_str());
	}
	return ok != FALSE;
#else
	const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
	if (fd < 0)
	{
		return false;
	}
	bool ok = true;
	std::string::size_type off = 0;
	while (ok && off < content.size())
	{
		const ssize_t n = write(fd, content.data() + off, content.size() - off);
		if (n <= 0)
		{
			ok = false;
		}
		else
		{
			off += static_cast<std::string::size_type>(n);
		}
	}
	if (ok && flush && fsync(fd) != 0)
	{
		ok = false;
	}
	if (close(fd) != 0)
	{
		ok = false;
	}
	if (!ok)
	{
		unlink(tmp.c_str());
	}
	return ok;
#endif
}

bool replaceWriteThrough(const std::string &from, const std::string &to)
{
#ifdef _WIN32
	return MoveFileExA(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
	return std::rename(from.c_str(), to.c_str()) == 0;
#endif
}

void removeFile(const std::string &path)
{
#ifdef _WIN32
	DeleteFileA(path.c_str());
#else
	std::remove(path.c_str());
#endif
}

bool faultEnabled(const char *prefix, const char *suffix)
{
#ifdef COMPANION_FAULT_INJECTION
	if (prefix == 0)
	{
		return false;
	}
	const std::string name = std::string(prefix) + suffix;
	return faultPoint(name.c_str());
#else
	(void)prefix;
	(void)suffix;
	return false;
#endif
}

bool parseJournal(const std::string &bytes, CommandJournalDocument *doc)
{
	*doc = CommandJournalDocument();
	if (bytes.empty())
	{
		return false;
	}
	return CompanionCommandJournalCore::parseCommandJournalJson(bytes, doc);
}

bool containsId(const CommandJournalDocument &doc, const std::string &commandId)
{
	return CompanionCommandJournalCore::journalDocumentContainsCommandId(doc, commandId);
}

ClaimReport writeClaim(const ClaimRequest &request, const char *phase, const char *faultPrefix)
{
	ClaimReport report = {};
	report.outcome = CLAIM_FAILED;
	if (!CompanionCommandCore::isValidCommandIdFormat(request.commandId))
	{
		return report;
	}
	CommandJournalDocument doc = {};
	if (request.preExisted && !request.preBytes.empty())
	{
		if (!parseJournal(request.preBytes, &doc))
		{
			return report;
		}
	}
	else
	{
		doc.schemaVersion = 1;
	}
	if (containsId(doc, request.commandId))
	{
		report.outcome = CLAIM_EXISTING;
		return report;
	}
	const std::vector<std::string>::size_type preCount = doc.commandIds.size();
	doc.claimSeq += 1;
	doc.commandIds.push_back(request.commandId);
	doc.hasLastClaim = true;
	LastClaimRecord &claim = doc.lastClaim;
	claim = LastClaimRecord();
	claim.commandId = request.commandId;
	claim.sessionId = request.sessionId;
	claim.commandType = request.commandType;
	claim.turn = request.turn;
	claim.inboxSha256 = request.inboxSha256;
	claim.claimSeq = doc.claimSeq;
	claim.claimedAt = request.claimedAt;
	claim.phase = phase;
	const std::string serialized = CompanionCommandJournalCore::serializeCommandJournalJson(doc);
	const DurableWriteReport write = writeFileVerified(
		request.journalPath, serialized, request.preExisted, request.preBytes, faultPrefix);
	report.postBytes = write.postBytes;
	report.postReadable = write.postReadable;
	report.claimSeq = doc.claimSeq;
	if (write.outcome == DURABLE_WRITE_FAILED)
	{
		report.outcome = CLAIM_FAILED;
		return report;
	}
	if (write.outcome == DURABLE_WRITE_UNCERTAIN)
	{
		report.outcome = CLAIM_UNCERTAIN;
		return report;
	}
	CommandJournalDocument post = {};
	if (!parseJournal(write.postBytes, &post) || !containsId(post, request.commandId) ||
	    post.commandIds.size() != preCount + 1 || !post.hasLastClaim ||
	    post.lastClaim.commandId != request.commandId)
	{
		report.outcome = CLAIM_UNCERTAIN;
		return report;
	}
	report.outcome = CLAIM_ACQUIRED;
	return report;
}

long long unixMillisNow()
{
	return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::system_clock::now().time_since_epoch()).count());
}

} // namespace

#ifdef COMPANION_FAULT_INJECTION
bool faultPoint(const char *name)
{
	if (name == 0)
	{
		return false;
	}
	const char *env = std::getenv("COMPANION_FAULT_POINT");
	if (env == 0 || *env == 0)
	{
		return false;
	}
	const std::string list = std::string(",") + env + ",";
	return list.find(std::string(",") + name + ",") != std::string::npos;
}

void faultKillPoint(const char *name)
{
	if (!faultPoint(name))
	{
		return;
	}
	std::fflush(0);
#ifdef _WIN32
	TerminateProcess(GetCurrentProcess(), 77);
#else
	_exit(77);
#endif
}
#endif

// ----------------------------------------------------------------------------------------------
// Persistence
// ----------------------------------------------------------------------------------------------

bool readFileBytes(const std::string &path, std::string *out)
{
	std::ifstream in(path.c_str(), std::ios::in | std::ios::binary);
	if (!in)
	{
		return false;
	}
	std::ostringstream ss;
	ss << in.rdbuf();
	if (in.bad())
	{
		return false;
	}
	*out = ss.str();
	return true;
}

bool fileExists(const std::string &path)
{
#ifdef _WIN32
	const DWORD attributes = GetFileAttributesA(path.c_str());
	return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
#else
	struct stat st;
	return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
#endif
}

DurableWriteReport writeFileVerified(
	const std::string &path,
	const std::string &content,
	bool preExisted,
	const std::string &preBytes,
	const char *faultPrefix)
{
	DurableWriteReport report = {};
	report.outcome = DURABLE_WRITE_FAILED;
	const std::string tmp = uniqueTempPath(path);
	if (faultEnabled(faultPrefix, "_write_fail") || !writeNewFile(tmp, content, true))
	{
		removeFile(tmp);
		report.postReadable = readFileBytes(path, &report.postBytes);
		return report;
	}
	bool renamed = false;
	if (faultEnabled(faultPrefix, "_rename_fail"))
	{
		removeFile(tmp);
	}
	else if (faultEnabled(faultPrefix, "_rename_fail_applied"))
	{
		// The rename takes effect but the call reports failure (UNCERTAIN case of §6.3.3).
		replaceWriteThrough(tmp, path);
		renamed = false;
	}
	else
	{
		renamed = replaceWriteThrough(tmp, path);
		if (!renamed)
		{
			removeFile(tmp);
		}
	}
	std::string post;
	const bool readable = !faultEnabled(faultPrefix, "_readback_fail") && readFileBytes(path, &post);
	report.postReadable = readable;
	report.postBytes = post;
	if (renamed)
	{
		report.outcome = readable && post == content ? DURABLE_WRITE_OK : DURABLE_WRITE_UNCERTAIN;
		return report;
	}
	if (preExisted && readable && post == preBytes)
	{
		report.outcome = DURABLE_WRITE_FAILED;
	}
	else if (!preExisted && !fileExists(path) && !faultEnabled(faultPrefix, "_readback_fail"))
	{
		report.outcome = DURABLE_WRITE_FAILED;
	}
	else
	{
		report.outcome = DURABLE_WRITE_UNCERTAIN;
	}
	return report;
}

bool writeFileFlushed(const std::string &path, const std::string &content, bool flush)
{
	const std::string tmp = uniqueTempPath(path);
	if (!writeNewFile(tmp, content, flush))
	{
		return false;
	}
	if (!replaceWriteThrough(tmp, path))
	{
		removeFile(tmp);
		return false;
	}
	return true;
}

bool renameWriteThrough(const std::string &from, const std::string &to)
{
#ifdef _WIN32
	return MoveFileExA(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH) != 0;
#else
	return std::rename(from.c_str(), to.c_str()) == 0;
#endif
}

CommandDirectory commandDirectoryFor(const std::string &snapshotDir)
{
	CommandDirectory d;
	d.dir = snapshotDir;
	d.commandPath = joinDir(snapshotDir, "tactical-command.json");
	d.resultPath = joinDir(snapshotDir, "tactical-result.json");
	d.journalPath = joinDir(snapshotDir, "tactical-command-journal.json");
	d.anchorPath = joinDir(snapshotDir, "tactical-command-journal.anchor");
	d.engineStatePath = joinDir(snapshotDir, "tactical-command-engine-state.json");
	d.sessionRejectionsPath = joinDir(snapshotDir, "tactical-command-session-rejections.json");
	d.withdrawPath = joinDir(snapshotDir, "tactical-command-withdraw.json");
	d.backupsDir = joinDir(snapshotDir, "backups");
	return d;
}

// ----------------------------------------------------------------------------------------------
// Anchor
// ----------------------------------------------------------------------------------------------

bool parseAnchorJson(const std::string &json, JournalAnchor *out)
{
	*out = JournalAnchor();
	int schema = 0;
	if (!CompanionJsonLite::extractJsonIntField(json, "schema_version", &schema) || schema != 1)
	{
		return false;
	}
	if (!CompanionJsonLite::extractJsonStringField(json, "journal_instance", &out->journalInstance) ||
	    out->journalInstance.empty())
	{
		return false;
	}
	CompanionJsonLite::extractJsonStringField(json, "created_at", &out->createdAt);
	if (!CompanionJsonLite::extractJsonInt64Field(json, "entries_at_creation", &out->entriesAtCreation) ||
	    !CompanionJsonLite::extractJsonInt64Field(json, "high_water_claim_seq", &out->highWaterClaimSeq))
	{
		return false;
	}
	CompanionJsonLite::extractJsonStringField(json, "high_water_command_id", &out->highWaterCommandId);
	return true;
}

std::string serializeAnchorJson(const JournalAnchor &anchor)
{
	std::ostringstream json;
	json << "{\n"
	     << "  \"schema_version\": 1,\n"
	     << "  \"journal_instance\": \"" << jsonEscape(anchor.journalInstance) << "\",\n"
	     << "  \"created_at\": \"" << jsonEscape(anchor.createdAt) << "\",\n"
	     << "  \"entries_at_creation\": " << anchor.entriesAtCreation << ",\n"
	     << "  \"high_water_claim_seq\": " << anchor.highWaterClaimSeq << ",\n"
	     << "  \"high_water_command_id\": \"" << jsonEscape(anchor.highWaterCommandId) << "\"\n"
	     << "}\n";
	return json.str();
}

// ----------------------------------------------------------------------------------------------
// Evidence
// ----------------------------------------------------------------------------------------------

bool isTerminalResultStatus(const std::string &status)
{
	return status == "COMPLETED" || status == "REJECTED" || status == "INTERRUPTED" || status == "FAILED";
}

bool isUnresolvedClaimPhase(const std::string &phase)
{
	return phase == "claimed";
}

ResultEvidence readResultEvidence(const std::string &resultJson)
{
	ResultEvidence e = {};
	e.present = !resultJson.empty();
	if (!e.present)
	{
		return e;
	}
	e.parsed = CompanionJsonLite::extractJsonStringField(resultJson, "command_id", &e.commandId) &&
		CompanionJsonLite::extractJsonStringField(resultJson, "status", &e.status);
	CompanionJsonLite::extractJsonStringField(resultJson, "inbox_sha256", &e.inboxSha256);
	CompanionJsonLite::extractJsonStringField(resultJson, "session_id", &e.sessionId);
	CompanionJsonLite::extractJsonStringField(resultJson, "command_type", &e.commandType);
	return e;
}

std::vector<std::string> listBackupEvidenceIds(const std::string &backupsDir)
{
	std::vector<std::string> names;
#ifdef _WIN32
	WIN32_FIND_DATAA data;
	const std::string pattern = joinDir(backupsDir, "*.json");
	HANDLE find = FindFirstFileA(pattern.c_str(), &data);
	if (find != INVALID_HANDLE_VALUE)
	{
		do
		{
			if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
			{
				names.push_back(data.cFileName);
			}
		} while (FindNextFileA(find, &data));
		FindClose(find);
	}
#else
	DIR *dir = opendir(backupsDir.c_str());
	if (dir != 0)
	{
		for (struct dirent *entry = readdir(dir); entry != 0; entry = readdir(dir))
		{
			names.push_back(entry->d_name);
		}
		closedir(dir);
	}
#endif
	std::vector<std::string> ids;
	for (std::vector<std::string>::size_type i = 0; i < names.size(); ++i)
	{
		const std::string &name = names[i];
		for (size_t p = 0; p < sizeof(BACKUP_PREFIXES) / sizeof(BACKUP_PREFIXES[0]); ++p)
		{
			const std::string prefix = BACKUP_PREFIXES[p];
			if (name.compare(0, prefix.size(), prefix) != 0)
			{
				continue;
			}
			// <prefix><command_id>-<epoch millis>.json
			const std::string::size_type dot = name.rfind(".json");
			const std::string::size_type dash = name.rfind('-', dot);
			if (dot == std::string::npos || dash == std::string::npos || dash <= prefix.size())
			{
				continue;
			}
			const std::string id = name.substr(prefix.size(), dash - prefix.size());
			if (CompanionCommandCore::isValidCommandIdFormat(id))
			{
				ids.push_back(id);
			}
		}
	}
	return ids;
}

bool backupEvidenceExistsFor(const std::string &backupsDir, const std::string &commandId)
{
	const std::vector<std::string> ids = listBackupEvidenceIds(backupsDir);
	for (std::vector<std::string>::size_type i = 0; i < ids.size(); ++i)
	{
		if (ids[i] == commandId)
		{
			return true;
		}
	}
	return false;
}

// ----------------------------------------------------------------------------------------------
// Journal integrity
// ----------------------------------------------------------------------------------------------

JournalIntegrityVerdict classifyJournalIntegrity(const JournalIntegrityInput &input)
{
	JournalIntegrityVerdict v;
	v.integrity = JOURNAL_INTEGRITY_RECOVERY_REQUIRED;
	CommandJournalDocument doc = {};
	const bool journalNonEmpty = input.journalPresent && !input.journalBytes.empty();
	const bool journalUsable = journalNonEmpty && parseJournal(input.journalBytes, &doc);
	if (journalNonEmpty && !journalUsable)
	{
		v.reason = "journal_unreadable";
		return v;
	}
	const bool resultNamesId = input.result.parsed && CompanionCommandCore::isValidCommandIdFormat(input.result.commandId);
	if (!input.anchorPresent)
	{
		if (!journalUsable)
		{
			if (resultNamesId || !input.backupEvidenceIds.empty() || input.sessionRejectionsPresent)
			{
				v.reason = "journal_absent_with_evidence";
				return v;
			}
			v.integrity = JOURNAL_INTEGRITY_NEW;
			v.reason = "new";
			return v;
		}
		// Adoption (§18.4.3): every surviving piece of evidence must be consistent.
		// A REJECTED result that is not journaled is a structural (unclaimed) rejection and
		// carries no execution evidence; any other result status for an unjournaled id does.
		if (resultNamesId && input.result.status != "REJECTED" && !containsId(doc, input.result.commandId))
		{
			v.reason = "adoption_contradicted_by_result";
			return v;
		}
		for (std::vector<std::string>::size_type i = 0; i < input.backupEvidenceIds.size(); ++i)
		{
			if (!containsId(doc, input.backupEvidenceIds[i]))
			{
				v.reason = "adoption_contradicted_by_backup";
				return v;
			}
		}
		v.integrity = JOURNAL_INTEGRITY_ADOPT;
		v.reason = "adopt";
		return v;
	}
	JournalAnchor anchor;
	if (!parseAnchorJson(input.anchorBytes, &anchor))
	{
		v.reason = "anchor_unreadable";
		return v;
	}
	if (!journalUsable)
	{
		v.reason = "journal_lost";
		return v;
	}
	const long long entries = static_cast<long long>(doc.commandIds.size());
	const bool hasHighWaterId = anchor.highWaterCommandId.empty() || containsId(doc, anchor.highWaterCommandId);
	if (doc.journalInstance.empty())
	{
		// Rewritten by an older engine, which strips the additive fields (rollback, §12).
		if (hasHighWaterId && entries >= anchor.entriesAtCreation)
		{
			v.integrity = JOURNAL_INTEGRITY_ADOPT;
			v.reason = "adopt_stripped";
			return v;
		}
		v.reason = "journal_stripped_inconsistent";
		return v;
	}
	if (doc.journalInstance != anchor.journalInstance)
	{
		v.reason = "journal_replaced";
		return v;
	}
	if (!hasHighWaterId || entries < anchor.entriesAtCreation)
	{
		v.reason = "journal_truncated";
		return v;
	}
	if (doc.claimSeq < anchor.highWaterClaimSeq)
	{
		v.reason = "journal_rolled_back";
		return v;
	}
	v.integrity = JOURNAL_INTEGRITY_OK;
	v.reason = "ok";
	return v;
}

// ----------------------------------------------------------------------------------------------
// Claim gate
// ----------------------------------------------------------------------------------------------

ClaimGateDecision evaluateClaimGate(const ClaimGateInput &in)
{
	const ResultEvidence &r = in.result;
	const bool resultForId = r.parsed && r.commandId == in.commandId;
	const bool resultTerminal = resultForId && isTerminalResultStatus(r.status);
	const bool matchingReceipt = resultTerminal && !r.inboxSha256.empty() && r.inboxSha256 == in.inboxSha256;
	const bool legacyReceipt = resultTerminal && r.inboxSha256.empty() &&
		r.sessionId == in.sessionId && r.commandType == in.commandType;
	const bool digestConflict = resultForId && !r.inboxSha256.empty() && r.inboxSha256 != in.inboxSha256;

	// G3: single unresolved claim.
	if (in.lastClaimPresent && isUnresolvedClaimPhase(in.lastClaimPhase) && in.lastClaimCommandId != in.commandId)
	{
		return CLAIM_GATE_WAIT_OTHER_CLAIM;
	}
	if (in.journaled)
	{
		if (in.pinnedTerminalForId)
		{
			return matchingReceipt ? CLAIM_GATE_NO_OP : CLAIM_GATE_REPROMOTE_PINNED;
		}
		if (in.inFlightForId)
		{
			return CLAIM_GATE_WAIT_IN_FLIGHT;
		}
		if (digestConflict)
		{
			return CLAIM_GATE_CONFLICT_PRESERVE;
		}
		if (matchingReceipt || legacyReceipt)
		{
			return CLAIM_GATE_NO_OP;
		}
		if (in.lastClaimPresent && in.lastClaimCommandId == in.commandId && isUnresolvedClaimPhase(in.lastClaimPhase))
		{
			return CLAIM_GATE_RESOLVE_LAST_CLAIM;
		}
		return CLAIM_GATE_CONSUMED_NOTE;
	}
	// Not journaled: every other piece of execution evidence blocks the claim (§18.4.1).
	if (resultForId)
	{
		if (digestConflict)
		{
			return CLAIM_GATE_CONFLICT_PRESERVE;
		}
		if (matchingReceipt || legacyReceipt)
		{
			return CLAIM_GATE_NO_OP;
		}
		if (resultTerminal)
		{
			// A legacy terminal for the id with another session or type is not this command's
			// receipt (C10), but it is still evidence about the id: never execute.
			return CLAIM_GATE_CONFLICT_PRESERVE;
		}
		return CLAIM_GATE_RECOVERY_REQUIRED; // EXECUTING (or other open status) without a claim
	}
	// A command refused for its own session (its foreign-session quarantine copy is also in
	// backups/) is refused again, not escalated (§18.4.5).
	if (in.sessionRejectedForId)
	{
		return CLAIM_GATE_SESSION_REJECTED;
	}
	if (in.backupEvidenceForId || in.engineStateTombstonedForId)
	{
		return CLAIM_GATE_RECOVERY_REQUIRED;
	}
	return CLAIM_GATE_PROCEED;
}

const char *claimGateDecisionToken(ClaimGateDecision decision)
{
	switch (decision)
	{
	case CLAIM_GATE_PROCEED: return "proceed";
	case CLAIM_GATE_NO_OP: return "no_op_receipt";
	case CLAIM_GATE_CONFLICT_PRESERVE: return "conflict_preserve";
	case CLAIM_GATE_REPROMOTE_PINNED: return "repromote_pinned";
	case CLAIM_GATE_WAIT_IN_FLIGHT: return "wait_in_flight";
	case CLAIM_GATE_RESOLVE_LAST_CLAIM: return "resolve_last_claim";
	case CLAIM_GATE_CONSUMED_NOTE: return "consumed_receipt_superseded";
	case CLAIM_GATE_RECOVERY_REQUIRED: return "execution_evidence_without_claim";
	case CLAIM_GATE_WAIT_OTHER_CLAIM: return "wait_other_claim";
	case CLAIM_GATE_SESSION_REJECTED: return "session_rejected_earlier";
	}
	return "unknown";
}

// ----------------------------------------------------------------------------------------------
// Claim acquisition and journal maintenance
// ----------------------------------------------------------------------------------------------

ClaimReport acquireClaim(const ClaimRequest &request)
{
	return writeClaim(request, "claimed", COMPANION_FAULT_PREFIX("claim"));
}

ClaimReport tombstoneCommandId(const ClaimRequest &request)
{
	return writeClaim(request, "tombstoned_not_executed", COMPANION_FAULT_PREFIX("tombstone"));
}

UncertainClaimResolution resolveUncertainClaim(
	const std::string &journalPath, const std::string &preBytes, bool preExisted, const std::string &commandId)
{
	std::string bytes;
	const bool readable = readFileBytes(journalPath, &bytes);
	if (!readable)
	{
		if (!preExisted && !fileExists(journalPath))
		{
			return UNCERTAIN_CLAIM_FAILED;
		}
		return UNCERTAIN_CLAIM_RECOVERY;
	}
	CommandJournalDocument doc = {};
	if (!parseJournal(bytes, &doc))
	{
		return UNCERTAIN_CLAIM_RECOVERY;
	}
	if (containsId(doc, commandId))
	{
		return UNCERTAIN_CLAIM_TOMBSTONED;
	}
	if (preExisted && bytes == preBytes)
	{
		return UNCERTAIN_CLAIM_FAILED;
	}
	return UNCERTAIN_CLAIM_STILL_UNCERTAIN;
}

bool updateLastClaimPhase(
	const std::string &journalPath, const std::string &commandId, const std::string &phase, const std::string &resultSha256)
{
	std::string bytes;
	if (!readFileBytes(journalPath, &bytes))
	{
		return false;
	}
	CommandJournalDocument doc = {};
	if (!parseJournal(bytes, &doc) || !doc.hasLastClaim || doc.lastClaim.commandId != commandId)
	{
		return false;
	}
	if (doc.lastClaim.phase == phase && doc.lastClaim.resultSha256 == resultSha256)
	{
		return true;
	}
	doc.lastClaim.phase = phase;
	doc.lastClaim.resultSha256 = resultSha256;
	return writeFileFlushed(journalPath, CompanionCommandJournalCore::serializeCommandJournalJson(doc), false);
}

bool initializeJournalAndAnchor(const std::string &journalPath, const std::string &anchorPath, const std::string &nowIso)
{
	CommandJournalDocument doc = {};
	doc.schemaVersion = 1;
	doc.journalInstance = newJournalInstanceId();
	doc.claimSeq = 0;
	const std::string serialized = CompanionCommandJournalCore::serializeCommandJournalJson(doc);
	const DurableWriteReport write = writeFileVerified(journalPath, serialized, false, std::string(), COMPANION_FAULT_PREFIX("journal_init"));
	if (write.outcome != DURABLE_WRITE_OK)
	{
		return false;
	}
	COMPANION_FAULT_KILL("kill_after_journal_init");
	JournalAnchor anchor;
	anchor.journalInstance = doc.journalInstance;
	anchor.createdAt = nowIso;
	anchor.entriesAtCreation = 0;
	anchor.highWaterClaimSeq = 0;
	return writeFileFlushed(anchorPath, serializeAnchorJson(anchor), true);
}

bool adoptJournal(const std::string &journalPath, const std::string &anchorPath, const std::string &nowIso)
{
	std::string bytes;
	if (!readFileBytes(journalPath, &bytes))
	{
		return false;
	}
	CommandJournalDocument doc = {};
	if (!parseJournal(bytes, &doc))
	{
		return false;
	}
	JournalAnchor anchor;
	std::string anchorBytes;
	const bool anchorPresent = readFileBytes(anchorPath, &anchorBytes) && parseAnchorJson(anchorBytes, &anchor);
	const long long entries = static_cast<long long>(doc.commandIds.size());
	if (anchorPresent)
	{
		// Stripped by an older engine: restore the instance the anchor already vouches for.
		doc.journalInstance = anchor.journalInstance;
		if (doc.claimSeq < anchor.highWaterClaimSeq)
		{
			doc.claimSeq = anchor.highWaterClaimSeq;
		}
		if (doc.claimSeq < entries)
		{
			doc.claimSeq = entries;
		}
	}
	else
	{
		if (doc.journalInstance.empty())
		{
			doc.journalInstance = newJournalInstanceId();
		}
		if (doc.claimSeq < entries)
		{
			doc.claimSeq = entries;
		}
	}
	const std::string serialized = CompanionCommandJournalCore::serializeCommandJournalJson(doc);
	if (serialized != bytes)
	{
		const DurableWriteReport write = writeFileVerified(journalPath, serialized, true, bytes, COMPANION_FAULT_PREFIX("journal_adopt"));
		if (write.outcome != DURABLE_WRITE_OK)
		{
			return false;
		}
	}
	if (anchorPresent)
	{
		return true;
	}
	anchor = JournalAnchor();
	anchor.journalInstance = doc.journalInstance;
	anchor.createdAt = nowIso;
	anchor.entriesAtCreation = entries;
	anchor.highWaterClaimSeq = doc.claimSeq;
	anchor.highWaterCommandId = doc.hasLastClaim ? doc.lastClaim.commandId
		: (doc.commandIds.empty() ? std::string() : doc.commandIds.back());
	return writeFileFlushed(anchorPath, serializeAnchorJson(anchor), true);
}

bool advanceAnchorHighWater(const std::string &anchorPath, long long claimSeq, const std::string &commandId)
{
	std::string bytes;
	JournalAnchor anchor;
	if (!readFileBytes(anchorPath, &bytes) || !parseAnchorJson(bytes, &anchor))
	{
		return false;
	}
	if (claimSeq <= anchor.highWaterClaimSeq)
	{
		return true;
	}
	anchor.highWaterClaimSeq = claimSeq;
	anchor.highWaterCommandId = commandId;
	return writeFileFlushed(anchorPath, serializeAnchorJson(anchor), true);
}

// ----------------------------------------------------------------------------------------------
// Result promotion
// ----------------------------------------------------------------------------------------------

PromoteOutcome promoteResultFile(const PromoteRequest &request)
{
	std::string existing;
	const bool existed = readFileBytes(request.resultPath, &existing);
	if (existed && existing == request.json)
	{
		return PROMOTE_IDENTICAL;
	}
	if (existed && !request.protectedCommandId.empty())
	{
		const ResultEvidence prior = readResultEvidence(existing);
		if (prior.parsed && prior.commandId == request.protectedCommandId &&
		    prior.inboxSha256 == request.protectedInboxSha256 && isTerminalResultStatus(prior.status))
		{
			return PROMOTE_REFUSED_RECEIPT;
		}
	}
	const DurableWriteReport write = writeFileVerified(
		request.resultPath, request.json, existed, existing, COMPANION_FAULT_PREFIX("promote"));
	switch (write.outcome)
	{
	case DURABLE_WRITE_OK: return PROMOTE_OK;
	case DURABLE_WRITE_FAILED: return PROMOTE_FAILED;
	default: return PROMOTE_UNCERTAIN;
	}
}

// ----------------------------------------------------------------------------------------------
// Session-scoped rejection ledger
// ----------------------------------------------------------------------------------------------

bool parseSessionRejections(const std::string &json, std::vector<SessionRejection> *out)
{
	out->clear();
	if (json.empty())
	{
		return true;
	}
	int schema = 0;
	if (!CompanionJsonLite::extractJsonIntField(json, "schema_version", &schema) || schema != 1)
	{
		return false;
	}
	std::string::size_type pos = 0;
	if (!CompanionJsonLite::findJsonKeyValueStart(json, "rejections", &pos))
	{
		return false;
	}
	std::string arrayText;
	std::vector<std::string> objects;
	if (!extractJsonContainerAt(json, pos, &arrayText) || !splitJsonArrayObjects(arrayText, &objects))
	{
		return false;
	}
	for (std::vector<std::string>::size_type i = 0; i < objects.size(); ++i)
	{
		SessionRejection row;
		if (!CompanionJsonLite::extractJsonStringField(objects[i], "session_id", &row.sessionId) ||
		    !CompanionJsonLite::extractJsonStringField(objects[i], "command_id", &row.commandId))
		{
			return false;
		}
		CompanionJsonLite::extractJsonStringField(objects[i], "inbox_sha256", &row.inboxSha256);
		CompanionJsonLite::extractJsonStringField(objects[i], "reason", &row.reason);
		CompanionJsonLite::extractJsonStringField(objects[i], "at", &row.at);
		out->push_back(row);
	}
	return true;
}

std::string serializeSessionRejections(const std::vector<SessionRejection> &rows)
{
	std::ostringstream json;
	json << "{\n  \"schema_version\": 1,\n  \"rejections\": [";
	for (std::vector<SessionRejection>::size_type i = 0; i < rows.size(); ++i)
	{
		const SessionRejection &r = rows[i];
		json << (i == 0 ? "\n" : ",\n")
		     << "    {\"session_id\": \"" << jsonEscape(r.sessionId) << "\""
		     << ", \"command_id\": \"" << jsonEscape(r.commandId) << "\""
		     << ", \"inbox_sha256\": \"" << jsonEscape(r.inboxSha256) << "\""
		     << ", \"reason\": \"" << jsonEscape(r.reason) << "\""
		     << ", \"at\": \"" << jsonEscape(r.at) << "\"}";
	}
	json << (rows.empty() ? "]\n}\n" : "\n  ]\n}\n");
	return json.str();
}

bool sessionRejectionsContain(
	const std::vector<SessionRejection> &rows, const std::string &sessionId, const std::string &commandId)
{
	for (std::vector<SessionRejection>::size_type i = 0; i < rows.size(); ++i)
	{
		if (rows[i].sessionId == sessionId && rows[i].commandId == commandId)
		{
			return true;
		}
	}
	return false;
}

bool recordSessionRejection(const std::string &path, const SessionRejection &row)
{
	std::string bytes;
	std::vector<SessionRejection> rows;
	if (readFileBytes(path, &bytes) && !parseSessionRejections(bytes, &rows))
	{
		return false; // never overwrite a ledger we cannot read
	}
	if (sessionRejectionsContain(rows, row.sessionId, row.commandId))
	{
		return true;
	}
	rows.push_back(row);
	if (COMPANION_FAULT("session_rejection_write_fail"))
	{
		return false;
	}
	return writeFileFlushed(path, serializeSessionRejections(rows), true);
}

// ----------------------------------------------------------------------------------------------
// Engine state
// ----------------------------------------------------------------------------------------------

EngineProcessIdentity currentEngineProcessIdentity()
{
	EngineProcessIdentity identity = {};
#ifdef _WIN32
	identity.pid = GetCurrentProcessId();
	FILETIME creation, exitTime, kernel, user;
	if (GetProcessTimes(GetCurrentProcess(), &creation, &exitTime, &kernel, &user))
	{
		ULARGE_INTEGER value;
		value.LowPart = creation.dwLowDateTime;
		value.HighPart = creation.dwHighDateTime;
		// FILETIME is 100 ns since 1601-01-01; convert to Unix epoch milliseconds.
		identity.creationMs = static_cast<long long>((value.QuadPart - 116444736000000000ULL) / 10000ULL);
	}
#else
	identity.pid = static_cast<unsigned long>(getpid());
	identity.creationMs = 0;
#endif
	return identity;
}

std::string serializeEngineState(const EngineProcessIdentity &identity, const EngineStateRecord &record)
{
	std::ostringstream json;
	json << "{\n"
	     << "  \"schema_version\": 1,\n"
	     << "  \"engine_pid\": " << identity.pid << ",\n"
	     << "  \"engine_creation_ms\": " << identity.creationMs << ",\n"
	     << "  \"session_id\": \"" << jsonEscape(record.sessionId) << "\",\n"
	     << "  \"command_id\": \"" << jsonEscape(record.commandId) << "\",\n"
	     << "  \"inbox_sha256\": \"" << jsonEscape(record.inboxSha256) << "\",\n"
	     << "  \"state\": \"" << jsonEscape(record.state) << "\",\n"
	     << "  \"reason\": \"" << jsonEscape(record.reason) << "\",\n"
	     << "  \"withdraw_ack\": " << (record.withdrawAckJson.empty() ? std::string("null") : record.withdrawAckJson) << ",\n"
	     << "  \"updated_at\": \"" << jsonEscape(record.updatedAt) << "\"\n"
	     << "}\n";
	return json.str();
}

bool parseEngineStateTombstone(const std::string &json, const std::string &commandId)
{
	std::string state;
	std::string id;
	return CompanionJsonLite::extractJsonStringField(json, "state", &state) &&
		CompanionJsonLite::extractJsonStringField(json, "command_id", &id) &&
		state == "tombstoned_not_executed" && id == commandId;
}

// ----------------------------------------------------------------------------------------------
// Uncertain terminal
// ----------------------------------------------------------------------------------------------

std::string buildUncertainTerminalJson(
	const std::string &commandId,
	const std::string &commandType,
	const std::string &sessionId,
	const std::string &inboxSha256,
	bool sessionEnded)
{
	std::ostringstream json;
	json << "{\n"
	     << "  \"schema_version\": 1,\n"
	     << "  \"command_id\": \"" << jsonEscape(commandId) << "\",\n"
	     << "  \"command_type\": \"" << jsonEscape(commandType) << "\",\n"
	     << "  \"status\": \"INTERRUPTED\",\n"
	     << "  \"session_id\": \"" << jsonEscape(sessionId) << "\",\n"
	     << "  \"reason_code\": \"EXECUTION_OUTCOME_UNCERTAIN\",\n"
	     << "  \"outcome_certainty\": \"uncertain\",\n"
	     << "  \"public_reason\": \"This order may or may not have been carried out. Its outcome could not be verified. "
	        "Refresh the battlefield before giving further orders. Do not assume it failed.\",\n";
	if (sessionEnded)
	{
		json << "  \"session_ended\": true,\n";
	}
	json << "  \"inbox_sha256\": \"" << jsonEscape(inboxSha256) << "\"\n"
	     << "}\n";
	return json.str();
}

std::string withVerifiedCertainty(const std::string &resultJson)
{
	std::string::size_type pos = 0;
	if (CompanionJsonLite::findJsonKeyValueStart(resultJson, "outcome_certainty", &pos))
	{
		return resultJson;
	}
	const std::string::size_type open = resultJson.find('{');
	if (open == std::string::npos)
	{
		return resultJson;
	}
	return resultJson.substr(0, open + 1) + "\n  \"outcome_certainty\": \"verified\"," + resultJson.substr(open + 1);
}

std::string escapeJsonString(const std::string &value)
{
	return jsonEscape(value);
}

std::string sha256HexOf(const std::string &bytes)
{
	std::string hex;
	CompanionSha256::digestHexLowerUtf8(bytes, &hex);
	return hex;
}

std::string nowIsoUtc()
{
	const long long ms = unixMillisNow();
	const std::time_t seconds = static_cast<std::time_t>(ms / 1000);
	std::tm tmUtc = {};
#ifdef _WIN32
	gmtime_s(&tmUtc, &seconds);
#else
	gmtime_r(&seconds, &tmUtc);
#endif
	char buffer[40];
	std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
		tmUtc.tm_year + 1900, tmUtc.tm_mon + 1, tmUtc.tm_mday,
		tmUtc.tm_hour, tmUtc.tm_min, tmUtc.tm_sec, static_cast<int>(ms % 1000));
	return buffer;
}

std::string newJournalInstanceId()
{
	std::random_device device;
	std::mt19937_64 engine((static_cast<unsigned long long>(device()) << 32) ^ device() ^
		static_cast<unsigned long long>(unixMillisNow()));
	std::ostringstream id;
	for (int i = 0; i < 2; ++i)
	{
		char part[17];
		std::snprintf(part, sizeof(part), "%016llx", static_cast<unsigned long long>(engine()));
		id << part;
	}
	return id.str();
}

} // namespace CompanionCommandDurabilityCore

} // namespace OpenXcom
