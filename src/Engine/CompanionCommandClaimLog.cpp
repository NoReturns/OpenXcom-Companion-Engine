/*
 * Open X-Com Companion — append-only command claim and receipt log (Stage 4 revision 4, 4F-A).
 * See CompanionCommandClaimLog.h and design §19.2.
 */
#include "CompanionCommandClaimLog.h"
#include "CompanionCommandJournalCore.h"
#include "CompanionSha256.h"

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <fcntl.h>
#include <glob.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace OpenXcom
{

namespace CompanionCommandClaimLog
{

namespace Durable = CompanionCommandDurabilityCore;

namespace
{

const char *const EVIDENCE_PREFIXES[] = { "consumed-", "foreign-session-", "withdrawn-" };

std::string joinPath(const std::string &dir, const std::string &name)
{
	if (dir.empty())
	{
		return name;
	}
	const char last = dir[dir.size() - 1];
	if (last == '/' || last == '\\')
	{
		return dir + name;
	}
	return dir + "/" + name;
}

/// Same digest as CompanionCommandRuntimeSupport::computeInboxCommandDigestHex (SHA-256 of the bytes).
std::string inboxSha256Of(const std::string &bytes)
{
	return Durable::sha256HexOf(bytes);
}

std::string checksum16(const std::string &json)
{
	return Durable::sha256HexOf(json).substr(0, 16);
}

void putString(std::ostringstream &out, const char *key, const std::string &value, bool *first)
{
	out << (*first ? "" : ",") << "\"" << key << "\":\"" << Durable::escapeJsonString(value) << "\"";
	*first = false;
}

void putInt(std::ostringstream &out, const char *key, long long value, bool *first)
{
	out << (*first ? "" : ",") << "\"" << key << "\":" << value;
	*first = false;
}

/// Flat JSON object reader for records this module writes: string and integer values only.
bool parseFlatObject(const std::string &json, std::map<std::string, std::string> *fields)
{
	fields->clear();
	std::string::size_type pos = 0;
	const std::string::size_type n = json.size();
	if (n < 2 || json[0] != '{' || json[n - 1] != '}')
	{
		return false;
	}
	pos = 1;
	if (pos < n - 1 && json[pos] == '}')
	{
		return true;
	}
	while (pos < n - 1)
	{
		if (json[pos] != '"')
		{
			return false;
		}
		const std::string::size_type keyEnd = json.find('"', pos + 1);
		if (keyEnd == std::string::npos)
		{
			return false;
		}
		const std::string key = json.substr(pos + 1, keyEnd - pos - 1);
		pos = keyEnd + 1;
		if (pos >= n || json[pos] != ':')
		{
			return false;
		}
		++pos;
		std::string value;
		if (pos < n && json[pos] == '"')
		{
			++pos;
			bool closed = false;
			while (pos < n)
			{
				const char c = json[pos];
				if (c == '"')
				{
					closed = true;
					++pos;
					break;
				}
				if (c == '\\')
				{
					if (pos + 1 >= n)
					{
						return false;
					}
					const char e = json[pos + 1];
					if (e == '"' || e == '\\' || e == '/')
					{
						value.push_back(e);
					}
					else if (e == 'n')
					{
						value.push_back('\n');
					}
					else if (e == 'r')
					{
						value.push_back('\r');
					}
					else if (e == 't')
					{
						value.push_back('\t');
					}
					else
					{
						return false;
					}
					pos += 2;
					continue;
				}
				value.push_back(c);
				++pos;
			}
			if (!closed)
			{
				return false;
			}
		}
		else
		{
			const std::string::size_type start = pos;
			if (pos < n && json[pos] == '-')
			{
				++pos;
			}
			while (pos < n && json[pos] >= '0' && json[pos] <= '9')
			{
				++pos;
			}
			if (pos == start)
			{
				return false;
			}
			value = json.substr(start, pos - start);
		}
		if (fields->count(key) != 0)
		{
			return false; // duplicate key: never produced by this module
		}
		(*fields)[key] = value;
		if (pos < n - 1)
		{
			if (json[pos] != ',')
			{
				return false;
			}
			++pos;
		}
	}
	return pos == n - 1;
}

bool fieldString(const std::map<std::string, std::string> &f, const char *key, std::string *out)
{
	const std::map<std::string, std::string>::const_iterator it = f.find(key);
	if (it == f.end())
	{
		return false;
	}
	*out = it->second;
	return true;
}

bool fieldInt(const std::map<std::string, std::string> &f, const char *key, long long *out)
{
	std::string s;
	if (!fieldString(f, key, &s) || s.empty())
	{
		return false;
	}
	char *end = 0;
	const long long v = std::strtoll(s.c_str(), &end, 10);
	if (end == s.c_str() || *end != '\0')
	{
		return false;
	}
	*out = v;
	return true;
}

bool isHex64(const std::string &s)
{
	if (s.size() != 64)
	{
		return false;
	}
	for (std::string::size_type i = 0; i < s.size(); ++i)
	{
		const char c = s[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
		{
			return false;
		}
	}
	return true;
}

long long epochMillisNow()
{
	return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::system_clock::now().time_since_epoch()).count());
}

std::string uniqueSidePath(const std::string &path, const char *tag)
{
	static unsigned long counter = 0;
	++counter;
	std::ostringstream name;
#ifdef _WIN32
	name << path << "." << tag << "-" << GetCurrentProcessId() << "-" << epochMillisNow() << "-" << counter;
#else
	name << path << "." << tag << "-" << getpid() << "-" << epochMillisNow() << "-" << counter;
#endif
	return name.str();
}

bool readAll(const std::string &path, std::string *out)
{
	return Durable::readFileBytes(path, out);
}

/// Creates `path` exclusively, writes `content`, flushes when asked, closes.
bool writeNewFlushed(const std::string &path, const std::string &content, bool flush)
{
#ifdef _WIN32
	HANDLE h = CreateFileA(path.c_str(), GENERIC_WRITE, 0, 0, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, 0);
	if (h == INVALID_HANDLE_VALUE)
	{
		return false;
	}
	BOOL ok = TRUE;
	if (!content.empty())
	{
		DWORD written = 0;
		ok = WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &written, 0) &&
			written == static_cast<DWORD>(content.size());
	}
	if (ok && flush)
	{
		ok = FlushFileBuffers(h);
	}
	if (!CloseHandle(h))
	{
		ok = FALSE;
	}
	if (!ok)
	{
		DeleteFileA(path.c_str());
	}
	return ok != FALSE;
#else
	const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
	if (fd < 0)
	{
		return false;
	}
	bool ok = true;
	std::string::size_type off = 0;
	while (ok && off < content.size())
	{
		const ssize_t w = write(fd, content.data() + off, content.size() - off);
		if (w <= 0)
		{
			ok = false;
		}
		else
		{
			off += static_cast<std::string::size_type>(w);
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
		unlink(path.c_str());
	}
	return ok;
#endif
}

void removeQuietly(const std::string &path)
{
	std::remove(path.c_str());
}

/// Truncates to `size` and flushes. Used only on bytes this process wrote and never acknowledged,
/// or on a torn tail that was first preserved.
bool truncateFlushed(const std::string &path, unsigned long long size)
{
#ifdef _WIN32
	HANDLE h = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0);
	if (h == INVALID_HANDLE_VALUE)
	{
		return false;
	}
	LARGE_INTEGER li;
	li.QuadPart = static_cast<LONGLONG>(size);
	BOOL ok = SetFilePointerEx(h, li, 0, FILE_BEGIN) && SetEndOfFile(h) && FlushFileBuffers(h);
	if (!CloseHandle(h))
	{
		ok = FALSE;
	}
	return ok != FALSE;
#else
	const int fd = open(path.c_str(), O_WRONLY);
	if (fd < 0)
	{
		return false;
	}
	bool ok = ftruncate(fd, static_cast<off_t>(size)) == 0 && fsync(fd) == 0;
	if (close(fd) != 0)
	{
		ok = false;
	}
	return ok;
#endif
}

bool flushExisting(const std::string &path)
{
#ifdef _WIN32
	HANDLE h = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0);
	if (h == INVALID_HANDLE_VALUE)
	{
		return false;
	}
	BOOL ok = FlushFileBuffers(h);
	if (!CloseHandle(h))
	{
		ok = FALSE;
	}
	return ok != FALSE;
#else
	const int fd = open(path.c_str(), O_WRONLY);
	if (fd < 0)
	{
		return false;
	}
	bool ok = fsync(fd) == 0;
	if (close(fd) != 0)
	{
		ok = false;
	}
	return ok;
#endif
}

/// Classifies the log after a failed or unconfirmed append of `line` at `offset`.
AppendOutcome classifyAfterFailure(const std::string &logPath, unsigned long long offset64, const std::string &line, bool allowTruncate)
{
	const std::string::size_type offset = static_cast<std::string::size_type>(offset64);
	if (static_cast<unsigned long long>(offset) != offset64)
	{
		return APPEND_UNCERTAIN;
	}
	std::string bytes;
	if (!readAll(logPath, &bytes))
	{
		return APPEND_UNCERTAIN;
	}
	if (bytes.size() == offset)
	{
		return APPEND_FAILED;
	}
	if (bytes.size() == offset + line.size() && bytes.compare(offset, line.size(), line) == 0)
	{
		// Present in the file: acknowledged only once a flush succeeds.
		return flushExisting(logPath) ? APPEND_ACKNOWLEDGED : APPEND_UNCERTAIN;
	}
	if (bytes.size() > offset && bytes.size() < offset + line.size() &&
	    line.compare(0, bytes.size() - offset, bytes, offset, bytes.size() - offset) == 0 && allowTruncate)
	{
		// A partial write of our own, never acknowledged: remove it.
		return truncateFlushed(logPath, offset) ? APPEND_FAILED : APPEND_UNCERTAIN;
	}
	return APPEND_UNCERTAIN; // someone else changed the log, or it is shorter than verified
}

} // namespace

// ---------------------------------------------------------------------------------------------
// Paths
// ---------------------------------------------------------------------------------------------
ClaimLogPaths claimLogPathsFor(const Durable::CommandDirectory &d)
{
	ClaimLogPaths p;
	p.dir = d.dir;
	p.logPath = joinPath(d.dir, "tactical-command-claims.log");
	p.anchorPath = joinPath(d.dir, "tactical-command-claims.anchor");
	p.witnessPath = joinPath(d.dir, "tactical-command-claims.witness");
	p.rollbackExportMarkerPath = joinPath(d.dir, "tactical-command-claims.rollback-export.json");
	return p;
}

// ---------------------------------------------------------------------------------------------
// Base64
// ---------------------------------------------------------------------------------------------
std::string base64Encode(const std::string &bytes)
{
	static const char *alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string out;
	out.reserve(((bytes.size() + 2) / 3) * 4);
	std::string::size_type i = 0;
	while (i + 2 < bytes.size())
	{
		const unsigned v = (static_cast<unsigned char>(bytes[i]) << 16) | (static_cast<unsigned char>(bytes[i + 1]) << 8) |
			static_cast<unsigned char>(bytes[i + 2]);
		out.push_back(alphabet[(v >> 18) & 63]);
		out.push_back(alphabet[(v >> 12) & 63]);
		out.push_back(alphabet[(v >> 6) & 63]);
		out.push_back(alphabet[v & 63]);
		i += 3;
	}
	const std::string::size_type rest = bytes.size() - i;
	if (rest == 1)
	{
		const unsigned v = static_cast<unsigned char>(bytes[i]) << 16;
		out.push_back(alphabet[(v >> 18) & 63]);
		out.push_back(alphabet[(v >> 12) & 63]);
		out += "==";
	}
	else if (rest == 2)
	{
		const unsigned v = (static_cast<unsigned char>(bytes[i]) << 16) | (static_cast<unsigned char>(bytes[i + 1]) << 8);
		out.push_back(alphabet[(v >> 18) & 63]);
		out.push_back(alphabet[(v >> 12) & 63]);
		out.push_back(alphabet[(v >> 6) & 63]);
		out.push_back('=');
	}
	return out;
}

bool base64Decode(const std::string &text, std::string *out)
{
	out->clear();
	if (text.size() % 4 != 0)
	{
		return false;
	}
	unsigned v = 0;
	int bits = 0;
	for (std::string::size_type i = 0; i < text.size(); ++i)
	{
		const char c = text[i];
		int d = -1;
		if (c >= 'A' && c <= 'Z') d = c - 'A';
		else if (c >= 'a' && c <= 'z') d = c - 'a' + 26;
		else if (c >= '0' && c <= '9') d = c - '0' + 52;
		else if (c == '+') d = 62;
		else if (c == '/') d = 63;
		else if (c == '=')
		{
			// padding only at the end
			for (std::string::size_type j = i; j < text.size(); ++j)
			{
				if (text[j] != '=')
				{
					return false;
				}
			}
			if (text.size() - i > 2)
			{
				return false;
			}
			break;
		}
		else
		{
			return false;
		}
		v = (v << 6) | static_cast<unsigned>(d);
		bits += 6;
		if (bits >= 8)
		{
			bits -= 8;
			out->push_back(static_cast<char>((v >> bits) & 0xFF));
		}
	}
	return true;
}

// ---------------------------------------------------------------------------------------------
// Records
// ---------------------------------------------------------------------------------------------
std::string serializeRecordJson(const LogRecord &r)
{
	std::ostringstream out;
	bool first = true;
	out << "{";
	putInt(out, "v", 1, &first);
	putString(out, "k", r.kind, &first);
	putInt(out, "seq", r.seq, &first);
	putString(out, "log", r.logInstance, &first);
	if (r.kind == "header")
	{
		putString(out, "created_at", r.createdAt, &first);
		putString(out, "origin", r.origin, &first);
		putString(out, "journal_sha256", r.journalSha256, &first);
		putString(out, "journal_instance", r.journalInstance, &first);
		putInt(out, "journal_entries", r.journalEntries, &first);
	}
	else if (r.kind == "import")
	{
		putString(out, "id", r.id, &first);
		putString(out, "source", r.source, &first);
	}
	else if (r.kind == "import_last_claim")
	{
		putString(out, "id", r.id, &first);
		putString(out, "session", r.sessionId, &first);
		putString(out, "type", r.commandType, &first);
		putInt(out, "turn", r.turn, &first);
		putString(out, "inbox", r.inboxSha256, &first);
		putString(out, "phase", r.phase, &first);
		putString(out, "result_sha256", r.resultSha256, &first);
	}
	else if (r.kind == "claim")
	{
		putString(out, "id", r.id, &first);
		putString(out, "session", r.sessionId, &first);
		putString(out, "type", r.commandType, &first);
		putInt(out, "turn", r.turn, &first);
		putString(out, "inbox", r.inboxSha256, &first);
		putString(out, "at", r.at, &first);
	}
	else if (r.kind == "terminal")
	{
		putString(out, "id", r.id, &first);
		putString(out, "inbox", r.inboxSha256, &first);
		putString(out, "status", r.status, &first);
		putString(out, "certainty", r.certainty, &first);
		putString(out, "result_sha256", r.resultSha256, &first);
		putString(out, "at", r.at, &first);
		putString(out, "result_b64", base64Encode(r.resultJson), &first);
	}
	else if (r.kind == "tombstone")
	{
		putString(out, "id", r.id, &first);
		putString(out, "session", r.sessionId, &first);
		putString(out, "type", r.commandType, &first);
		putInt(out, "turn", r.turn, &first);
		putString(out, "inbox", r.inboxSha256, &first);
		putString(out, "reason", r.reason, &first);
		putString(out, "result_sha256", r.resultSha256, &first);
		putString(out, "at", r.at, &first);
		putString(out, "result_b64", base64Encode(r.resultJson), &first);
	}
	else if (r.kind == "session_rejection")
	{
		putString(out, "id", r.id, &first);
		putString(out, "session", r.sessionId, &first);
		putString(out, "inbox", r.inboxSha256, &first);
		putString(out, "reason", r.reason, &first);
		putString(out, "at", r.at, &first);
	}
	else if (r.kind == "torn_tail_quarantined")
	{
		putString(out, "preserved_as", r.preservedAs, &first);
		putInt(out, "torn_bytes", r.tornBytes, &first);
		putString(out, "torn_sha256", r.tornSha256, &first);
		putString(out, "at", r.at, &first);
	}
	out << "}";
	return out.str();
}

std::string frameRecordLine(const std::string &json)
{
	return json + " " + checksum16(json) + "\n";
}

bool parseRecordLine(const std::string &line, LogRecord *out, std::string *error)
{
	*out = LogRecord();
	const std::string::size_type sp = line.rfind(' ');
	if (sp == std::string::npos || line.size() - sp - 1 != 16)
	{
		*error = "frame";
		return false;
	}
	const std::string json = line.substr(0, sp);
	if (checksum16(json) != line.substr(sp + 1))
	{
		*error = "checksum";
		return false;
	}
	std::map<std::string, std::string> f;
	if (!parseFlatObject(json, &f))
	{
		*error = "parse";
		return false;
	}
	long long v = 0;
	if (!fieldInt(f, "v", &v) || v != 1 || !fieldString(f, "k", &out->kind) || !fieldInt(f, "seq", &out->seq) ||
	    !fieldString(f, "log", &out->logInstance))
	{
		*error = "fields";
		return false;
	}
	long long turn = 0;
	const std::string &k = out->kind;
	bool ok = true;
	if (k == "header")
	{
		ok = fieldString(f, "created_at", &out->createdAt) && fieldString(f, "origin", &out->origin) &&
			fieldString(f, "journal_sha256", &out->journalSha256) && fieldString(f, "journal_instance", &out->journalInstance) &&
			fieldInt(f, "journal_entries", &out->journalEntries);
	}
	else if (k == "import")
	{
		ok = fieldString(f, "id", &out->id) && fieldString(f, "source", &out->source);
	}
	else if (k == "import_last_claim")
	{
		ok = fieldString(f, "id", &out->id) && fieldString(f, "session", &out->sessionId) &&
			fieldString(f, "type", &out->commandType) && fieldInt(f, "turn", &turn) &&
			fieldString(f, "inbox", &out->inboxSha256) && fieldString(f, "phase", &out->phase) &&
			fieldString(f, "result_sha256", &out->resultSha256);
	}
	else if (k == "claim")
	{
		ok = fieldString(f, "id", &out->id) && fieldString(f, "session", &out->sessionId) &&
			fieldString(f, "type", &out->commandType) && fieldInt(f, "turn", &turn) &&
			fieldString(f, "inbox", &out->inboxSha256) && fieldString(f, "at", &out->at);
	}
	else if (k == "terminal" || k == "tombstone")
	{
		std::string b64;
		ok = fieldString(f, "id", &out->id) && fieldString(f, "inbox", &out->inboxSha256) &&
			fieldString(f, "result_sha256", &out->resultSha256) && fieldString(f, "at", &out->at) &&
			fieldString(f, "result_b64", &b64) && base64Decode(b64, &out->resultJson);
		if (ok && k == "terminal")
		{
			ok = fieldString(f, "status", &out->status) && fieldString(f, "certainty", &out->certainty);
		}
		if (ok && k == "tombstone")
		{
			ok = fieldString(f, "session", &out->sessionId) && fieldString(f, "type", &out->commandType) &&
				fieldInt(f, "turn", &turn) && fieldString(f, "reason", &out->reason);
		}
		if (ok && Durable::sha256HexOf(out->resultJson) != out->resultSha256)
		{
			*error = "receipt_digest";
			return false;
		}
	}
	else if (k == "session_rejection")
	{
		ok = fieldString(f, "id", &out->id) && fieldString(f, "session", &out->sessionId) &&
			fieldString(f, "inbox", &out->inboxSha256) && fieldString(f, "reason", &out->reason) &&
			fieldString(f, "at", &out->at);
	}
	else if (k == "torn_tail_quarantined")
	{
		ok = fieldString(f, "preserved_as", &out->preservedAs) && fieldInt(f, "torn_bytes", &out->tornBytes) &&
			fieldString(f, "torn_sha256", &out->tornSha256) && fieldString(f, "at", &out->at);
	}
	else
	{
		*error = "kind";
		return false;
	}
	if (!ok)
	{
		*error = "fields";
		return false;
	}
	out->turn = static_cast<int>(turn);
	return true;
}

// ---------------------------------------------------------------------------------------------
// Index
// ---------------------------------------------------------------------------------------------
const TerminalReceipt *LogIndex::receiptFor(const std::string &id) const
{
	const std::map<std::string, TerminalReceipt>::const_iterator it = receipts.find(id);
	return it == receipts.end() ? 0 : &it->second;
}

bool LogIndex::slotFree() const
{
	return !lastClaim.present || !Durable::isUnresolvedClaimPhase(lastClaim.phase);
}

bool validateNextRecord(const LogIndex &index, const LogRecord &r, std::string *reason)
{
	if (r.seq != index.lastSeq + 1)
	{
		*reason = "log_sequence_gap";
	}
	else if (r.seq == 1)
	{
		if (r.kind == "header" && !r.logInstance.empty())
		{
			return true;
		}
		*reason = "log_header_missing";
	}
	else if (r.logInstance != index.instance)
	{
		*reason = "log_instance_mismatch";
	}
	else if (r.kind == "header")
	{
		*reason = "log_duplicate_header";
	}
	else if (r.kind == "import_last_claim" && !index.isConsumed(r.id))
	{
		*reason = "log_last_claim_not_imported";
	}
	else if (r.kind == "claim" || r.kind == "tombstone")
	{
		if (index.isConsumed(r.id))
		{
			*reason = "log_duplicate_claim";
		}
		else if (!index.slotFree())
		{
			*reason = "log_overlapping_claim";
		}
		else
		{
			return true;
		}
	}
	else if (r.kind == "terminal")
	{
		const LastClaimView &claim = index.lastClaim;
		if (claim.present && claim.commandId == r.id && claim.inboxSha256 == r.inboxSha256 &&
			Durable::isUnresolvedClaimPhase(claim.phase))
		{
			return true;
		}
		*reason = "log_terminal_without_open_claim";
	}
	else if (r.kind == "import" || r.kind == "import_last_claim" ||
		r.kind == "session_rejection" || r.kind == "torn_tail_quarantined")
	{
		return true;
	}
	else
	{
		*reason = "log_unknown_kind";
	}
	return false;
}

bool applyRecord(LogIndex *index, const LogRecord &r, std::string *reason)
{
	if (!validateNextRecord(*index, r, reason))
	{
		return false;
	}
	if (r.kind == "header")
	{
		index->instance = r.logInstance;
		index->origin = r.origin;
		index->journalSha256 = r.journalSha256;
	}
	else if (r.kind == "import")
	{
		index->consumed.insert(r.id);
		if (r.source == "journal" || r.source == "journal_rollforward")
		{
			index->importedFromJournal.insert(r.id);
		}
	}
	else if (r.kind == "import_last_claim")
	{
		LastClaimView &c = index->lastClaim;
		c = LastClaimView();
		c.present = true;
		c.commandId = r.id;
		c.sessionId = r.sessionId;
		c.commandType = r.commandType;
		c.turn = r.turn;
		c.inboxSha256 = r.inboxSha256;
		c.seq = r.seq;
		c.phase = r.phase;
		c.resultSha256 = r.resultSha256;
	}
	else if (r.kind == "claim" || r.kind == "tombstone")
	{
		index->consumed.insert(r.id);
		LastClaimView &c = index->lastClaim;
		c = LastClaimView();
		c.present = true;
		c.commandId = r.id;
		c.sessionId = r.sessionId;
		c.commandType = r.commandType;
		c.turn = r.turn;
		c.inboxSha256 = r.inboxSha256;
		c.seq = r.seq;
		c.phase = r.kind == "claim" ? "claimed" : "tombstoned_not_executed";
		if (r.kind == "tombstone")
		{
			c.resultSha256 = r.resultSha256;
			TerminalReceipt t;
			t.seq = r.seq;
			t.inboxSha256 = r.inboxSha256;
			t.status = "REJECTED";
			t.certainty = "verified";
			t.resultJson = r.resultJson;
			t.resultSha256 = r.resultSha256;
			t.tombstone = true;
			index->receipts[r.id] = t;
		}
	}
	else if (r.kind == "terminal")
	{
		LastClaimView &c = index->lastClaim;
		c.phase = r.certainty == "uncertain" ? "terminal_uncertain_promoted" : "terminal_promoted";
		c.resultSha256 = r.resultSha256;
		TerminalReceipt t;
		t.seq = r.seq;
		t.inboxSha256 = r.inboxSha256;
		t.status = r.status;
		t.certainty = r.certainty;
		t.resultJson = r.resultJson;
		t.resultSha256 = r.resultSha256;
		index->receipts[r.id] = t;
	}
	else if (r.kind == "session_rejection")
	{
		index->sessionRejections.insert(std::make_pair(r.sessionId, r.id));
	}
	index->lastSeq = r.seq;
	return true;
}

// ---------------------------------------------------------------------------------------------
// Replay
// ---------------------------------------------------------------------------------------------
static LoadResult replayLogPrefix(const std::string &bytes, long long witnessedSeq)
{
	LoadResult result;
	result.status = LOG_LOADED;
	std::string::size_type pos = 0;
	while (pos < bytes.size())
	{
		const std::string::size_type nl = bytes.find('\n', pos);
		if (nl == std::string::npos)
		{
			result.status = LOG_TORN_TAIL;
			result.torn.bytes = bytes.substr(pos);
			// Best-effort identification of the fragment (never trusted as a record).
			const std::string &frag = result.torn.bytes;
			const std::string::size_type kp = frag.find("\"k\":\"");
			const std::string::size_type sp = frag.find("\"seq\":");
			const std::string::size_type ip = frag.find("\"id\":\"");
			if (kp != std::string::npos && sp != std::string::npos && ip != std::string::npos)
			{
				const std::string::size_type ke = frag.find('"', kp + 5);
				const std::string::size_type ie = frag.find('"', ip + 6);
				if (ke != std::string::npos && ie != std::string::npos)
				{
					result.torn.kind = frag.substr(kp + 5, ke - kp - 5);
					result.torn.id = frag.substr(ip + 6, ie - ip - 6);
					result.torn.seq = std::strtoll(frag.c_str() + sp + 6, 0, 10);
					result.torn.kindAndIdParsed = !result.torn.kind.empty() && !result.torn.id.empty() &&
						result.torn.id.size() <= 128;
				}
			}
			break;
		}
		const std::string line = bytes.substr(pos, nl - pos);
		LogRecord record;
		std::string error;
		if (!parseRecordLine(line, &record, &error))
		{
			result.status = LOG_CORRUPT;
			result.reason = "log_record_corrupt";
			return result;
		}
		std::string reason;
		if (!applyRecord(&result.index, record, &reason))
		{
			result.status = LOG_CORRUPT;
			result.reason = reason;
			return result;
		}
		pos = nl + 1;
		result.validBytes = pos;
		result.prefixDigest = Durable::sha256HexOf(result.prefixDigest + bytes.substr(pos - line.size() - 1, line.size() + 1));
		if (record.seq == witnessedSeq)
		{
			result.witnessedBytes = pos;
			result.witnessedDigest = result.prefixDigest;
		}
	}
	if (result.index.lastSeq == 0 && result.status == LOG_LOADED)
	{
		// An existing but empty log never comes from this module (logs appear complete).
		result.status = LOG_CORRUPT;
		result.reason = "log_empty";
	}
	return result;
}

LoadResult replayLogBytes(const std::string &bytes)
{
	return replayLogPrefix(bytes, 0);
}

LoadResult readAndReplayLog(const std::string &logPath)
{
	std::string bytes;
	if (!Durable::fileExists(logPath))
	{
		return LoadResult();
	}
	if (!readAll(logPath, &bytes))
	{
		LoadResult r;
		r.status = LOG_CORRUPT;
		r.reason = "log_unreadable";
		return r;
	}
	return replayLogBytes(bytes);
}

// ---------------------------------------------------------------------------------------------
// Anchor
// ---------------------------------------------------------------------------------------------
bool parseClaimLogAnchor(const std::string &json, ClaimLogAnchor *out)
{
	*out = ClaimLogAnchor();
	std::string body = json;
	while (!body.empty() && (body[body.size() - 1] == '\n' || body[body.size() - 1] == '\r'))
	{
		body.erase(body.size() - 1);
	}
	std::map<std::string, std::string> f;
	long long v = 0;
	return parseFlatObject(body, &f) && fieldInt(f, "v", &v) && v == 1 &&
		fieldString(f, "log_instance", &out->logInstance) && !out->logInstance.empty() &&
		fieldInt(f, "high_water_seq", &out->highWaterSeq);
}

std::string serializeClaimLogAnchor(const ClaimLogAnchor &anchor, const std::string &updatedAt)
{
	std::ostringstream out;
	bool first = true;
	out << "{";
	putInt(out, "v", 1, &first);
	putString(out, "log_instance", anchor.logInstance, &first);
	putInt(out, "high_water_seq", anchor.highWaterSeq, &first);
	putString(out, "updated_at", updatedAt, &first);
	out << "}\n";
	return out.str();
}

// ---------------------------------------------------------------------------------------------
// Startup classification
// ---------------------------------------------------------------------------------------------
const char *startupDecisionToken(StartupDecision decision)
{
	switch (decision)
	{
	case STARTUP_READY: return "ready";
	case STARTUP_INITIALIZE_NEW: return "initialize_new";
	case STARTUP_MIGRATE: return "migrate";
	case STARTUP_RECOVERY_REQUIRED: default: return "recovery_required";
	}
}

StartupPlan classifyStartup(const StartupInput &in)
{
	StartupPlan plan;
	const LoadResult &load = in.load;
	if (load.status == LOG_CORRUPT)
	{
		plan.reason = load.reason.empty() ? "log_record_corrupt" : load.reason;
		return plan;
	}
	if (load.status == LOG_ABSENT)
	{
		if (in.anchorPresent)
		{
			plan.reason = "log_missing";
			return plan;
		}
		switch (in.legacyVerdict.integrity)
		{
		case Durable::JOURNAL_INTEGRITY_NEW:
			plan.decision = STARTUP_INITIALIZE_NEW;
			plan.reason = "new";
			return plan;
		case Durable::JOURNAL_INTEGRITY_OK:
		case Durable::JOURNAL_INTEGRITY_ADOPT:
			plan.decision = STARTUP_MIGRATE;
			plan.reason = in.legacyVerdict.reason.empty() ? "migrate" : in.legacyVerdict.reason;
			return plan;
		case Durable::JOURNAL_INTEGRITY_RECOVERY_REQUIRED:
		default:
			plan.reason = in.legacyVerdict.reason.empty() ? "legacy_recovery_required" : in.legacyVerdict.reason;
			return plan;
		}
	}
	// A log exists (complete, or with a torn tail).
	if (in.anchorPresent && !in.anchorParsed)
	{
		plan.reason = "log_anchor_unreadable";
		return plan;
	}
	if (in.anchorPresent && in.anchor.logInstance != load.index.instance)
	{
		plan.reason = "log_replaced";
		return plan;
	}
	if (in.anchorPresent && in.anchor.highWaterSeq > load.index.lastSeq)
	{
		// The anchor saw an acknowledged record the log no longer has (truncation, or a torn
		// record that had been acknowledged).
		plan.reason = load.status == LOG_TORN_TAIL ? "log_torn_tail_ambiguous" : "log_truncated";
		return plan;
	}
	if (load.status == LOG_TORN_TAIL)
	{
		// An advisory anchor can lag an acknowledged append. Preserve the original bytes
		// until recovery can establish whether the record was ever acknowledged.
		plan.reason = "log_torn_tail_ambiguous";
		return plan;
	}
	if (in.journalPresent != !load.index.journalSha256.empty() ||
		(in.journalPresent && Durable::sha256HexOf(in.journalBytes) != load.index.journalSha256))
	{
		plan.reason = "journal_diverged";
		return plan;
	}
	plan.decision = STARTUP_READY;
	plan.reason = "ready";
	return plan;
}

// ---------------------------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------------------------
std::string buildNewLogContent(const std::string &instance, const std::string &nowIso)
{
	LogRecord h;
	h.kind = "header";
	h.seq = 1;
	h.logInstance = instance;
	h.createdAt = nowIso;
	h.origin = "new";
	return frameRecordLine(serializeRecordJson(h));
}

bool buildMigrationLogContent(
	const std::string &instance,
	const std::string &nowIso,
	const std::string &journalBytes,
	const std::vector<Durable::SessionRejection> &legacyRejections,
	std::string *content)
{
	CompanionCommandJournalCore::CommandJournalDocument doc;
	if (!CompanionCommandJournalCore::parseCommandJournalJson(journalBytes, &doc))
	{
		return false;
	}
	std::string out;
	long long seq = 0;
	LogRecord h;
	h.kind = "header";
	h.seq = ++seq;
	h.logInstance = instance;
	h.createdAt = nowIso;
	h.origin = "migrated";
	h.journalSha256 = Durable::sha256HexOf(journalBytes);
	h.journalInstance = doc.journalInstance;
	h.journalEntries = static_cast<long long>(doc.commandIds.size());
	out += frameRecordLine(serializeRecordJson(h));
	std::set<std::string> seen;
	for (std::vector<std::string>::const_iterator it = doc.commandIds.begin(); it != doc.commandIds.end(); ++it)
	{
		if (!seen.insert(*it).second)
		{
			continue;
		}
		LogRecord r;
		r.kind = "import";
		r.seq = ++seq;
		r.logInstance = instance;
		r.id = *it;
		r.source = "journal";
		out += frameRecordLine(serializeRecordJson(r));
	}
	if (doc.hasLastClaim && seen.count(doc.lastClaim.commandId) != 0)
	{
		LogRecord r;
		r.kind = "import_last_claim";
		r.seq = ++seq;
		r.logInstance = instance;
		r.id = doc.lastClaim.commandId;
		r.sessionId = doc.lastClaim.sessionId;
		r.commandType = doc.lastClaim.commandType;
		r.turn = doc.lastClaim.turn;
		r.inboxSha256 = doc.lastClaim.inboxSha256;
		r.phase = doc.lastClaim.phase;
		r.resultSha256 = doc.lastClaim.resultSha256;
		out += frameRecordLine(serializeRecordJson(r));
	}
	for (std::vector<Durable::SessionRejection>::const_iterator it = legacyRejections.begin(); it != legacyRejections.end(); ++it)
	{
		LogRecord r;
		r.kind = "session_rejection";
		r.seq = ++seq;
		r.logInstance = instance;
		r.id = it->commandId;
		r.sessionId = it->sessionId;
		r.inboxSha256 = it->inboxSha256;
		r.reason = it->reason;
		r.at = it->at;
		out += frameRecordLine(serializeRecordJson(r));
	}
	// The content must replay cleanly before it is ever written.
	if (replayLogBytes(out).status != LOG_LOADED)
	{
		return false;
	}
	*content = out;
	return true;
}

// ---------------------------------------------------------------------------------------------
// Worker-side I/O
// ---------------------------------------------------------------------------------------------
bool writeInitialLog(const std::string &logPath, const std::string &content)
{
	if (Durable::fileExists(logPath))
	{
		return false; // never replace an existing log
	}
	const std::string tmp = uniqueSidePath(logPath, "init");
	if (!writeNewFlushed(tmp, content, true))
	{
		removeQuietly(tmp);
		return false;
	}
	COMPANION_FAULT_KILL("claimlog.init.after_temp");
	// The rename must not replace an existing log (no MOVEFILE_REPLACE_EXISTING).
#ifdef _WIN32
	const bool moved = MoveFileExA(tmp.c_str(), logPath.c_str(), MOVEFILE_WRITE_THROUGH) != 0;
#else
	const bool moved = link(tmp.c_str(), logPath.c_str()) == 0;
	if (moved)
	{
		unlink(tmp.c_str());
		const std::string::size_type slash = logPath.find_last_of('/');
		const std::string dir = slash == std::string::npos ? "." : logPath.substr(0, slash);
		const int dfd = open(dir.c_str(), O_RDONLY);
		if (dfd >= 0)
		{
			fsync(dfd);
			close(dfd);
		}
	}
#endif
	if (!moved)
	{
		removeQuietly(tmp);
		return false;
	}
	std::string check;
	return readAll(logPath, &check) && check == content;
}

AppendOutcome appendRecordLine(const std::string &logPath, unsigned long long expectedOffset, const std::string &line)
{
	if (fileSizeOrZero(logPath) != expectedOffset)
	{
		return APPEND_UNCERTAIN; // the log is not what this process verified: never append blind
	}
#ifdef _WIN32
	HANDLE h = CreateFileA(logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0);
	if (h == INVALID_HANDLE_VALUE)
	{
		return APPEND_FAILED;
	}
	if (COMPANION_FAULT("claimlog.append.torn_kill"))
	{
		// Test only: a record that reached the disk in part, then process death.
		DWORD half = 0;
		WriteFile(h, line.data(), static_cast<DWORD>(line.size() / 2), &half, 0);
		FlushFileBuffers(h);
		COMPANION_FAULT_KILL("claimlog.append.torn_kill");
	}
	if (COMPANION_FAULT("claimlog.append.fail_after_write"))
	{
		// Test only: the bytes were written but the flush is reported as failed.
		DWORD all = 0;
		WriteFile(h, line.data(), static_cast<DWORD>(line.size()), &all, 0);
		CloseHandle(h);
		return classifyAfterFailure(logPath, expectedOffset, line, true);
	}
	if (COMPANION_FAULT("claimlog.append.fail_partial"))
	{
		// Test only: a partial write of our own reported as failed.
		DWORD half = 0;
		WriteFile(h, line.data(), static_cast<DWORD>(line.size() / 2), &half, 0);
		CloseHandle(h);
		return classifyAfterFailure(logPath, expectedOffset, line, true);
	}
	DWORD written = 0;
	const BOOL wrote = WriteFile(h, line.data(), static_cast<DWORD>(line.size()), &written, 0) &&
		written == static_cast<DWORD>(line.size());
	const BOOL flushed = wrote && FlushFileBuffers(h);
	const BOOL closed = CloseHandle(h);
	if (wrote && flushed && closed)
	{
		COMPANION_FAULT_KILL("claimlog.append.after_ack");
		return APPEND_ACKNOWLEDGED;
	}
#else
	const int fd = open(logPath.c_str(), O_WRONLY | O_APPEND);
	if (fd < 0)
	{
		return APPEND_FAILED;
	}
	bool wrote = write(fd, line.data(), line.size()) == static_cast<ssize_t>(line.size());
	bool flushed = wrote && fsync(fd) == 0;
	bool closed = close(fd) == 0;
	if (wrote && flushed && closed)
	{
		return APPEND_ACKNOWLEDGED;
	}
#endif
	return classifyAfterFailure(logPath, expectedOffset, line, true);
}

AppendOutcome reclassifyUncertainAppend(const std::string &logPath, unsigned long long expectedOffset, const std::string &line)
{
	return classifyAfterFailure(logPath, expectedOffset, line, true);
}

bool quarantineTornTail(const std::string &logPath, unsigned long long validBytes, const std::string &fragment,
	std::string *preservedName)
{
	std::ostringstream name;
	name << logPath << ".torn-" << epochMillisNow();
	const std::string preserved = name.str();
	if (!writeNewFlushed(preserved, fragment, true))
	{
		return false;
	}
	std::string check;
	if (!readAll(preserved, &check) || check != fragment)
	{
		return false;
	}
	std::string current;
	const std::string::size_type valid = static_cast<std::string::size_type>(validBytes);
	if (!readAll(logPath, &current) || current.size() != valid + fragment.size() ||
	    current.compare(valid, fragment.size(), fragment) != 0)
	{
		return false; // the log changed under us: do not truncate
	}
	if (!truncateFlushed(logPath, validBytes))
	{
		return false;
	}
	const std::string::size_type slash = preserved.find_last_of("/\\");
	*preservedName = slash == std::string::npos ? preserved : preserved.substr(slash + 1);
	return true;
}

static unsigned long lastPlatformError()
{
#ifdef _WIN32
	return static_cast<unsigned long>(GetLastError());
#else
	return static_cast<unsigned long>(errno);
#endif
}

#if defined(_WIN32) && defined(FILE_RENAME_FLAG_POSIX_SEMANTICS)
static bool replaceSharedAdvisory(const std::string &tmp, const std::string &path)
{
	WCHAR widePath[MAX_PATH];
	WCHAR fullPath[MAX_PATH];
	if (!MultiByteToWideChar(CP_ACP, 0, path.c_str(), -1, widePath, MAX_PATH))
	{
		return false;
	}
	const DWORD length = GetFullPathNameW(widePath, MAX_PATH, fullPath, 0);
	if (length == 0 || length >= MAX_PATH)
	{
		return false;
	}
	const DWORD nameBytes = length * sizeof(WCHAR);
	const DWORD size = static_cast<DWORD>(offsetof(FILE_RENAME_INFO, FileName)) + nameBytes + sizeof(WCHAR);
	std::vector<unsigned char> buffer(size, 0);
	FILE_RENAME_INFO *info = reinterpret_cast<FILE_RENAME_INFO *>(buffer.data());
	info->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
	info->FileNameLength = nameBytes;
	std::memcpy(info->FileName, fullPath, nameBytes);
	const HANDLE file = CreateFileA(tmp.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0);
	if (file == INVALID_HANDLE_VALUE)
	{
		return false;
	}
	const bool renamed = SetFileInformationByHandle(file, FileRenameInfoEx, info, size) != 0;
	CloseHandle(file);
	return renamed;
}
#endif

bool writeAdvisoryFile(const std::string &path, const std::string &content, unsigned long *osError,
	bool allowSharedDestination)
{
	const std::string tmp = uniqueSidePath(path, "adv");
	if (!writeNewFlushed(tmp, content, false))
	{
		if (osError != 0)
		{
			*osError = lastPlatformError();
		}
		removeQuietly(tmp);
		return false;
	}
#ifdef _WIN32
	const bool moved = MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
	const unsigned long moveError = moved ? 0 : lastPlatformError();
#if defined(FILE_RENAME_FLAG_POSIX_SEMANTICS)
	// MoveFileEx can refuse replacement even when an observer opened the old advisory with
	// FILE_SHARE_DELETE. Let that reader finish on its old handle and publish the new file.
	if (!moved && allowSharedDestination && moveError == ERROR_ACCESS_DENIED && replaceSharedAdvisory(tmp, path))
	{
		return true;
	}
#else
	(void)allowSharedDestination;
#endif
#else
	(void)allowSharedDestination;
	const bool moved = std::rename(tmp.c_str(), path.c_str()) == 0;
	const unsigned long moveError = moved ? 0 : lastPlatformError();
#endif
	if (!moved)
	{
		if (osError != 0)
		{
			*osError = moveError;
		}
		removeQuietly(tmp);
	}
	return moved;
}

bool renamePlain(const std::string &from, const std::string &to)
{
#ifdef _WIN32
	return MoveFileExA(from.c_str(), to.c_str(), 0) != 0;
#else
	return std::rename(from.c_str(), to.c_str()) == 0;
#endif
}

ProjectionOutcome projectResultFile(const std::string &resultPath, const std::string &json,
	const std::string &protectedCommandId, const std::string &protectedInboxSha256, unsigned long *osError)
{
	std::string existing;
	const bool existed = readAll(resultPath, &existing);
	if (existed && existing == json)
	{
		return PROJECTION_IDENTICAL;
	}
	if (existed && !protectedCommandId.empty())
	{
		const Durable::ResultEvidence prior = Durable::readResultEvidence(existing);
		if (prior.parsed && prior.commandId == protectedCommandId && prior.inboxSha256 == protectedInboxSha256 &&
		    Durable::isTerminalResultStatus(prior.status))
		{
			return PROJECTION_REFUSED_RECEIPT;
		}
	}
	return writeAdvisoryFile(resultPath, json, osError) ? PROJECTION_WRITTEN : PROJECTION_FAILED;
}

bool quarantineInboxPlain(const std::string &commandPath, const std::string &backupsDir, const std::string &prefix,
	const std::string &commandId, const std::string &inboxSha256)
{
	std::string inbox;
	if (!readAll(commandPath, &inbox))
	{
		return true;
	}
	if (inboxSha256Of(inbox) != inboxSha256)
	{
		return true;
	}
#ifdef _WIN32
	CreateDirectoryA(backupsDir.c_str(), 0);
#else
	mkdir(backupsDir.c_str(), 0755);
#endif
	std::ostringstream name;
	name << prefix << commandId << "-" << epochMillisNow() << ".json";
	return renamePlain(commandPath, joinPath(backupsDir, name.str()));
}

bool targetedBackupEvidence(const std::string &backupsDir, const std::string &commandId)
{
	if (commandId.empty() || commandId.find_first_of("*?/\\") != std::string::npos)
	{
		return false;
	}
	for (size_t p = 0; p < sizeof(EVIDENCE_PREFIXES) / sizeof(EVIDENCE_PREFIXES[0]); ++p)
	{
		const std::string prefix = std::string(EVIDENCE_PREFIXES[p]) + commandId + "-";
		const std::string pattern = joinPath(backupsDir, prefix + "*.json");
		const auto matches = [&prefix](const std::string &name)
		{
			return name.size() > prefix.size() + 5 && name.compare(0, prefix.size(), prefix) == 0 &&
				name.compare(name.size() - 5, 5, ".json") == 0 &&
				name.find_last_not_of("0123456789", name.size() - 6) == prefix.size() - 1;
		};
#ifdef _WIN32
		WIN32_FIND_DATAA data;
		HANDLE find = FindFirstFileA(pattern.c_str(), &data);
		if (find != INVALID_HANDLE_VALUE)
		{
			bool found = false;
			do
			{
				if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 && matches(data.cFileName))
				{
					found = true;
				}
			} while (!found && FindNextFileA(find, &data));
			FindClose(find);
			if (found)
			{
				return true;
			}
		}
#else
		glob_t g;
		if (glob(pattern.c_str(), 0, 0, &g) == 0)
		{
			bool found = false;
			for (size_t i = 0; i < g.gl_pathc && !found; ++i)
			{
				const std::string path(g.gl_pathv[i]);
				const size_t slash = path.find_last_of('/');
				found = matches(path.substr(slash == std::string::npos ? 0 : slash + 1));
			}
			globfree(&g);
			if (found)
			{
				return true;
			}
		}
#endif
	}
	return false;
}

unsigned long long fileSizeOrZero(const std::string &path)
{
#ifdef _WIN32
	WIN32_FILE_ATTRIBUTE_DATA data;
	if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &data))
	{
		return 0;
	}
	return (static_cast<unsigned long long>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
#else
	struct stat st;
	if (stat(path.c_str(), &st) != 0)
	{
		return 0;
	}
	return static_cast<unsigned long long>(st.st_size);
#endif
}

AppendOutcome appendAndApply(const std::string &logPath, LogIndex *index, unsigned long long *logBytes,
	LogRecord record, std::string *reason)
{
	record.seq = index->lastSeq + 1;
	record.logInstance = index->instance;
	if (!validateNextRecord(*index, record, reason))
	{
		return APPEND_FAILED;
	}
	const std::string framed = frameRecordLine(serializeRecordJson(record));
	const AppendOutcome outcome = appendRecordLine(logPath, *logBytes, framed);
	if (outcome == APPEND_ACKNOWLEDGED)
	{
		applyRecord(index, record, reason);
		*logBytes += framed.size();
	}
	else if (outcome == APPEND_UNCERTAIN)
	{
		*reason = "log_append_uncertain";
	}
	else
	{
		*reason = "log_append_failed";
	}
	return outcome;
}


namespace
{

struct SequenceWitness
{
	std::string instance;
	long long seq;
	long long bytes;
	std::string digest;
	SequenceWitness() : seq(0), bytes(0) {}
};

bool readWitness(const std::string &json, SequenceWitness *witness)
{
	std::map<std::string, std::string> fields;
	long long version = 0;
	const std::string body = json.substr(0, json.find_last_not_of("\r\n") + 1);
	return parseFlatObject(body, &fields) && fieldInt(fields, "v", &version) && version == 1 &&
		fieldString(fields, "log_instance", &witness->instance) && !witness->instance.empty() &&
		fieldInt(fields, "seq", &witness->seq) && witness->seq > 0 &&
		fieldInt(fields, "bytes", &witness->bytes) && witness->bytes > 0 &&
		fieldString(fields, "prefix_sha256", &witness->digest) && witness->digest.size() == 64;
}

bool writeWitness(const std::string &path, const std::string &instance, long long seq,
	unsigned long long bytes, const std::string &digest)
{
	std::ostringstream json;
	bool first = true;
	json << "{";
	putInt(json, "v", 1, &first);
	putString(json, "log_instance", instance, &first);
	putInt(json, "seq", seq, &first);
	putInt(json, "bytes", static_cast<long long>(bytes), &first);
	putString(json, "prefix_sha256", digest, &first);
	json << "}\n";
	if (!Durable::writeFileFlushed(path, json.str(), true))
	{
		return false;
	}
#ifndef _WIN32
	const std::string folder = path.substr(0, path.find_last_of('/'));
	const int parent = open(folder.empty() ? "." : folder.c_str(), O_RDONLY);
	if (parent < 0)
	{
		return false;
	}
	const bool synced = fsync(parent) == 0;
	close(parent);
	return synced;
#else
	return true;
#endif
}

} // namespace

// Only persistence jobs call I/O methods. Jobs retain ownership independently of battle objects.
class OwnedLog
{
public:
	explicit OwnedLog(const ClaimLogPaths &paths) : paths(paths), missing(false), seq(0), bytes(0)
	{
#ifdef _WIN32
		handle = CreateFileA(paths.logPath.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
			0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0);
		if (handle == INVALID_HANDLE_VALUE)
		{
			missing = GetLastError() == ERROR_FILE_NOT_FOUND;
		}
		else if (!GetFileInformationByHandle(handle, &identity))
		{
			CloseHandle(handle);
			handle = INVALID_HANDLE_VALUE;
		}
#else
		handle = open(paths.logPath.c_str(), O_RDWR);
		if (handle < 0)
		{
			missing = errno == ENOENT;
		}
		else if (flock(handle, LOCK_EX | LOCK_NB) != 0 || fstat(handle, &identity) != 0)
		{
			close(handle);
			handle = -1;
		}
#endif
	}

	~OwnedLog()
	{
		if (valid())
		{
#ifdef _WIN32
			CloseHandle(handle);
#else
			close(handle);
#endif
		}
	}

	OwnedLog(const OwnedLog &) = delete;
	OwnedLog &operator=(const OwnedLog &) = delete;

	bool valid() const
	{
#ifdef _WIN32
		return handle != INVALID_HANDLE_VALUE;
#else
		return handle >= 0;
#endif
	}

	bool size(unsigned long long *length) const
	{
		if (!valid())
		{
			return false;
		}
#ifdef _WIN32
		BY_HANDLE_FILE_INFORMATION info;
		if (!GetFileInformationByHandle(handle, &info) || info.nNumberOfLinks == 0 ||
			info.dwVolumeSerialNumber != identity.dwVolumeSerialNumber ||
			info.nFileIndexHigh != identity.nFileIndexHigh || info.nFileIndexLow != identity.nFileIndexLow)
		{
			return false;
		}
		*length = (static_cast<unsigned long long>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
#else
		struct stat info, named;
		if (fstat(handle, &info) != 0 || stat(paths.logPath.c_str(), &named) != 0 ||
			info.st_dev != identity.st_dev || info.st_ino != identity.st_ino ||
			named.st_dev != info.st_dev || named.st_ino != info.st_ino)
		{
			return false;
		}
		*length = static_cast<unsigned long long>(info.st_size);
#endif
		return true;
	}

	bool seek(unsigned long long offset) const
	{
#ifdef _WIN32
		LARGE_INTEGER position;
		position.QuadPart = static_cast<long long>(offset);
		return SetFilePointerEx(handle, position, 0, FILE_BEGIN) != 0;
#else
		return lseek(handle, static_cast<off_t>(offset), SEEK_SET) != -1;
#endif
	}

	bool read(unsigned long long offset, unsigned long long length, std::string *out) const
	{
		if (length > out->max_size() || !seek(offset))
		{
			return false;
		}
		out->resize(static_cast<size_t>(length));
		size_t pos = 0;
		while (pos < out->size())
		{
			const unsigned chunk = static_cast<unsigned>(std::min<size_t>(out->size() - pos, 1024 * 1024));
#ifdef _WIN32
			DWORD count = 0;
			if (!ReadFile(handle, &(*out)[pos], chunk, &count, 0) || count == 0)
#else
			const ssize_t count = ::read(handle, &(*out)[pos], chunk);
			if (count <= 0)
#endif
			{
				return false;
			}
			pos += static_cast<size_t>(count);
		}
		return true;
	}

	bool write(unsigned long long offset, const std::string &line) const
	{
		if (!seek(offset) || line.size() > 0xffffffffULL)
		{
			return false;
		}
#ifdef _WIN32
		DWORD count = 0;
		return WriteFile(handle, line.data(), static_cast<DWORD>(line.size()), &count, 0) && count == line.size();
#else
		return ::write(handle, line.data(), line.size()) == static_cast<ssize_t>(line.size());
#endif
	}

	bool flush() const
	{
#ifdef _WIN32
		return FlushFileBuffers(handle) != 0;
#else
		return fsync(handle) == 0;
#endif
	}

	ClaimLogPaths paths;
	bool missing;
	std::string instance;
	long long seq;
	unsigned long long bytes;
	std::string digest;
	std::string tail;

private:
#ifdef _WIN32
	HANDLE handle;
	BY_HANDLE_FILE_INFORMATION identity;
#else
	int handle;
	struct stat identity;
#endif
};

AppendOutcome appendOwnedLog(OwnedLog &log, unsigned long long expectedOffset, const std::string &line, bool retry)
{
	unsigned long long length = 0;
	std::string verifiedTail;
	LogRecord record;
	std::string reason;
	if (expectedOffset != log.bytes || !log.size(&length) || length < expectedOffset ||
		log.tail.size() > expectedOffset ||
		!log.read(expectedOffset - log.tail.size(), log.tail.size(), &verifiedTail) || verifiedTail != log.tail ||
		line.empty() || line.back() != '\n' || !parseRecordLine(line.substr(0, line.size() - 1), &record, &reason) ||
		record.logInstance != log.instance || record.seq != log.seq + 1)
	{
		return APPEND_RECOVERY_REQUIRED;
	}
	if (retry)
	{
		std::string written;
		if (length != expectedOffset + line.size() || !log.read(expectedOffset, line.size(), &written) || written != line)
		{
			return APPEND_RECOVERY_REQUIRED;
		}
	}
	else
	{
		if (length != expectedOffset)
		{
			return APPEND_RECOVERY_REQUIRED;
		}
		if (COMPANION_FAULT("claimlog.owned.torn_kill"))
		{
			log.write(expectedOffset, line.substr(0, line.size() / 2));
			log.flush();
			COMPANION_FAULT_KILL("claimlog.owned.torn_kill");
		}
		if (!log.write(expectedOffset, line))
		{
			return log.size(&length) && length == expectedOffset ? APPEND_FAILED : APPEND_RECOVERY_REQUIRED;
		}
	}
	if (COMPANION_FAULT("claimlog.owned.fail_flush") || !log.flush())
	{
		return APPEND_UNCERTAIN;
	}
	if (!log.size(&length) || length != expectedOffset + line.size())
	{
		return APPEND_RECOVERY_REQUIRED;
	}
	COMPANION_FAULT_KILL("claimlog.owned.before_witness");
	const std::string digest = Durable::sha256HexOf(log.digest + line);
	if (COMPANION_FAULT("claimlog.owned.fail_witness") ||
		!writeWitness(log.paths.witnessPath, log.instance, record.seq, length, digest))
	{
		return APPEND_UNCERTAIN;
	}
	COMPANION_FAULT_KILL("claimlog.owned.after_witness");
	log.seq = record.seq;
	log.bytes = length;
	log.digest = digest;
	log.tail = line;
	return APPEND_ACKNOWLEDGED;
}

OpenOutcome openClaimLog(const Durable::CommandDirectory &d, const std::string &nowIso, const std::string &newInstance)
{
	const ClaimLogPaths paths = claimLogPathsFor(d);
	OpenOutcome out;
	if (Durable::fileExists(paths.rollbackExportMarkerPath))
	{
		out.reason = "log_format_transition_requires_review";
		return out;
	}
	StartupInput in;
	std::shared_ptr<OwnedLog> owned(new OwnedLog(paths));
	if (!owned->valid() && !owned->missing)
	{
		out.reason = "log_handle_unavailable";
		out.retryable = true;
		return out;
	}

	std::string witnessBytes;
	const bool witnessPresent = Durable::readFileBytes(paths.witnessPath, &witnessBytes);
	SequenceWitness witness;
	if (witnessPresent && !readWitness(witnessBytes, &witness))
	{
		out.reason = "log_witness_unreadable";
		return out;
	}
	if (!witnessPresent && Durable::fileExists(paths.witnessPath))
	{
		out.reason = "log_witness_unreadable";
		return out;
	}
	if (owned->missing && witnessPresent)
	{
		out.reason = "log_missing";
		return out;
	}

	std::string bytes;
	unsigned long long length = 0;
	if (owned->valid())
	{
		if (!owned->size(&length) || !owned->read(0, length, &bytes))
		{
			out.reason = "log_unreadable";
			return out;
		}
		in.load = replayLogPrefix(bytes, witness.seq);
	}

	std::string anchorBytes;
	in.anchorPresent = Durable::readFileBytes(paths.anchorPath, &anchorBytes);
	if (in.anchorPresent)
	{
		in.anchorParsed = parseClaimLogAnchor(anchorBytes, &in.anchor);
	}
	in.journalPresent = Durable::readFileBytes(d.journalPath, &in.journalBytes);
	if (!in.journalPresent && Durable::fileExists(d.journalPath))
	{
		out.reason = "journal_unreadable";
		return out;
	}
	if (in.load.status == LOG_ABSENT && !in.anchorPresent)
	{
		Durable::JournalIntegrityInput ji;
		ji.anchorPresent = Durable::readFileBytes(d.anchorPath, &ji.anchorBytes);
		ji.journalPresent = in.journalPresent;
		ji.journalBytes = in.journalBytes;
		std::string resultJson;
		Durable::readFileBytes(d.resultPath, &resultJson);
		ji.result = Durable::readResultEvidence(resultJson);
		ji.backupEvidenceIds = Durable::listBackupEvidenceIds(d.backupsDir);
		ji.sessionRejectionsPresent = Durable::fileExists(d.sessionRejectionsPath);
		in.legacyVerdict = Durable::classifyJournalIntegrity(ji);
	}

	const StartupPlan plan = classifyStartup(in);
	out.decision = plan.decision;
	out.reason = plan.reason;
	if (plan.decision == STARTUP_RECOVERY_REQUIRED)
	{
		return out;
	}

	if (plan.decision != STARTUP_READY)
	{
		std::string initial;
		if (plan.decision == STARTUP_INITIALIZE_NEW)
		{
			initial = buildNewLogContent(newInstance, nowIso);
		}
		else
		{
			std::vector<Durable::SessionRejection> rejections;
			std::string rejectionBytes;
			const bool rejectionRead = Durable::readFileBytes(d.sessionRejectionsPath, &rejectionBytes);
			if ((!rejectionRead && Durable::fileExists(d.sessionRejectionsPath)) ||
				(!rejectionBytes.empty() && !Durable::parseSessionRejections(rejectionBytes, &rejections)))
			{
				out.reason = "legacy_session_rejections_unreadable";
				return out;
			}
			if (!buildMigrationLogContent(newInstance, nowIso, in.journalBytes, rejections, &initial))
			{
				out.reason = "journal_unparseable";
				return out;
			}
		}
		if (!writeInitialLog(paths.logPath, initial))
		{
			out.retryable = true;
			out.reason = "log_initialization_failed";
			return out;
		}
		owned.reset(new OwnedLog(paths));
		if (!owned->size(&length) || !owned->read(0, length, &bytes) || bytes != initial)
		{
			out.reason = "log_initialization_identity_uncertain";
			return out;
		}
		in.load = replayLogPrefix(bytes, 0);
	}
	else if (!witnessPresent)
	{
		out.reason = "log_witness_missing";
		return out;
	}

	if (in.load.status != LOG_LOADED)
	{
		out.reason = "log_unreadable_after_open";
		return out;
	}
	if (witnessPresent && (witness.instance != in.load.index.instance ||
		witness.seq > in.load.index.lastSeq || static_cast<unsigned long long>(witness.bytes) != in.load.witnessedBytes ||
		witness.digest != in.load.witnessedDigest))
	{
		out.reason = "log_witness_mismatch";
		return out;
	}
	if (witness.seq < in.load.index.lastSeq)
	{
		// A complete suffix can have survived before its witness was recorded. Restore the lower
		// bound without handing out a claim: replay consumes every surviving claim by construction.
		if (!owned->flush() || !writeWitness(paths.witnessPath, in.load.index.instance, in.load.index.lastSeq,
			in.load.validBytes, in.load.prefixDigest))
		{
			out.reason = "log_witness_write_failed";
			return out;
		}
	}
	owned->instance = in.load.index.instance;
	owned->seq = in.load.index.lastSeq;
	owned->bytes = in.load.validBytes;
	owned->digest = in.load.prefixDigest;
	const std::string::size_type previousNewline = bytes.size() > 1 ? bytes.rfind('\n', bytes.size() - 2) : std::string::npos;
	owned->tail = bytes.substr(previousNewline == std::string::npos ? 0 : previousNewline + 1);
	out.ready = true;
	out.ownedLog = owned;
	out.load = std::move(in.load);
	return out;
}

} // namespace CompanionCommandClaimLog

} // namespace OpenXcom
