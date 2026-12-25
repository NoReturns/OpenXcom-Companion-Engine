#pragma once
/*
 * Open X-Com Companion — read-only battlescape snapshot export (opt-in).
 */
#include <memory>
#include <string>

namespace OpenXcom
{

class SavedBattleGame;
class SavedGame;
class Mod;

class CompanionSnapshot
{
public:
	/// Writes schema v5 YAML when under the 256 KiB cap; otherwise schema v4 without terrain (same intelligence).
	/// When OPENXCOM_COMPANION_SNAPSHOT_PATH is set and battle state qualifies.
	/// When @p outSnapshotSha256 is non-null, receives 64-char lowercase hex SHA-256 of the final written UTF-8 YAML.
	/// When @p mod is set, also refreshes companion-rules-reference.json beside the snapshot (same as Ctrl+Shift+R).
	static bool tryExport(SavedBattleGame *battle, std::string *outSnapshotSha256 = 0, Mod *mod = 0);
	/// R04-02: same capture as tryExport on the calling thread, but the file writes run on the
	/// persistence worker in submission order (ahead of any later claim-log append or result projection).
	/// The export is recorded (sha, state version, freshness binding, stale-inbox archive) only when
	/// serviceDeferredExports observes the snapshot on disk. Returns true once submitted; inline mode
	/// returns the write outcome. @p outSnapshotSha256 receives the digest as tryExport does.
	static bool tryExportDeferred(SavedBattleGame *battle, std::string *outSnapshotSha256 = 0, Mod *mod = 0);

	/// AUDIT-10 A10-04: a prepared digest is not evidence that its bytes were published. An export
	/// attempt records how this particular export ended, so a terminal result can claim its digest
	/// only once the snapshot with that digest is on disk.
	enum ExportPublication
	{
		EXPORT_NOT_PREPARED,  ///< nothing was captured (no snapshot path, not the player's side, ...)
		EXPORT_PENDING,       ///< admitted to the persistence worker, outcome not observed yet
		EXPORT_PUBLISHED,          ///< the snapshot file with this digest was written
		EXPORT_ADMISSION_REFUSED,  ///< never written: worker queue full behind an older export
		EXPORT_WRITE_FAILED        ///< the write (or its atomic rename) failed
	};
	struct ExportAttempt;
	typedef std::shared_ptr<ExportAttempt> ExportAttemptPtr;
	/// tryExportDeferred that also returns the attempt (null when nothing was prepared).
	static bool tryExportDeferred(SavedBattleGame *battle, std::string *outSnapshotSha256, Mod *mod, ExportAttemptPtr *attempt);
	static ExportPublication exportPublication(const ExportAttemptPtr &attempt);
	/// Digest of the attempt's prepared bytes (empty when not prepared).
	static std::string exportAttemptDigest(const ExportAttemptPtr &attempt);
	/// Test support: wall time of the synchronous write when the attempt fell back to the calling thread
	/// (worker refused admission with no older export pending); -1 when it did not.
	static long long exportAttemptSynchronousMsForTests(const ExportAttemptPtr &attempt);
	/// Game thread: records completed deferred exports, oldest first.
	static void serviceDeferredExports(SavedBattleGame *battle);
	/// Game thread: synchronous writers of the export files call this first, so an older deferred
	/// write cannot overtake theirs. Waits at most 2 s; false when writes are still pending.
	static bool waitForDeferredExports(SavedBattleGame *battle = 0);
	/// Publishes companion-soldier-control.json beside OPENXCOM_COMPANION_SNAPSHOT_PATH (engine authoritative).
	static bool tryPublishSoldierControl(SavedBattleGame *battle, SavedGame *campaign);
};

}
