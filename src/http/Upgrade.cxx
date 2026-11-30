// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "Upgrade.hxx"
#include "CommonHeaders.hxx"
#include "Headers.hxx"
#include "strmap.hxx"
#include "util/StringAPI.hxx"

#include <iterator> // for std::next

bool
http_is_upgrade(const StringMap &headers) noexcept
{
	return headers.Contains(upgrade_header);
}

bool
http_is_supported_upgrade(const char *upgrade) noexcept
{
	return upgrade != nullptr &&
		StringIsEqualIgnoreCase(upgrade, "websocket");
}

bool
http_is_supported_upgrade(const StringMap &headers) noexcept
{
	const auto r = headers.EqualRange(upgrade_header);
	return r.first != r.second && std::next(r.first) == r.second &&
		http_is_supported_upgrade(r.first->value);
}

bool
http_is_upgrade(const HttpHeaders &headers) noexcept
{
	return http_is_upgrade(headers.GetMap());
}
