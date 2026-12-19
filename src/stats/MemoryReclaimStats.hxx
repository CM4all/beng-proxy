// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#pragma once

#include <chrono>
#include <cstdint>

/**
 * Metrics for the proactive memory reclaim of #CgroupMemoryThrottle.
 */
struct MemoryReclaimStats {
	/**
	 * How many proactive reclaim runs have completed?
	 */
	uint_least64_t n_reclaims = 0;

	/**
	 * How many of these could not reclaim the requested amount
	 * (EAGAIN)?
	 */
	uint_least64_t n_unsuccessful_reclaims = 0;

	/**
	 * The total duration of all proactive reclaim runs.
	 */
	std::chrono::steady_clock::duration total_reclaim_duration{};

	/**
	 * The total number of bytes reclaimed proactively.
	 */
	uint_least64_t total_reclaimed_bytes = 0;

	/**
	 * The current page cache reserve [bytes]; see
	 * CgroupMemoryThrottle::cache_reserve.
	 */
	uint_least64_t cache_reserve = 0;
};
