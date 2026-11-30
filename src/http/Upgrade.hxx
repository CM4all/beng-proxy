// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

/*
 * Helpers for implementing HTTP "Upgrade".
 */

#pragma once

#include "http/Status.hxx"

class StringMap;
class HttpHeaders;

static constexpr bool
http_is_upgrade(HttpStatus status) noexcept
{
	return status == HttpStatus::SWITCHING_PROTOCOLS;
}

/**
 * Does the "Upgrade" header exist?
 */
[[gnu::pure]]
bool
http_is_upgrade(const StringMap &headers) noexcept;

/**
 * Is this a protocol we are willing to upgrade to?  Only WebSocket is
 * supported; forwarding another protocol (e.g. "h2c") would turn the
 * connection into a tunnel which carries requests past our
 * per-request policy.
 */
[[gnu::pure]]
bool
http_is_supported_upgrade(const char *upgrade) noexcept;

/**
 * Does this request ask for a protocol upgrade we support?  More than
 * one "Upgrade" header is equivalent to a list value, which is not
 * supported.
 */
[[gnu::pure]]
bool
http_is_supported_upgrade(const StringMap &headers) noexcept;

/**
 * Does the "Upgrade" header exist?
 */
[[gnu::pure]]
bool
http_is_upgrade(const HttpHeaders &headers) noexcept;

[[gnu::pure]]
static inline bool
http_is_upgrade(HttpStatus status, const StringMap &headers) noexcept
{
	return http_is_upgrade(status) && http_is_upgrade(headers);
}

[[gnu::pure]]
static inline bool
http_is_upgrade(HttpStatus status, const HttpHeaders &headers) noexcept
{
	return http_is_upgrade(status) && http_is_upgrade(headers);
}
