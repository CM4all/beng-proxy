// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#pragma once

#include <cstdint>

/**
 * Describes the kind and the magnitude of pressure reported to
 * #CgroupPressureHandler.
 */
struct CgroupPressure {
	enum class Kind : uint8_t {
		/**
		 * Not enough memory.  #amount is the number of bytes
		 * above the threshold (including the page cache
		 * reserve).
		 */
		MEMORY,

		/**
		 * Too many tasks.  #amount is the number of tasks
		 * above the threshold.
		 */
		PIDS,
	};

	Kind kind;

	/**
	 * For #MEMORY, the amount may be zero if the pressure was
	 * reported by the kernel (PSI) below the threshold.
	 */
	uint_least64_t amount;

	/**
	 * How many times in a row the pressure has not decreased;
	 * the handler may use this to escalate.
	 */
	unsigned escalation;
};

/**
 * Handler for #CgroupMemoryThrottle and #CgroupPidsThrottle.
 */
class CgroupPressureHandler {
public:
	/**
	 * There is pressure on some resource occupied by our spawned
	 * processes.  The handler shall do something to reduce
	 * resource usage (e.g. kill some processes).
	 */
	virtual void OnCgroupPressure(const CgroupPressure &pressure) noexcept = 0;
};
