// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#pragma once

#include "stats/CgroupPressureStats.hxx"
#include "stats/MemoryReclaimStats.hxx"
#include "spawn/CgroupMemoryWatch.hxx"
#include "spawn/Interface.hxx"
#include "event/CoarseTimerEvent.hxx"
#include "event/DeferEvent.hxx"
#include "event/FineTimerEvent.hxx"
#include "event/SocketEvent.hxx"
#include "util/ByteSizes.hxx"
#include "util/IntrusiveList.hxx"

#include <algorithm> // for std::min(), std::max()

class CgroupPressureHandler;

/**
 * Wraps #CgroupMemoryWatch and adds a timer that checks whether we
 * have fallen below the configured limit.
 *
 * Additionally, implements the #SpawnService interface which
 * throttles the Enqueue() method as long as we're under pressure.
 */
class CgroupMemoryThrottle final : public SpawnService {
	/**
	 * The pressure thresholds are calculated as a percentage of
	 * the configured memory limit (memory.high or memory.max),
	 * but the clearance from this limit may not be larger than
	 * these numbers.  This avoids excessive reservations on large
	 * servers with lots of RAM.
	 */
	static constexpr uint_least64_t MAX_LIGHT_PRESSURE_CLEARANCE = 8_GiB;
	static constexpr uint_least64_t MAX_HEAVY_PRESSURE_CLEARANCE = 2_GiB;

	/**
	 * The upper bound of #cache_reserve is calculated as a
	 * percentage of the limit, but no more than this.
	 */
	static constexpr uint_least64_t MAX_CACHE_RESERVE = 64_GiB;

	/**
	 * The time constant for the decay of #cache_reserve.  In the
	 * steady state, the reserve equals the amount of page cache
	 * refaulted in this period.
	 */
	static constexpr Event::Duration CACHE_RESERVE_DECAY = std::chrono::minutes{10};

	/**
	 * When the limit is reached, reclaim memory proactively to
	 * get this far below it, so child processes don't need to
	 * reclaim memory when they allocate.
	 */
	static constexpr uint_least64_t RECLAIM_HEADROOM = 1_GiB;

	/**
	 * Escalate (see CgroupPressure::escalation) only if the
	 * deficit has grown by at least this amount since the last
	 * call, and reset the escalation if it has shrunk by this
	 * amount, so measurement noise does not count.
	 */
	static constexpr uint_least64_t ESCALATION_MARGIN = 64_MiB;

	/**
	 * How long is a "memory.current" value reused before the file
	 * is read again?
	 */
	static constexpr Event::Duration MEMORY_USAGE_CACHE_AGE = std::chrono::milliseconds{50};

	/**
	 * The assumed memory usage of a child process that has just
	 * been spawned [bytes].  A rough estimate, deliberately on the
	 * high side.
	 */
	static constexpr uint_least64_t SPAWN_RESERVE_SIZE = 64_MiB;

	/**
	 * The time constant for the decay of #spawn_reserve, i.e. the
	 * assumed delay until "memory.current" has caught up with a
	 * newly spawned child process.
	 */
	static constexpr Event::Duration SPAWN_RESERVE_DECAY = std::chrono::seconds{2};

	CgroupPressureHandler &handler;

	/**
	 * The configured memory limit [bytes].  Zero if none is
	 * configured.
	 */
	const uint_least64_t limit;

	/**
	 * Memory usage above this value means "under light pressure".
	 * In this state, unused processes are stopped.
	 */
	const uint_least64_t light_pressure_threshold;

	/**
	 * Memory usage above this value means "under heavy pressure".
	 * In this state, no new processes will be spawned.
	 */
	const uint_least64_t heavy_pressure_threshold;

	/**
	 * The upper bound of #cache_reserve.
	 */
	const uint_least64_t max_cache_reserve;

	/**
	 * The lower bound of #cache_reserve (1% of the limit).  The
	 * refault rate misses some of the cost of reclaiming, e.g.
	 * dentries/inodes, and refaults of files whose inodes have
	 * been reclaimed.
	 */
	const uint_least64_t min_cache_reserve;

	/**
	 * Reclaimable page cache up to this amount is counted as used,
	 * to leave room for its working set (see
	 * CgroupMemoryWatch::GetEffectiveMemoryUsage()).  It follows
	 * the refault rate; see UpdateCacheReserve().
	 */
	uint_least64_t cache_reserve;

	/**
	 * The "workingset_refault_file" value [bytes] and the time
	 * of the last UpdateCacheReserve() call.  UINT64_MAX before
	 * the first call.
	 */
	uint_least64_t last_refault_file = UINT64_MAX;
	Event::TimePoint cache_reserve_time;

	CgroupMemoryWatch watch;

	/**
	 * Connection to the spawner's "reclaim" process (see
	 * LaunchSpawnServerResult::reclaim); undefined if not
	 * available.
	 */
	SocketEvent reclaim_socket;

	/**
	 * When was the current request sent to #reclaim_socket?  Zero
	 * if we're not waiting for a response.
	 */
	Event::TimePoint reclaim_start{};

	/**
	 * The number of bytes requested from #reclaim_socket.
	 */
	uint_least64_t reclaim_amount;

	/**
	 * The most recently obtained GetMemoryUsage() and
	 * GetSpawnMemoryUsage() values and the time they expire.
	 * Reading the cgroup files flushes the cgroup statistics of
	 * the whole subtree which is expensive, and this cache limits
	 * the rate of those reads.
	 */
	uint_least64_t cached_memory_usage, cached_spawn_memory_usage;
	Event::TimePoint cached_memory_usage_expires;

	/**
	 * The total assumed memory usage of child processes which were
	 * spawned recently; see #SPAWN_RESERVE_SIZE.  Usage is
	 * expected to rise by this amount above
	 * #spawn_reserve_base; see GetProjectedMemoryUsage().
	 */
	uint_least64_t spawn_reserve = 0;

	/**
	 * The measured memory usage when a process was last spawned.
	 */
	uint_least64_t spawn_reserve_base = 0;

	/**
	 * When was #spawn_reserve last decayed?
	 */
	Event::TimePoint spawn_reserve_time;

	/**
	 * This timer repeats the memory pressure check periodically
	 * after pressure was once reported until we're below the
	 * threshold.
	 */
	CoarseTimerEvent repeat_timer;

	/**
	 * Invokes CgroupPressureHandler::OnCgroupPressure() for
	 * MaybeCheckMemoryWarning(), which runs inside Enqueue().
	 */
	DeferEvent defer_pressure;

	SpawnService &next_spawn_service;

	/**
	 * An Enqueue() callback that is waiting for us to go below
	 * the pressure threshold.
	 */
	struct Waiting;
	IntrusiveList<Waiting> waiting;

	/**
	 * Periodically checks if we're below the pressure threshold
	 * and invokes one #waiting item.
	 */
	FineTimerEvent retry_waiting_timer;

	/**
	 * When did we last check for a memory warning?  This
	 * throttles reading from the "memory.current" file.
	 */
	Event::TimePoint last_check;

	unsigned repeat_counter = 0;

	/**
	 * The deficit (memory usage above #light_pressure_threshold)
	 * passed to the handler by the last InvokeHandler() call.
	 */
	uint_least64_t last_deficit = 0;

	CgroupPressureStats stats;
	MemoryReclaimStats reclaim_stats;

public:
	/**
	 * @param _reclaim_socket see LaunchSpawnServerResult::reclaim
	 */
	CgroupMemoryThrottle(EventLoop &event_loop,
			     FileDescriptor group_fd,
			     SpawnService &_next_spawn_service,
			     CgroupPressureHandler &_handler,
			     uint_least64_t _limit,
			     UniqueSocketDescriptor &&_reclaim_socket);

	~CgroupMemoryThrottle() noexcept;

	auto &GetEventLoop() const noexcept {
		return watch.GetEventLoop();
	}

	const auto &GetStats() const noexcept {
		return stats;
	}

	MemoryReclaimStats GetReclaimStats() const noexcept {
		auto result = reclaim_stats;
		result.cache_reserve = cache_reserve;
		return result;
	}

private:
	static constexpr uint_least64_t CalculateLightPressureThreshold(uint_least64_t limit) noexcept {
		uint_least64_t threshold = limit / 10 * 9;
		if (threshold + MAX_LIGHT_PRESSURE_CLEARANCE < limit)
			threshold = limit - MAX_LIGHT_PRESSURE_CLEARANCE;
		return threshold;
	}

	static constexpr uint_least64_t CalculateHeavyPressureThreshold(uint_least64_t limit) noexcept {
		uint_least64_t threshold = limit / 16 * 15;
		if (threshold + MAX_HEAVY_PRESSURE_CLEARANCE < limit)
			threshold = limit - MAX_HEAVY_PRESSURE_CLEARANCE;
		return threshold;
	}

	static constexpr uint_least64_t CalculateCacheReserve(uint_least64_t limit) noexcept {
		return std::min(limit / 10, MAX_CACHE_RESERVE);
	}

	/**
	 * Update #cached_memory_usage and #cached_spawn_memory_usage
	 * (unless they are still fresh).
	 */
	void UpdateMemoryUsage() noexcept;

	/**
	 * A non-throwing and caching wrapper for
	 * CgroupMemoryWatch::GetEffectiveMemoryUsage().  Errors are
	 * logged to #stderr (returning 0).
	 */
	uint_least64_t GetMemoryUsage() noexcept {
		UpdateMemoryUsage();
		return cached_memory_usage;
	}

	/**
	 * Like GetMemoryUsage(), but without #cache_reserve, i.e. all
	 * cheaply reclaimable memory is excluded.  The reserve is
	 * only a goal for stopping idle processes; spawning new
	 * processes is delayed only if the kernel cannot easily make
	 * room for them.
	 */
	uint_least64_t GetSpawnMemoryUsage() noexcept {
		UpdateMemoryUsage();
		return cached_spawn_memory_usage;
	}

	/**
	 * Apply the decay to #cache_reserve and add the page cache
	 * refaulted since the last call.
	 */
	void UpdateCacheReserve(Event::TimePoint now,
				uint_least64_t refault_file) noexcept;

	/**
	 * Apply the decay to #spawn_reserve and return its new value.
	 */
	uint_least64_t GetSpawnReserve() noexcept;

	void AddSpawnReserve() noexcept {
		const uint_least64_t usage = GetSpawnMemoryUsage();
		spawn_reserve = GetProjectedMemoryUsage() - usage + SPAWN_RESERVE_SIZE;
		spawn_reserve_base = usage;
	}

	/**
	 * Like GetSpawnMemoryUsage(), but accounts for the memory which
	 * child processes spawned recently are expected to occupy.
	 * The growth of "memory.current" cannot be attributed to
	 * them, so the reserve is a floor and not added on top of
	 * measured growth.
	 *
	 * This is only for deciding whether to spawn more processes.
	 * The decision to stop processes is made on measured memory
	 * only.
	 */
	uint_least64_t GetProjectedMemoryUsage() noexcept {
		return std::max(GetSpawnMemoryUsage(),
				spawn_reserve_base + GetSpawnReserve());
	}

	/**
	 * Returns 0 if we're below #pressure_threshold, or the
	 * current memory usage if we're above the threshold
	 */
	uint_least64_t IsUnderPressure(uint_least64_t threshold) noexcept;

	uint_least64_t IsUnderLightPressure() noexcept {
		return IsUnderPressure(light_pressure_threshold);
	}

	bool IsReclaimBusy() const noexcept {
		return reclaim_start != Event::TimePoint{};
	}

	/**
	 * @param raw_usage the "memory.current" value
	 */
	void MaybeReclaim(uint_least64_t raw_usage) noexcept;

	/**
	 * Like MaybeReclaim(uint_least64_t), but read
	 * "memory.current".
	 */
	void MaybeReclaim() noexcept;
	void OnReclaimSocketReady(unsigned events) noexcept;

	/**
	 * Invoke the #CgroupPressureHandler.
	 *
	 * @param usage the current GetMemoryUsage() value
	 */
	void InvokeHandler(uint_least64_t usage) noexcept;

	void OnMemoryWarning(uint_least64_t memory_usage, bool pressure) noexcept;
	void OnRepeatTimer() noexcept;
	void OnDeferredPressure() noexcept;
	void MaybeCheckMemoryWarning() noexcept;
	void OnRetryWaitingTimer() noexcept;

	// virtual methods from SpawnService
	std::unique_ptr<ChildProcessHandle> SpawnChildProcess(std::string_view name,
							      PreparedChildProcess &&params) override;
	void Enqueue(EnqueueCallback callback, CancellablePointer &cancel_ptr) noexcept override;
};
