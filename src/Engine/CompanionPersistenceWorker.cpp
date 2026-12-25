/*
 * Open X-Com Companion — bounded persistence worker (Stage 4 revision 4, 4F-B). See header.
 */
#include "CompanionPersistenceWorker.h"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace OpenXcom
{

namespace CompanionPersistenceWorker
{

namespace
{

struct WorkerState
{
	std::mutex mutex;
	std::condition_variable wake;
	std::condition_variable idle;
	std::deque<JobPtr> queue;
	JobPtr running;
	/// AUDIT-10 PD-02: the worker's own reference to the job that just finished is still alive. It
	/// counts as pending, so pending() == 0 (and the idle signal) imply the worker holds no job and
	/// therefore none of the resources a job owns (for example a claim-log handle).
	bool releasing;
	bool async;
	bool threadStarted;
	bool stopping;
	bool held;
	WorkerState() : releasing(false), async(false), threadStarted(false), stopping(false), held(false) {}
};

/// Intentionally leaked: the detached thread may still reference it during process exit.
WorkerState &state()
{
	static WorkerState *s = new WorkerState();
	return *s;
}

void workerLoop()
{
	WorkerState &s = state();
	for (;;)
	{
		JobPtr job;
		{
			std::unique_lock<std::mutex> lock(s.mutex);
			s.wake.wait(lock, [&s]() { return (!s.queue.empty() && !s.held) || !s.async; });
			if (!s.async && s.queue.empty())
			{
				s.threadStarted = false;
				s.idle.notify_all();
				return;
			}
			if (s.queue.empty() || s.held)
			{
				continue;
			}
			job = s.queue.front();
			s.queue.pop_front();
			s.running = job;
		}
		job->run();
		job->done.store(true, std::memory_order_release);
		{
			std::lock_guard<std::mutex> lock(s.mutex);
			s.running.reset();
			s.releasing = true;
		}
		// Drop the worker's reference outside the lock: a last reference may close a file handle.
		job.reset();
		{
			std::lock_guard<std::mutex> lock(s.mutex);
			s.releasing = false;
			if (s.queue.empty())
			{
				s.idle.notify_all();
			}
		}
	}
}

} // namespace

static long long g_monotonicOffsetForTestsMs = 0;

long long monotonicMs()
{
	return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count())
		+ g_monotonicOffsetForTestsMs;
}

void resetMonotonicOffsetForTests()
{
	g_monotonicOffsetForTestsMs = 0;
}

void advanceMonotonicOffsetForTests(long long deltaMs)
{
	if (deltaMs > 0)
	{
		g_monotonicOffsetForTestsMs += deltaMs;
	}
}

bool submit(const JobPtr &job)
{
	if (!job)
	{
		return false;
	}
	WorkerState &s = state();
	job->submittedMs = monotonicMs();
	{
		std::lock_guard<std::mutex> lock(s.mutex);
		if (s.stopping)
		{
			return false;
		}
		if (s.async)
		{
			if (s.queue.size() + (s.running ? 1 : 0) + (s.releasing ? 1 : 0) >= QUEUE_CAPACITY)
			{
				return false;
			}
			s.queue.push_back(job);
			s.wake.notify_one();
			return true;
		}
	}
	job->run();
	job->done.store(true, std::memory_order_release);
	return true;
}

void enableAsync()
{
	WorkerState &s = state();
	std::lock_guard<std::mutex> lock(s.mutex);
	s.async = true;
	s.stopping = false;
	if (!s.threadStarted)
	{
		s.threadStarted = true;
		std::thread(workerLoop).detach();
	}
}

bool asyncEnabled()
{
	WorkerState &s = state();
	std::lock_guard<std::mutex> lock(s.mutex);
	return s.async;
}

std::size_t pending()
{
	WorkerState &s = state();
	std::lock_guard<std::mutex> lock(s.mutex);
	return s.queue.size() + (s.running ? 1 : 0) + (s.releasing ? 1 : 0);
}

long long oldestPendingAgeMs()
{
	WorkerState &s = state();
	std::lock_guard<std::mutex> lock(s.mutex);
	const JobPtr oldest = s.running ? s.running : (s.queue.empty() ? JobPtr() : s.queue.front());
	if (!oldest)
	{
		return 0;
	}
	const long long age = monotonicMs() - oldest->submittedMs;
	return age < 0 ? 0 : age;
}

bool stalled()
{
	return oldestPendingAgeMs() >= STALL_THRESHOLD_MS;
}

void shutdownDrain(int maxMs)
{
	WorkerState &s = state();
	std::unique_lock<std::mutex> lock(s.mutex);
	s.stopping = true;
	s.held = false;
	s.wake.notify_all();
	if (!s.async)
	{
		return;
	}
	s.idle.wait_for(lock, std::chrono::milliseconds(maxMs < 0 ? 0 : maxMs),
		[&s]() { return s.queue.empty() && !s.running && !s.releasing; });
}

void holdForTests(bool hold)
{
	WorkerState &s = state();
	std::lock_guard<std::mutex> lock(s.mutex);
	s.held = hold;
	s.wake.notify_all();
}

void resetToInlineForTests()
{
	WorkerState &s = state();
	std::unique_lock<std::mutex> lock(s.mutex);
	s.held = false;
	s.wake.notify_all();
	s.idle.wait(lock, [&s]() { return s.queue.empty() && !s.running && !s.releasing; });
	s.async = false;
	s.stopping = false;
	s.wake.notify_all();
	s.idle.wait_for(lock, std::chrono::milliseconds(2000), [&s]() { return !s.threadStarted; });
}

} // namespace CompanionPersistenceWorker

} // namespace OpenXcom
