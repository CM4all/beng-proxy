// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "CgroupPidsThrottle.hxx"
#include "CgroupPressureHandler.hxx"
#include "spawn/ProcessHandle.hxx"
#include "event/Loop.hxx"
#include "util/Cancellable.hxx"
#include "util/PrintException.hxx"

#include <fmt/core.h>

#include <cassert>

struct CgroupPidsThrottle::Waiting final : IntrusiveListHook<IntrusiveHookMode::AUTO_UNLINK>, Cancellable {
	const EnqueueCallback callback;
	CancellablePointer &cancel_ptr;

	Waiting(EnqueueCallback _callback,
		CancellablePointer &_cancel_ptr) noexcept
		:callback(_callback), cancel_ptr(_cancel_ptr) {
		cancel_ptr = *this;
	}

	// virtual methods from Cancellable
	void Cancel() noexcept override {
		delete this;
	}
};

CgroupPidsThrottle::CgroupPidsThrottle(EventLoop &event_loop,
				       FileDescriptor group_fd,
				       SpawnService &_next_spawn_service,
				       CgroupPressureHandler &_handler,
				       uint_least64_t _limit)
	:handler(_handler),
	 limit(_limit),
	 light_pressure_threshold(limit / 10 * 9),
	 heavy_pressure_threshold(limit / 16 * 15),
	 watch(event_loop, group_fd, BIND_THIS_METHOD(OnPidsWarning)),
	 repeat_timer(event_loop, BIND_THIS_METHOD(OnRepeatTimer)),
	 defer_pressure(event_loop, BIND_THIS_METHOD(OnDeferredPressure)),
	 next_spawn_service(_next_spawn_service),
	 retry_waiting_timer(event_loop, BIND_THIS_METHOD(OnRetryWaitingTimer))
{
	assert(limit > 0);
}

CgroupPidsThrottle::~CgroupPidsThrottle() noexcept = default;

inline uint_least64_t
CgroupPidsThrottle::GetPidsCurrent() const noexcept
{
	try {
		return watch.GetPidsCurrent();
	} catch (...) {
		PrintException(std::current_exception());
		return 0;
	}
}

inline uint_least64_t
CgroupPidsThrottle::IsUnderPressure(uint_least64_t threshold) const noexcept
{
	const uint_least64_t usage = GetPidsCurrent();
	return usage >= threshold ? usage : 0;
}

inline void
CgroupPidsThrottle::OnPidsWarning(uint_least64_t usage) noexcept
{
	last_check = GetEventLoop().SteadyNow();

	if (usage < light_pressure_threshold) {
		/* false alarm - we're well below the configured
		   limit */
		repeat_counter = 0;
		return;
	}

	fmt::print(stderr, "Spawner PIDs warning: {} of {} pids used\n",
		   usage, limit);

	InvokeHandler(usage);

	repeat_timer.ScheduleEarlier(std::chrono::seconds{2});
}

inline void
CgroupPidsThrottle::OnRepeatTimer() noexcept
{
	last_check = GetEventLoop().SteadyNow();

	const uint_least64_t usage = IsUnderLightPressure();
	if (usage == 0)
		return;

	/* repeat until we have a safe margin below the configured
	   pids limit to avoid hitting the limit */

	++repeat_counter;

	fmt::print(stderr, "Spawner PIDs warning (repeat {}): {} of {} pids used\n",
		   repeat_counter, usage, limit);

	InvokeHandler(usage);

	repeat_timer.Schedule(std::chrono::seconds{2});
}

inline void
CgroupPidsThrottle::MaybeCheckPidsWarning() noexcept
{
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

	fmt::print(stderr, "Spawner PIDs warning: {} of {} pids used\n",
		   usage, limit);

	/* not synchronously: the handler may destroy objects which
	   are currently calling Enqueue() */
	defer_pressure.Schedule();

	repeat_timer.Schedule(std::chrono::seconds{2});
}

inline void
CgroupPidsThrottle::InvokeHandler(uint_least64_t usage) noexcept
{
	assert(usage >= light_pressure_threshold);

	handler.OnCgroupPressure({
		.kind = CgroupPressure::Kind::PIDS,
		.amount = usage - light_pressure_threshold + 1,
		.escalation = repeat_counter,
	});
}

inline void
CgroupPidsThrottle::OnDeferredPressure() noexcept
{
	if (const auto usage = IsUnderLightPressure(); usage > 0)
		InvokeHandler(usage);
}

std::unique_ptr<ChildProcessHandle>
CgroupPidsThrottle::SpawnChildProcess(std::string_view name, PreparedChildProcess &&params)
{
	return next_spawn_service.SpawnChildProcess(name, std::move(params));
}

void
CgroupPidsThrottle::Enqueue(EnqueueCallback _callback, CancellablePointer &cancel_ptr) noexcept
{
	if (!repeat_timer.IsPending() && !retry_waiting_timer.IsPending()) {
		/* check for pids warnings to prevent hitting the limit */
		MaybeCheckPidsWarning();

		next_spawn_service.Enqueue(_callback, cancel_ptr);
		return;
	}

	if (!IsUnderHeavyPressure()) {
		next_spawn_service.Enqueue(_callback, cancel_ptr);
		return;
	}

	auto *w = new Waiting(_callback, cancel_ptr);
	waiting.push_back(*w);

	retry_waiting_timer.ScheduleEarlier(std::chrono::milliseconds{250});
}

inline void
CgroupPidsThrottle::OnRetryWaitingTimer() noexcept
{
	if (waiting.empty())
		// all waiters were canceled
		return;

	if (IsUnderHeavyPressure()) {
		// still under pressure - try again later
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
	   hitting the pids limit again */
	if (!waiting.empty())
		retry_waiting_timer.Schedule(std::chrono::milliseconds{20});
}
