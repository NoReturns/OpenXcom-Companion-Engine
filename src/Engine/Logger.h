#pragma once
/*
 * Copyright 2010-2016 OpenXcom Developers.
 *
 * This file is part of OpenXcom.
 *
 * OpenXcom is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * OpenXcom is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with OpenXcom.  If not, see <http://www.gnu.org/licenses/>.
 */
#ifdef _MSC_VER
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <stdio.h>
#include "CrossPlatform.h"

namespace OpenXcom
{

/**
 * Defines the various severity levels of
 * information logged by the game.
 */
enum SeverityLevel
{
	LOG_FATAL,		/**< Something horrible has happened and the game is going to die! */
	LOG_ERROR,		/**< Something bad happened but we can still move on. */
	LOG_WARNING,	/**< Something weird happened, nothing special but it's good to know. */
	LOG_INFO,		/**< Useful information for users/developers to help debug and figure stuff out. */
	LOG_DEBUG,		/**< Purely test stuff to help developers implement, not really relevant to users. */
	LOG_VERBOSE     /**< Extra details that even developers won't really need 90% of the time. */
};

/**
 * AUDIT-10 A10-10 test support: blocks the log writer inside its file-write step until opened, which
 * simulates stalled storage deterministically. Shared ownership: it outlives any writer waiting on it.
 */
struct LogWriteGateForTests
{
	std::mutex mutex;
	std::condition_variable cv;
	bool closed;
	int entered;
	LogWriteGateForTests() : closed(true), entered(0) {}
	void open()
	{
		std::lock_guard<std::mutex> lock(mutex);
		closed = false;
		cv.notify_all();
	}
	/// Writer side: records entry, then waits until opened.
	void pass()
	{
		std::unique_lock<std::mutex> lock(mutex);
		++entered;
		cv.notify_all();
		cv.wait(lock, [this]() { return !closed; });
	}
	bool waitEntered(int count, int maxMs)
	{
		std::unique_lock<std::mutex> lock(mutex);
		return cv.wait_for(lock, std::chrono::milliseconds(maxMs), [this, count]() { return entered >= count; });
	}
};

/**
 * R04-03: optional background writer for the log file, so a Log() statement on the game thread
 * never opens, appends to and closes openxcom.log itself. Off by default (harnesses and tools stay
 * synchronous); main() enables it and drains it on exit. Bounded: when the queue is full, lines
 * are counted and a single "dropped" line is written in their place. FATAL lines drain the queue
 * (bounded) and are then written synchronously.
 *
 * AUDIT-10 A10-10: everything the writer thread touches (mutex, condition variables, queue, flags)
 * lives in a separately allocated State that the thread co-owns. A shutdown that times out on
 * stalled storage detaches the writer without waiting, and the writer can still finish its write
 * later and release the State itself: it never touches this object, so neither the static
 * destructor nor a later enableAsync() (which creates a fresh State) can pull state from under it.
 * Lines left in a timed-out writer's queue are written when its storage recovers, possibly after
 * later synchronous lines (the bounded shutdown cannot preserve order across a stall).
 */
class LogFileSink
{
public:
	static const std::size_t CAPACITY = 4096;

	static LogFileSink &instance()
	{
		static LogFileSink sink;
		return sink;
	}

	/// Public for lifetime tests (production uses instance()).
	LogFileSink() : _lastShutdownDrained(true) {}

	void enableAsync()
	{
		std::lock_guard<std::mutex> lock(_mutex);
		if (_state)
		{
			return;
		}
		std::shared_ptr<State> state(new State());
		state->gate = _gateForTests;
		_state = state;
		_thread = std::thread(&LogFileSink::run, state);
	}

	bool asyncEnabled()
	{
		std::lock_guard<std::mutex> lock(_mutex);
		return static_cast<bool>(_state);
	}

	/// Queues one formatted line. False when the sink is synchronous (the caller writes it).
	bool enqueue(const std::string &path, const std::string &line)
	{
		const std::shared_ptr<State> s = current();
		if (!s)
		{
			return false;
		}
		std::lock_guard<std::mutex> lock(s->mutex);
		if (!s->accepting)
		{
			return false;
		}
		if (s->queue.size() >= CAPACITY)
		{
			++s->dropped;
			return true;
		}
		s->queue.push_back(std::make_pair(path, line));
		s->wake.notify_one();
		return true;
	}

	/// Waits at most @p maxMs for every queued line to be written. True when the queue is empty.
	bool flush(int maxMs)
	{
		const std::shared_ptr<State> s = current();
		if (!s)
		{
			return true;
		}
		std::unique_lock<std::mutex> lock(s->mutex);
		return s->idle.wait_for(lock, std::chrono::milliseconds(maxMs < 0 ? 0 : maxMs), [&s]() { return drainedLocked(*s); });
	}

	/// Drains for at most @p maxMs, then stops the writer. Later lines are written synchronously.
	/// Joins a drained writer (bounded: nothing is left to write and no line can be queued); detaches a
	/// stalled one, which keeps its own State alive until it returns.
	void shutdown(int maxMs)
	{
		const std::shared_ptr<State> s = current();
		if (!s)
		{
			return;
		}
		bool drained = false;
		{
			std::unique_lock<std::mutex> lock(s->mutex);
			drained = s->idle.wait_for(lock, std::chrono::milliseconds(maxMs < 0 ? 0 : maxMs), [&s]() { return drainedLocked(*s); });
			s->accepting = false;
			s->stopping = true;
			s->wake.notify_all();
		}
		std::thread writer;
		{
			std::lock_guard<std::mutex> lock(_mutex);
			if (_state == s)
			{
				_state.reset();
				writer.swap(_thread);
			}
			_lastShutdownDrained = drained;
		}
		if (writer.joinable())
		{
			if (drained)
			{
				writer.join();
			}
			else
			{
				writer.detach(); // storage stalled: do not hold up exit
			}
		}
	}

	void holdForTests(bool hold)
	{
		const std::shared_ptr<State> s = current();
		if (!s)
		{
			return;
		}
		std::lock_guard<std::mutex> lock(s->mutex);
		s->held = hold;
		s->wake.notify_one();
	}

	std::size_t pendingForTests()
	{
		const std::shared_ptr<State> s = current();
		if (!s)
		{
			return 0;
		}
		std::lock_guard<std::mutex> lock(s->mutex);
		return s->queue.size();
	}

	/// Test support: the gate applies to writers started by later enableAsync() calls.
	void setWriteGateForTests(const std::shared_ptr<LogWriteGateForTests> &gate)
	{
		std::lock_guard<std::mutex> lock(_mutex);
		_gateForTests = gate;
	}

	/// Test support: observes the current writer State's lifetime (expired once every owner released it).
	std::weak_ptr<void> stateForTests()
	{
		std::lock_guard<std::mutex> lock(_mutex);
		return std::weak_ptr<void>(_state);
	}

	bool lastShutdownDrainedForTests()
	{
		std::lock_guard<std::mutex> lock(_mutex);
		return _lastShutdownDrained;
	}

	~LogFileSink()
	{
		// exit() paths that skip main()'s drain: write what is queued (bounded), then detach rather than
		// join or terminate a live thread during static destruction. The writer owns its State.
		std::shared_ptr<State> s;
		std::thread writer;
		{
			std::lock_guard<std::mutex> lock(_mutex);
			s.swap(_state);
			writer.swap(_thread);
		}
		if (s)
		{
			std::unique_lock<std::mutex> lock(s->mutex);
			s->idle.wait_for(lock, std::chrono::milliseconds(500), [&s]() { return drainedLocked(*s); });
			s->accepting = false;
			s->stopping = true;
			s->wake.notify_all();
		}
		if (writer.joinable())
		{
			writer.detach();
		}
	}

private:
	struct State
	{
		std::mutex mutex;
		std::condition_variable wake;
		std::condition_variable idle;
		std::deque<std::pair<std::string, std::string> > queue;
		bool accepting;
		bool stopping;
		bool writing;
		bool held;
		std::size_t dropped;
		std::shared_ptr<LogWriteGateForTests> gate;
		State() : accepting(true), stopping(false), writing(false), held(false), dropped(0) {}
	};

	LogFileSink(const LogFileSink &);
	LogFileSink &operator=(const LogFileSink &);

	std::shared_ptr<State> current()
	{
		std::lock_guard<std::mutex> lock(_mutex);
		return _state;
	}

	static bool drainedLocked(const State &s)
	{
		return s.queue.empty() && s.dropped == 0 && !s.writing;
	}

	static void appendLines(const std::string &path, const std::string &text)
	{
		FILE *file = fopen(path.c_str(), "a");
		if (file)
		{
			fprintf(file, "%s", text.c_str());
			fflush(file);
			fclose(file);
		}
		else
		{
			fprintf(stderr, "%s", text.c_str());
			fflush(stderr);
		}
	}

	/// Writer thread. Touches only @p s (co-owned) and the file system.
	static void run(std::shared_ptr<State> s)
	{
		std::unique_lock<std::mutex> lock(s->mutex);
		for (;;)
		{
			s->wake.wait(lock, [&s]() { return s->stopping || (!s->held && (!s->queue.empty() || s->dropped != 0)); });
			if (s->queue.empty() && s->dropped == 0)
			{
				s->idle.notify_all();
				if (s->stopping)
				{
					return;
				}
				continue;
			}
			std::deque<std::pair<std::string, std::string> > batch;
			batch.swap(s->queue);
			const std::size_t dropped = s->dropped;
			s->dropped = 0;
			s->writing = true;
			const std::shared_ptr<LogWriteGateForTests> gate = s->gate;
			lock.unlock();
			std::string path;
			std::string text;
			for (std::deque<std::pair<std::string, std::string> >::const_iterator it = batch.begin(); it != batch.end(); ++it)
			{
				if (it->first != path && !text.empty())
				{
					appendLines(path, text);
					text.clear();
				}
				path = it->first;
				text += it->second;
			}
			if (dropped != 0)
			{
				std::ostringstream note;
				note << "[" << CrossPlatform::now() << "]\t[WARN]\tLogger: " << dropped << " log line(s) dropped (queue full)\n";
				text += note.str();
			}
			if (gate)
			{
				gate->pass(); // test-only stall inside the write step
			}
			if (!text.empty())
			{
				appendLines(path.empty() ? std::string("openxcom.log") : path, text);
			}
			lock.lock();
			s->writing = false;
			if (s->queue.empty() && s->dropped == 0)
			{
				s->idle.notify_all();
			}
		}
	}

	std::mutex _mutex; ///< guards the members below (never held across file I/O)
	std::shared_ptr<State> _state;
	std::thread _thread;
	std::shared_ptr<LogWriteGateForTests> _gateForTests;
	bool _lastShutdownDrained;
};

/**
 * A basic logging and debugging class, prints output to stdout/files.
 * @note Wasn't really satisfied with any of the libraries around
 * so I rolled my own. Based on http://www.drdobbs.com/cpp/logging-in-c/201804215
 */
class Logger
{
public:
	Logger();
	virtual ~Logger();
	std::ostringstream& get(SeverityLevel level = LOG_INFO);

	static SeverityLevel& reportingLevel();
	static std::string& logFile();
	static std::string toString(SeverityLevel level);
	/// R04-03: write the log file from a background thread (main() only), and drain it on exit.
	static void enableAsyncFile() { LogFileSink::instance().enableAsync(); }
	static void shutdownAsyncFile(int maxMs) { LogFileSink::instance().shutdown(maxMs); }
protected:
	std::ostringstream os;
	SeverityLevel _level;
private:
	Logger(const Logger&);
};

inline Logger::Logger() : _level(LOG_INFO)
{
}

inline std::ostringstream& Logger::get(SeverityLevel level)
{
	_level = level;
	os << "[" << toString(level) << "]" << "\t";
	return os;
}

inline Logger::~Logger()
{
	os << std::endl;
	std::ostringstream ss;
	ss << "[" << CrossPlatform::now() << "]" << "\t" << os.str();
	LogFileSink &sink = LogFileSink::instance();
	if (_level != LOG_FATAL && sink.enqueue(logFile(), ss.str()))
	{
		if (reportingLevel() == LOG_DEBUG || reportingLevel() == LOG_VERBOSE)
		{
			fprintf(stderr, "%s", os.str().c_str());
			fflush(stderr);
		}
		return;
	}
	if (_level == LOG_FATAL)
	{
		sink.flush(500); // keep earlier lines ahead of the fatal one
	}
	FILE *file = fopen(logFile().c_str(), "a");
	if (file)
	{
		fprintf(file, "%s", ss.str().c_str());
		fflush(file);
		fclose(file);
	}
	if (!file || reportingLevel() == LOG_DEBUG || reportingLevel() == LOG_VERBOSE)
	{
		fprintf(stderr, "%s", os.str().c_str());
		fflush(stderr);
	}
}

inline SeverityLevel& Logger::reportingLevel()
{
	static SeverityLevel reportingLevel = LOG_DEBUG;
	return reportingLevel;
}

inline std::string& Logger::logFile()
{
	static std::string logFile = "openxcom.log";
	return logFile;
}

inline std::string Logger::toString(SeverityLevel level)
{
	static const char* const buffer[] = {"FATAL", "ERROR", "WARN", "INFO", "DEBUG", "VERB"};
	return buffer[level];
}

#define Log(level) \
	if (level > Logger::reportingLevel()) ; \
	else Logger().get(level)

}
