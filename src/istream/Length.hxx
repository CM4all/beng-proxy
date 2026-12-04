// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#pragma once

#include "util/IntOverflow.hxx"

#include <cstdint>
#include <limits>

struct IstreamLength {
	/**
	 * Non-negative number of bytes which will be
	 * available in this #Istream (eventually).
	 */
	uint_least64_t length;

	/**
	 * True if the #Istream ends after #bytes.  False if
	 * an unknown number of bytes may follow (maybe zero).
	 */
	bool exhaustive;

	/**
	 * Add a number of bytes.  Some of the lengths being added up
	 * are announced by untrusted peers; on overflow, saturate and
	 * stop claiming to know where the stream ends, because a
	 * wrapped sum would frame a message much too short.
	 */
	constexpr IstreamLength &operator+=(uint_least64_t other) noexcept {
		if (AddOverflow(length, other, length)) [[unlikely]] {
			length = std::numeric_limits<uint_least64_t>::max();
			exhaustive = false;
		}

		return *this;
	}

	constexpr IstreamLength &operator+=(const IstreamLength &other) noexcept {
		exhaustive = exhaustive && other.exhaustive;
		return *this += other.length;
	}

	constexpr IstreamLength operator+(const IstreamLength &other) const noexcept {
		auto result = *this;
		result += other;
		return result;
	}
};
