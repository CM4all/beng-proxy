// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#pragma once

#include <cstdint>
#include <limits>
#include <utility> // for std::cmp_less_equal()

#include <sys/types.h> // for off_t

/**
 * The maximum message body size we accept from a peer.  No real body
 * is that large; refusing larger announcements keeps sums of several
 * of them far away from an integer overflow.
 */
static constexpr uint_least64_t MAX_HTTP_BODY_SIZE = uint_least64_t{1} << 48;

/* several callers store such a length in an off_t variable */
static_assert(std::cmp_less_equal(MAX_HTTP_BODY_SIZE,
				  std::numeric_limits<off_t>::max()));
