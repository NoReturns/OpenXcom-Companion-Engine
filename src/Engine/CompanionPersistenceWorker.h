#pragma once
/*
 * Open X-Com Companion — bounded persistence worker (REMEDIATION-P0 Stage 4 revision 4, 4F-B).
 * Design: companion/docs/REMEDIATION-P0-STAGE4-DURABILITY-DESIGN.md §19.3.
 *
 * One worker thread runs file-system jobs in submission order (FIFO), so an advisory projection
 * submitted after an authoritative append can never overtake it. The game thread submits jobs and
 * later observes `done`; it never waits on a job. Job objects carry their own results; the game
 * thread reads them only after `done` is set (release/acquire ordering).
 *
 * Inline mode (the default) runs each job synchronously inside submit(). Harnesses use it so a
 * single tick observes the complete outcome. Production enables the thread from main().
 */
#include <atomic>
#include <cstddef>
#include <memory>

namespace OpenXcom
{

namespace CompanionPersistenceWorker
{

struct Job
{
	std::atomic<bool> done;
	long long submittedMs;
	Job() : done(false), submittedMs(0) {}
	virtual ~Job() {}
	/// Runs on the worker thread (or inline). Must not touch game state.
	virtual void run() = 0;
};

typedef std::shared_ptr<Job> JobPtr;

const std::size_t QUEUE_CAPACITY = 64;
const long long STALL_THRESHOLD_MS = 10000;
const int SHUTDOWN_DRAIN_MS = 2000;

/// Queues a job. Returns false (job not queued, not run) when the queue is full or the worker is
/// shutting down; the caller retries later. In inline mode the job has run when this returns.
bool submit(const JobPtr &job);

/// Starts the worker thread (production). Idempotent.
void enableAsync();
bool asyncEnabled();

/// Jobs queued or running.
std::size_t pending();
/// Age of the oldest queued or running job, 0 when idle.
long long oldestPendingAgeMs();
bool stalled();

/// Normal shutdown: stop accepting jobs and wait up to `maxMs` for queued jobs to finish. Jobs
/// still queued afterwards are abandoned; authoritative records they would have written are
/// recovered from the log at the next start, exactly as after abrupt termination.
void shutdownDrain(int maxMs);

/// Test support: while held, the worker thread does not start new jobs (simulates a stalled
/// device). Has no effect in inline mode.
void holdForTests(bool hold);
/// Test support: return to inline mode after a test that enabled async (waits for the queue).
void resetToInlineForTests();

long long monotonicMs();

/// Test support: shift monotonicMs() for deterministic authority-age cases (harness only).
void resetMonotonicOffsetForTests();
void advanceMonotonicOffsetForTests(long long deltaMs);

} // namespace CompanionPersistenceWorker

} // namespace OpenXcom
