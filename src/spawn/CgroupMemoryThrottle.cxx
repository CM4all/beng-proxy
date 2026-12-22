// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "CgroupMemoryThrottle.hxx"
#include "CgroupPressureHandler.hxx"
#include "spawn/ProcessHandle.hxx"
#include "event/Loop.hxx"
#include "net/SocketError.hxx"
#include "net/UniqueSocketDescriptor.hxx"
#include "util/Cancellable.hxx"
#include "util/PrintException.hxx"
#include "util/SpanCast.hxx"

#include <fmt/core.h>

#include <cassert>

struct CgroupMemoryThrottle::Waiting final : IntrusiveListHook<IntrusiveHookMode::AUTO_UNLINK>, Cancellable {
	CgroupMemoryThrottle &parent;
	const Event::TimePoint start_time;

	const EnqueueCallback callback;
	CancellablePointer &cancel_ptr;

	Waiting(CgroupMemoryThrottle &_parent,
		EnqueueCallback _callback,
		CancellablePointer &_cancel_ptr) noexcept
		:parent(_parent),
		 start_time(parent.GetEventLoop().SteadyNow()),
		 callback(_callback),
		 cancel_ptr(_cancel_ptr)
	{
		cancel_ptr = *this;
		++parent.stats.n_throttled;
	}

	~Waiting() noexcept {
		parent.stats.total_throttle_duration += parent.GetEventLoop().SteadyNow() - start_time;
	}

	// virtual methods from Cancellable
	void Cancel() noexcept override {
		++parent.stats.n_canceled;
		delete this;
	}
};

CgroupMemoryThrottle::CgroupMemoryThrottle(EventLoop &event_loop,
					   FileDescriptor group_fd,
					   SpawnService &_next_spawn_service,
					   CgroupPressureHandler &_handler,
					   uint_least64_t _limit,
					   UniqueSocketDescriptor &&_reclaim_socket)
	:handler(_handler),
	 limit(_limit),
	 light_pressure_threshold(CalculateLightPressureThreshold(limit)),
	 heavy_pressure_threshold(CalculateHeavyPressureThreshold(limit)),
	 max_cache_reserve(CalculateCacheReserve(limit)),
	 min_cache_reserve(std::min(limit / 100, max_cache_reserve)),
	 /* start small; UpdateCacheReserve() adds all refaults
	    immediately, so it grows quickly if needed */
	 cache_reserve(min_cache_reserve),
	 cache_reserve_time(event_loop.SteadyNow()),
	 watch(event_loop, group_fd, BIND_THIS_METHOD(OnMemoryWarning)),
	 reclaim_socket(event_loop, BIND_THIS_METHOD(OnReclaimSocketReady)),
	 repeat_timer(event_loop, BIND_THIS_METHOD(OnRepeatTimer)),
	 defer_pressure(event_loop, BIND_THIS_METHOD(OnDeferredPressure)),
	 next_spawn_service(_next_spawn_service),
	 retry_waiting_timer(event_loop, BIND_THIS_METHOD(OnRetryWaitingTimer))
{
	if (limit > RECLAIM_HEADROOM && _reclaim_socket.IsDefined()) {
		reclaim_socket.Open(_reclaim_socket.Release());
		reclaim_socket.ScheduleRead();
	}
}

CgroupMemoryThrottle::~CgroupMemoryThrottle() noexcept
{
	reclaim_socket.Close();
}

void
CgroupMemoryThrottle::UpdateMemoryUsage() noexcept
{
	const auto now = GetEventLoop().SteadyNow();
	if (now < cached_memory_usage_expires)
		return;

	try {
		const auto e = watch.GetEffectiveMemoryUsage(cache_reserve);
		cached_memory_usage = e.usage;

		/* the part of the reserve which was counted in
		   "usage" */
		const uint_least64_t counted = std::min(e.reclaimable,
							cache_reserve);
		cached_spawn_memory_usage = e.usage > counted
			? e.usage - counted
			: 0;

		UpdateCacheReserve(now, e.refault_file);
	} catch (...) {
		PrintException(std::current_exception());
		cached_memory_usage = cached_spawn_memory_usage = 0;
	}

	cached_memory_usage_expires = now + MEMORY_USAGE_CACHE_AGE;
}

inline void
CgroupMemoryThrottle::UpdateCacheReserve(Event::TimePoint now,
					 uint_least64_t refault_file) noexcept
{
	/* milliseconds to avoid overflows in the multiplications
	   below */
	constexpr auto decay = std::chrono::duration_cast<std::chrono::milliseconds>(CACHE_RESERVE_DECAY);

	const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - cache_reserve_time);
	cache_reserve_time = now;

	if (last_refault_file == UINT64_MAX) {
		/* the counter includes all refaults since the cgroup
		   was created; only remember it */
		last_refault_file = refault_file;
		return;
	}

	const uint_least64_t refaulted = refault_file - last_refault_file;
	last_refault_file = refault_file;

	if (elapsed >= decay)
		/* after a long pause, use the average refault
		   rate */
		cache_reserve = refaulted / elapsed.count() * decay.count();
	else
		cache_reserve += refaulted - cache_reserve * elapsed.count() / decay.count();

	cache_reserve = std::clamp(cache_reserve,
				   min_cache_reserve, max_cache_reserve);
}

uint_least64_t
CgroupMemoryThrottle::GetSpawnReserve() noexcept
{
	/* the reserve gets multiplied with the elapsed time below;
	   doing that in nanoseconds would overflow at 8 GiB, and
	   milliseconds are precise enough here */
	constexpr auto decay = std::chrono::duration_cast<std::chrono::milliseconds>(SPAWN_RESERVE_DECAY);

	const auto now = GetEventLoop().SteadyNow();
	const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - spawn_reserve_time);
	spawn_reserve_time = now;

	if (elapsed >= decay)
		spawn_reserve = 0;
	else
		spawn_reserve -= spawn_reserve * elapsed.count() / decay.count();

	return spawn_reserve;
}

inline uint_least64_t
CgroupMemoryThrottle::IsUnderPressure(uint_least64_t threshold) noexcept
{
	const uint_least64_t usage = GetMemoryUsage();
	return usage >= threshold ? usage : 0;
}

inline void
CgroupMemoryThrottle::MaybeReclaim(uint_least64_t raw_usage) noexcept
{
	if (!reclaim_socket.IsDefined() || IsReclaimBusy() ||
	    /* CgroupMemoryWatch failed to read "memory.current" */
	    raw_usage == UINT64_MAX)
		return;

	const uint_least64_t target = limit - RECLAIM_HEADROOM;
	if (raw_usage <= target)
		return;

	/* not limited by #cache_reserve: this close to the limit,
	   the kernel would reclaim this memory anyway, but
	   synchronously in the allocating child processes */
	const uint_least64_t amount = raw_usage - target;

	if (reclaim_socket.GetSocket().WriteNoWait(ReferenceAsBytes(amount)) < 0) {
		fmt::print(stderr, "Failed to send to the reclaim process: {}\n",
			   (const char *)SocketErrorMessage{});
		reclaim_socket.Close();
		return;
	}

	reclaim_start = GetEventLoop().SteadyNow();
	reclaim_amount = amount;
}

inline void
CgroupMemoryThrottle::OnReclaimSocketReady(unsigned) noexcept
{
	int error;
	if (reclaim_socket.GetSocket().ReadNoWait(ReferenceAsWritableBytes(error)) != sizeof(error)) {
		fmt::print(stderr, "Reclaim process has exited\n");
		reclaim_socket.Close();
		return;
	}

	if (error != 0 &&
	    /* EAGAIN means less than the requested amount could be
	       reclaimed */
	    error != EAGAIN)
		fmt::print(stderr, "Failed to write memory.reclaim: {}\n",
			   strerror(error));

	if (IsReclaimBusy()) {
		++reclaim_stats.n_reclaims;
		reclaim_stats.total_reclaim_duration += GetEventLoop().SteadyNow() - reclaim_start;

		/* on EAGAIN, the kernel doesn't tell how much was
		   reclaimed */
		if (error == 0)
			reclaim_stats.total_reclaimed_bytes += reclaim_amount;
		else if (error == EAGAIN)
			++reclaim_stats.n_unsuccessful_reclaims;
	}

	reclaim_start = {};

	if (error == 0) {
		/* continue if the headroom was used up meanwhile;
		   not on EAGAIN, which would retry in vain */
		MaybeReclaim();
	}
}

void
CgroupMemoryThrottle::MaybeReclaim() noexcept
{
	if (!reclaim_socket.IsDefined() || IsReclaimBusy())
		return;

	try {
		MaybeReclaim(watch.GetMemoryUsage());
	} catch (...) {
		PrintException(std::current_exception());
	}
}

inline void
CgroupMemoryThrottle::OnMemoryWarning(uint_least64_t raw_usage, bool pressure) noexcept
{
	last_check = GetEventLoop().SteadyNow();

	MaybeReclaim(raw_usage);

	/* the value passed by #CgroupMemoryWatch includes
	   reclaimable memory; don't use it */
	const uint_least64_t usage = GetMemoryUsage();

	if (limit > 0 && usage < light_pressure_threshold && !pressure) {
		/* false alarm - we're well below the configured
		   limit */
		repeat_counter = 0;
		return;
	}

	if (repeat_timer.IsPending())
		/* OnRepeatTimer() will take care of this */
		return;

	fmt::print(stderr, "Spawner memory warning{}: {} of {} bytes used\n",
		   pressure ? " (pressure)" : "", usage, limit);

	InvokeHandler(usage);

	if (limit > 0)
		repeat_timer.ScheduleEarlier(std::chrono::seconds{2});
}

inline void
CgroupMemoryThrottle::OnRepeatTimer() noexcept
{
	assert(limit > 0);

	last_check = GetEventLoop().SteadyNow();

	MaybeReclaim();

	const uint_least64_t usage = IsUnderLightPressure();
	if (usage == 0) {
		repeat_counter = 0;
		return;
	}

	/* repeat until we have a safe margin below the configured
	   memory limit to avoid too much kernel shrinker
	   contention */

	if (const uint_least64_t deficit = usage - light_pressure_threshold;
	    last_deficit > 0 && deficit >= last_deficit + ESCALATION_MARGIN)
		/* the deficit has grown since the last call;
		   escalate */
		++repeat_counter;
	else if (deficit + ESCALATION_MARGIN <= last_deficit)
		/* the deficit is shrinking; the last discards were
		   enough */
		repeat_counter = 0;

	fmt::print(stderr, "Spawner memory warning (repeat {}): {} of {} bytes used\n",
		   repeat_counter, usage, limit);

	InvokeHandler(usage);

	repeat_timer.Schedule(std::chrono::seconds{2});
}

inline void
CgroupMemoryThrottle::MaybeCheckMemoryWarning() noexcept
{
	if (limit == 0)
		// no limit configured
		return;

	const auto now = GetEventLoop().SteadyNow();
	if (now < last_check + std::chrono::seconds{1})
		// we already checked recently
		return;

	last_check = now;

	const auto usage = IsUnderLightPressure();
	if (usage == 0) {
		repeat_counter = 0;
		return;
	}

	fmt::print(stderr, "Spawner memory warning: {} of {} bytes used\n",
		   usage, limit);

	/* not synchronously: the handler may destroy objects which
	   are currently calling Enqueue() */
	defer_pressure.Schedule();

	repeat_timer.Schedule(std::chrono::seconds{2});
}

inline void
CgroupMemoryThrottle::InvokeHandler(uint_least64_t usage) noexcept
{
	last_deficit = usage > light_pressure_threshold
		? usage - light_pressure_threshold
		: 0;

	handler.OnCgroupPressure({
		.kind = CgroupPressure::Kind::MEMORY,
		.amount = last_deficit,
		.escalation = repeat_counter,
	});
}

inline void
CgroupMemoryThrottle::OnDeferredPressure() noexcept
{
	InvokeHandler(GetMemoryUsage());
}

std::unique_ptr<ChildProcessHandle>
CgroupMemoryThrottle::SpawnChildProcess(std::string_view name, PreparedChildProcess &&params)
{
	auto handle = next_spawn_service.SpawnChildProcess(name, std::move(params));
	AddSpawnReserve();
	return handle;
}

void
CgroupMemoryThrottle::Enqueue(EnqueueCallback _callback, CancellablePointer &cancel_ptr) noexcept
{
	if (!repeat_timer.IsPending() && !retry_waiting_timer.IsPending()) {
		/* check for memory warnings to prevent running into
                   the kernel shrinker */
		MaybeCheckMemoryWarning();

		next_spawn_service.Enqueue(_callback, cancel_ptr);
		return;
	}

	assert(limit > 0);

	/* if others are already waiting, this one needs to wait as
	   well; else it would overtake them and defeat the hysteresis
	   implemented by OnRetryWaitingTimer() */
	if (waiting.empty() &&
	    GetProjectedMemoryUsage() < heavy_pressure_threshold) {
		next_spawn_service.Enqueue(_callback, cancel_ptr);
		return;
	}

	auto *w = new Waiting(*this, _callback, cancel_ptr);
	waiting.push_back(*w);

	retry_waiting_timer.ScheduleEarlier(std::chrono::milliseconds{250});
}

inline void
CgroupMemoryThrottle::OnRetryWaitingTimer() noexcept
{
	if (waiting.empty())
		// all waiters were canceled
		return;

	if (GetProjectedMemoryUsage() >= heavy_pressure_threshold) {
		/* still under pressure (or processes spawned recently
		   are not accounted for yet) - try again later */

		/* make sure the handler keeps freeing memory
		   meanwhile */
		repeat_timer.ScheduleEarlier(std::chrono::seconds{2});

		retry_waiting_timer.Schedule(std::chrono::milliseconds{100});
		return;
	}

	/* below the threshold - handle one Enqueue() callback */
	waiting.pop_front_and_dispose([this](auto *w){
		next_spawn_service.Enqueue(w->callback, w->cancel_ptr);
		delete w;
	});

	/* re-schedule the timer to handle more Enqueue() callbacks
	   really soon; this is throttled using the timer to avoid
	   running into memory pressure again */
	if (!waiting.empty())
		retry_waiting_timer.Schedule(std::chrono::milliseconds{20});
}
