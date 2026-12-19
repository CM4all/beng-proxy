// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "MemoryReclaimStats.hxx"
#include "stats/MemoryReclaimStats.hxx"
#include "memory/GrowingBuffer.hxx"
#include "time/Cast.hxx"

using std::string_view_literals::operator""sv;

namespace Prometheus {

void
Write(GrowingBuffer &buffer, const MemoryReclaimStats &stats) noexcept
{
	buffer.Fmt(R"(
# HELP beng_proxy_memory_reclaims Total number of proactive reclaim runs
# TYPE beng_proxy_memory_reclaims counter

# HELP beng_proxy_memory_unsuccessful_reclaims Total number of proactive reclaim runs which could not reclaim the requested amount
# TYPE beng_proxy_memory_unsuccessful_reclaims counter

# HELP beng_proxy_memory_reclaim_duration Total time spent in proactive reclaim
# TYPE beng_proxy_memory_reclaim_duration counter

# HELP beng_proxy_memory_reclaimed_bytes Total number of bytes reclaimed proactively
# TYPE beng_proxy_memory_reclaimed_bytes counter

# HELP beng_proxy_memory_cache_reserve Amount of reclaimable page cache which is counted as used
# TYPE beng_proxy_memory_cache_reserve gauge

beng_proxy_memory_reclaims {}
beng_proxy_memory_unsuccessful_reclaims {}
beng_proxy_memory_reclaim_duration {:e}
beng_proxy_memory_reclaimed_bytes {}
beng_proxy_memory_cache_reserve {}
)"sv,
		   stats.n_reclaims,
		   stats.n_unsuccessful_reclaims,
		   ToFloatSeconds(stats.total_reclaim_duration),
		   stats.total_reclaimed_bytes,
		   stats.cache_reserve);
}

} // namespace Prometheus
