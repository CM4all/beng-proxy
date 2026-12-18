// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#pragma once

#include "stats/CacheStats.hxx"
#include "io/Logger.hxx"
#include "util/DeleteDisposer.hxx"
#include "util/IntrusiveCache.hxx"
#include "util/IntrusiveList.hxx"

#include <string>

enum class Arch : uint_least8_t;
enum class HttpStatus : uint_least16_t;
struct IncomingHttpRequest;
struct TranslationInvalidateRequest;
struct TranslateRequest;
struct TranslateResponse;
struct CacheStats;

class LbTranslationCache final {
	static constexpr std::size_t SITE_BUCKETS = 32 * 1024;
	static constexpr std::size_t HOST_BUCKETS = 64 * 1024;
	static constexpr std::size_t N_BUCKETS = 128 * 1024;

	const LLogger logger;

public:
	struct Item {
		IntrusiveCacheHook cache_hook;
		IntrusiveHashSetHook<IntrusiveHookMode::AUTO_UNLINK> per_site_hook;
		IntrusiveHashSetHook<IntrusiveHookMode::AUTO_UNLINK> per_host_hook;

		std::string key;

		std::string redirect, message, pool, canonical_host, site, analytics_id, generator;

		/**
		 * The length of the "host" part within #key, i.e. the
		 * position of the pipe char.
		 */
		std::size_t host_length;

		HttpStatus status = {};
		uint16_t https_only = 0;

		Arch arch;

		[[nodiscard]]
		explicit Item(const char *_key, const TranslateResponse &response) noexcept;

		[[gnu::pure]]
		size_t GetAllocatedMemory() const noexcept {
			return sizeof(*this) + key.length() +
				redirect.length() + message.length() +
				pool.length() + canonical_host.length() + site.length() +
				analytics_id.length() + generator.length();
		}

		std::string_view GetHost() const noexcept {
			return std::string_view{key}.substr(0, host_length);
		}

		std::string_view GetListenerTag() const noexcept {
			return std::string_view{key}.substr(host_length + 1);
		}

		/**
		 * Match the key against VARY settings in a
		 * #TranslateRequest (for #CONTROL_TCACHE_INVALIDATE).
		 */
		[[gnu::pure]]
		bool MatchKey(const TranslateRequest &request) const noexcept;

		struct GetKey {
			[[gnu::pure]]
			std::string_view operator()(const Item &item) const noexcept {
				return item.key;
			}
		};

		struct GetSite {
			[[gnu::pure]]
			std::string_view operator()(const Item &item) const noexcept {
				return item.site;
			}
		};

		struct GetHostValue {
			[[gnu::pure]]
			std::string_view operator()(const Item &item) const noexcept {
				/* without the underscore prefix (only
				   items with a host are in #per_host) */
				return item.GetHost().substr(1);
			}
		};

		struct SizeOf {
			[[gnu::pure]]
			std::size_t operator()(const Item &item) const noexcept {
				return item.GetAllocatedMemory();
			}
		};
	};

	struct Vary {
		bool host = false;
		bool listener_tag = false;

	public:
		constexpr Vary() noexcept = default;

		[[nodiscard]]
		explicit Vary(const TranslateResponse &response) noexcept;

		[[nodiscard]]
		constexpr operator bool() const noexcept {
			return host || listener_tag;
		}

		void Clear() noexcept {
			host = false;
			listener_tag = false;
		}

		Vary &operator|=(const Vary other) noexcept {
			host |= other.host;
			listener_tag |= other.listener_tag;
			return *this;
		}
	};

private:
	/**
	 * This hash table maps each site name to the #Item instances
	 * with that site.  This is used to optimize the common
	 * INVALIDATE=SITE response, to avoid traversing the whole
	 * cache.
	 */
	IntrusiveHashSet<Item, SITE_BUCKETS,
			 IntrusiveHashSetOperators<Item, Item::GetSite,
						   std::hash<std::string_view>,
						   std::equal_to<std::string_view>>,
			 IntrusiveHashSetMemberHookTraits<&Item::per_site_hook>> per_site;

	/**
	 * This hash table maps each host name to the #Item instances
	 * with that host in their key.  This is used to optimize
	 * TCACHE_INVALIDATE with HOST.
	 */
	IntrusiveHashSet<Item, HOST_BUCKETS,
			 IntrusiveHashSetOperators<Item, Item::GetHostValue,
						   std::hash<std::string_view>,
						   std::equal_to<std::string_view>>,
			 IntrusiveHashSetMemberHookTraits<&Item::per_host_hook>> per_host;

	using Cache =
		IntrusiveCache<Item,
			       N_BUCKETS,
			       IntrusiveCacheOperators<Item,
						       Item::GetKey,
						       std::hash<std::string_view>,
						       std::equal_to<std::string_view>,
						       Item::SizeOf,
						       DeleteDisposer>,
			       IntrusiveCacheMemberHookTraits<&Item::cache_hook>>;

	Cache cache;

	Vary seen_vary;

	mutable CacheStats stats;

public:
	[[nodiscard]]
	explicit LbTranslationCache(std::size_t max_size) noexcept
		:logger("tcache"), cache(max_size) {}

	[[gnu::pure]]
	CacheStats GetStats() const noexcept;

	void Clear() noexcept;
	void Invalidate(const TranslationInvalidateRequest &request) noexcept;

	[[nodiscard]]
	const Item *Get(const IncomingHttpRequest &request,
			const char *listener_tag) noexcept;

	void Put(const IncomingHttpRequest &request,
		 const char *listener_tag,
		 const TranslateResponse &response) noexcept;
};
