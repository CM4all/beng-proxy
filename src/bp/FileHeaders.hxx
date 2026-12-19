// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

/*
 * Handle the request/response headers for static files.
 */

#pragma once

#include "http/Range.hxx"

#include <chrono>

#include <sys/types.h>

template<typename Clock> class ClockCache;
class AllocatorPtr;
class HttpHeaders;
struct statx;

struct file_request {
	HttpRangeRequest range;

	explicit constexpr file_request(off_t _size) noexcept:range(_size) {}
};

[[gnu::nonnull]]
void
file_response_headers(HttpHeaders &headers, AllocatorPtr alloc,
		      const ClockCache<std::chrono::system_clock> &system_clock,
		      const char *content_type,
		      const struct statx &st,
		      std::chrono::seconds expires_relative,
		      bool processor_first) noexcept;
