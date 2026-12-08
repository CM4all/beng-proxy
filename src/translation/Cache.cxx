// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "Cache.hxx"
#include "Layout.hxx"
#include "translation/Handler.hxx"
#include "translation/Request.hxx"
#include "translation/Response.hxx"
#include "translation/Protocol.hxx"
#include "HttpMessageResponse.hxx"
#include "cache/Item.hxx"
#include "http/Status.hxx"
#include "uri/Base.hxx"
#include "uri/Verify.hxx"
#include "uri/Escape.hxx"
#include "uri/PEscape.hxx"
#include "uri/PNormalize.hxx"
#include "pool/tpool.hxx"
#include "pool/Holder.hxx"
#include "AllocatorPtr.hxx"
#include "pool/StringBuilder.hxx"
#include "pool/PSocketAddress.hxx"
#include "lib/fmt/Unsafe.hxx"
#include "lib/pcre/SharedRegex.hxx"
#include "io/Logger.hxx"
#include "util/djb_hash.hxx"
#include "util/IntrusiveForwardList.hxx"
#include "util/SpanCast.hxx"
#include "util/StringAPI.hxx"
#include "util/StringSplit.hxx"

#include <algorithm> // for std::any_of()
#include <bit> // for std::bit_ceil()
#include <cassert>

#include <time.h>
#include <string.h>
#include <stdlib.h>
#include <fcntl.h> // for AT_*
#include <sys/stat.h>
#include <errno.h>

using std::string_view_literals::operator""sv;

static constexpr std::size_t MAX_CACHE_LAYOUT = 256;
static constexpr std::size_t MAX_CACHE_CHECK = 256;
static constexpr std::size_t MAX_CACHE_CHECK_HEADER = 256;
static constexpr std::size_t MAX_CACHE_WFU = 256;
static constexpr std::size_t MAX_CONTENT_TYPE_LOOKUP = 256;
static constexpr std::size_t MAX_CHAIN = 256;
static constexpr std::size_t MAX_MOUNT_LISTEN_STREAM = 256;
static constexpr std::size_t MAX_PROBE_PATH_SUFFIXES = 256;
static constexpr std::size_t MAX_FILE_NOT_FOUND = 256;
static constexpr std::size_t MAX_DIRECTORY_INDEX = 256;
static constexpr std::size_t MAX_READ_FILE = 256;

/**
 * How many characters at the start of the cache key does
 * TranslationCache::Lookup() search for slashes?  Each slash costs
 * another probe which hashes the whole prefix, and the client controls
 * the number of slashes; without this limit, one lookup would be
 * quadratic in the URI length.
 */
static constexpr std::size_t MAX_BASE_LOOKUP = 256;

struct TranslateCacheItemTag final : IntrusiveHashSetHook<IntrusiveHookMode::AUTO_UNLINK>, IntrusiveForwardListHook {
	TranslateCacheItem &parent;

	const char *const value;

	constexpr TranslateCacheItemTag(TranslateCacheItem &_parent, const char *_value) noexcept
		:parent(_parent), value(_value) {}

	[[gnu::pure]]
	bool Match(const char *other) const noexcept {
		return StringIsEqual(value, other);
	}
};

constexpr std::string_view
TranslationCache::GetTag::operator()(const TranslateCacheItemTag &tag) const noexcept
{
	assert(tag.value != nullptr);

	return tag.value;
}

struct TranslateCacheItem final : PoolHolder, CacheItem {
	IntrusiveHashSetHook<IntrusiveHookMode::AUTO_UNLINK> per_host_siblings, per_site_siblings;

	IntrusiveForwardList<TranslateCacheItemTag> tags;

	struct {
		const char *param;
		std::span<const std::byte> session;
		std::span<const std::byte> realm_session;

		const char *listener_tag;

		const char *remote_host;
		const char *host;
		const char *accept_language;
		const char *user_agent;
		const char *query_string;

		std::span<const std::byte> internal_redirect;
		std::span<const std::byte> enotdir;

		const char *user;

		bool want;
	} request;

	TranslateResponse response;

	Pcre::SharedRegex regex, inverse_regex;

	AllocatorStats stats;

	TranslateCacheItem(PoolPtr &&_pool,
			   StringWithHash _key,
			   TranslateResponse &&_response,
			   std::chrono::steady_clock::time_point now,
			   std::chrono::seconds max_age) noexcept
		:PoolHolder(std::move(_pool)),
		 CacheItem(_key, 1, now, max_age),
		 response(std::move(_response)) {}

	TranslateCacheItem(const TranslateCacheItem &) = delete;

	~TranslateCacheItem() noexcept {
		tags.clear_and_dispose(PoolDisposer{GetPool()});
	}

	using PoolHolder::GetPool;

	[[nodiscard]]
	TranslateCacheItemTag &AddTag(const char *value) noexcept {
		const AllocatorPtr alloc{GetPool()};
		auto *tag = alloc.New<TranslateCacheItemTag>(*this, alloc.Dup(value));
		tags.push_front(*tag);
		return *tag;
	}

	[[gnu::pure]]
	bool MatchTag(const char *tag) const noexcept {
		return tag == nullptr ||
			std::any_of(tags.begin(), tags.end(),
				    [tag](const auto &i){ return i.Match(tag); });
	}

	[[gnu::pure]]
	bool MatchSite(const char *_site) const noexcept {
		assert(_site != nullptr);

		return response.site != nullptr &&
			StringIsEqual(_site, response.site);
	}

	[[gnu::pure]]
	bool VaryMatch(const TranslateRequest &request,
		       TranslationCommand command,
		       bool strict) const noexcept;

	[[gnu::pure]]
	bool VaryMatch(std::span<const TranslationCommand> vary,
		       const TranslateRequest &other_request, bool strict) const noexcept {
		for (auto i : vary)
			if (!VaryMatch(other_request, i, strict))
				return false;

		return true;
	}

	[[gnu::pure]]
	bool VaryMatch(const TranslateRequest &other_request, bool strict) const noexcept {
		return VaryMatch(response.vary, other_request, strict);
	}

	[[gnu::pure]]
	bool InvalidateMatch(std::span<const TranslationCommand> vary,
			     const char *tag,
			     const TranslateRequest &other_request) const noexcept {
		return MatchTag(tag) && VaryMatch(vary, other_request, true);
	}

	[[gnu::pure]]
	bool InvalidateMatch(std::span<const TranslationCommand> vary,
			     const char *tag,
			     const TranslateRequest &other_request,
			     const char *other_site) const noexcept {
		return (other_site == nullptr || MatchSite(other_site)) &&
			InvalidateMatch(vary, tag, other_request);
	}

	/* virtual methods from class CacheItem */
	bool Validate() const noexcept override;
	void Destroy() noexcept override;
};

struct TranslateCacheItemRemoveDisposer {
	Cache &cache;

	constexpr explicit TranslateCacheItemRemoveDisposer(Cache &_cache) noexcept
		:cache(_cache) {}

	void operator()(TranslateCacheItem *item){
		cache.Remove(*item);
	}

	void operator()(TranslateCacheItemTag *i){
		operator()(&i->parent);
	}
};

std::string_view
TranslationCache::GetHost::operator()(const TranslateCacheItem &item) const noexcept
{
	return item.request.host != nullptr
		? std::string_view{item.request.host}
		: std::string_view{};
}

std::string_view
TranslationCache::GetSite::operator()(const TranslateCacheItem &item) const noexcept
{
	assert(item.response.site != nullptr);

	return item.response.site;
}

struct TranslationCache::PerHostSetHookTraits : IntrusiveHashSetMemberHookTraits<&TranslateCacheItem::per_host_siblings> {};
struct TranslationCache::PerSiteSetHookTraits: IntrusiveHashSetMemberHookTraits<&TranslateCacheItem::per_site_siblings> {};

struct TranslateCacheRequest final : TranslateHandler {
	const AllocatorPtr alloc;

	TranslationCache &cache;

	const TranslateRequest &request;

	const bool cacheable;

	/** are we looking for a "BASE" cache entry? */
	const bool find_base;

	const StringWithHash key;

	TranslateHandler *handler;

	TranslateCacheRequest(AllocatorPtr _alloc, TranslationCache &_cache,
			      const TranslateRequest &_request, StringWithHash _key,
			      bool _cacheable,
			      TranslateHandler &_handler) noexcept
		:alloc(_alloc), cache(_cache), request(_request),
		 cacheable(_cacheable),
		 find_base(false), key(_key),
		 handler(&_handler) {}

	TranslateCacheRequest(TranslateCacheRequest &) = delete;

	/* virtual methods from TranslateHandler */
	void OnTranslateResponse(UniquePoolPtr<TranslateResponse> response) noexcept override;
	void OnTranslateError(std::exception_ptr error) noexcept override;
};

static StringWithHash
tcache_uri_key(AllocatorPtr alloc, const char *uri, const char *host,
	       HttpStatus status,
	       std::span<const std::byte> layout,
	       const TranslationLayoutItem *layout_item,
	       std::span<const std::byte> check,
	       const char *check_header,
	       std::span<const std::byte> want_full_uri,
	       std::span<const std::byte> probe_path_suffixes,
	       const char *probe_suffix,
	       std::span<const std::byte> directory_index,
	       std::span<const std::byte> file_not_found,
	       std::span<const std::byte> read_file,
	       const char *script_suffix,
	       bool path_exists,
	       bool want) noexcept
{
	PoolStringBuilder<256> b;

	if (script_suffix != nullptr) {
		b.push_back(script_suffix);
		b.push_back("=SS]");
	}

	char rf_buffer[MAX_READ_FILE * 3];
	if (read_file.data() != nullptr) {
		b.emplace_back(UriEscapeView(rf_buffer, read_file));
		b.push_back("=RF]");
	}

	char di_buffer[MAX_DIRECTORY_INDEX * 3];
	if (directory_index.data() != nullptr) {
		b.emplace_back(UriEscapeView(di_buffer, directory_index));
		b.push_back("=DIR]");
	}

	char fnf_buffer[MAX_FILE_NOT_FOUND * 3];
	if (file_not_found.data() != nullptr) {
		b.emplace_back(UriEscapeView(fnf_buffer, file_not_found));
		b.push_back("=FNF]");
	}

	char pps_buffer[MAX_PROBE_PATH_SUFFIXES * 3];
	if (probe_path_suffixes.data() != nullptr) {
		b.emplace_back(UriEscapeView(pps_buffer, probe_path_suffixes));
		b.push_back("=PPS");

		if (probe_suffix != nullptr) {
			b.push_back(":");
			b.push_back(probe_suffix);
			b.push_back("]");
		}
	} else {
		assert(probe_suffix == nullptr);
	}

	if (path_exists)
		b.push_back("|PE_");

	if (want)
		b.push_back("|W_");

	char wfu_buffer[MAX_CACHE_WFU * 3];
	if (want_full_uri.data() != nullptr) {
		b.push_back("|WFU=");
		b.emplace_back(UriEscapeView(wfu_buffer, want_full_uri));
	}

	char layout_buffer[MAX_CACHE_LAYOUT * 3];
	if (layout.data() != nullptr) {
		b.emplace_back(UriEscapeView(layout_buffer, layout));

		if (layout_item != nullptr) {
			switch (layout_item->GetType()) {
			case TranslationLayoutItem::Type::EXACT:
				b.push_back("-=");
				break;

			case TranslationLayoutItem::Type::BASE:
				b.push_back("--");
				break;

			case TranslationLayoutItem::Type::REGEX:
				b.push_back("-~");
				break;
			}

			b.emplace_back(layout_item->value);
		}

		b.push_back("=L|");
	} else {
		assert(layout_item == nullptr);
	}

	char check_buffer[MAX_CACHE_CHECK * 3];
	if (check.data() != nullptr) {
		b.push_back("|CHECK=");
		b.emplace_back(UriEscapeView(check_buffer, check));
	}

	char ch_buffer[MAX_CACHE_CHECK_HEADER * 3];
	if (check_header != nullptr) {
		b.push_back("|CH=");
		b.emplace_back(UriEscapeView(ch_buffer,
					     std::string_view{check_header}));
	}

	if (host != nullptr) {
		/* workaround for a scalability problem in a large hosting
		   environment: include the Host request header in the cache
		   key */

		/* the '|' separates the host from the (client-supplied,
		   variable-length) escaped CHECK/CHECK_HEADER value in
		   front of it; without it, the field boundary would be
		   ambiguous, because both alphabets share the
		   unreserved characters */
		b.push_back("|");
		b.push_back(host);
		b.push_back(":");
	}

	char status_buffer[32];
	if (status != HttpStatus{})
		b.push_back(FmtUnsafeSV(status_buffer, "ERR{}_"sv, static_cast<unsigned>(status)));

	b.push_back(uri);

	// TODO optimize the hash calculation
	return StringWithHash{b(alloc)};
}

[[gnu::pure]]
static bool
tcache_is_content_type_lookup(const TranslateRequest &request) noexcept
{
	return request.content_type_lookup.data() != nullptr &&
		request.content_type_lookup.size() <= MAX_CONTENT_TYPE_LOOKUP &&
		request.suffix != nullptr;
}

[[gnu::pure]]
static StringWithHash
tcache_content_type_lookup_key(AllocatorPtr alloc,
			       const TranslateRequest &request) noexcept
{
	char buffer[MAX_CONTENT_TYPE_LOOKUP * 3];
	const auto content_type_lookup = UriEscapeView(buffer, request.content_type_lookup);

	return StringWithHash{
		alloc.ConcatView("CTL|", content_type_lookup, '|', request.suffix),
		djb_hash(request.content_type_lookup) ^ djb_hash_string(request.suffix),
	};
}

static StringWithHash
tcache_chain_key(AllocatorPtr alloc, const TranslateRequest &request) noexcept
{
	char buffer[MAX_CHAIN * 3];
	const auto chain = UriEscapeView(buffer, request.chain);

	char status_buffer[32];
	std::string_view status{};
	if (unsigned(request.status) != 0)
		status = FmtUnsafeSV(status_buffer, "{}", unsigned(request.status));

	return StringWithHash{
		alloc.ConcatView("CHAIN|", chain, '=', status),
		djb_hash(request.chain) ^ static_cast<unsigned>(request.status),
	};
}

static StringWithHash
tcache_mount_listen_stream_key(AllocatorPtr alloc, const TranslateRequest &request) noexcept
{
	char buffer[MAX_MOUNT_LISTEN_STREAM * 3];
	const auto mount_listen_stream = UriEscapeView(buffer, request.mount_listen_stream);

	return StringWithHash{
		alloc.ConcatView("MLS|"sv, mount_listen_stream),
		djb_hash(request.mount_listen_stream),
	};
}

[[gnu::pure]]
static StringWithHash
tcache_request_key(AllocatorPtr alloc, const TranslateRequest &request) noexcept
{
	if (tcache_is_content_type_lookup(request))
		return tcache_content_type_lookup_key(alloc, request);

	if (request.chain.data() != nullptr)
		return tcache_chain_key(alloc, request);

	if (request.mount_listen_stream.data() != nullptr)
		return tcache_mount_listen_stream_key(alloc, request);

	if (request.uri != nullptr) [[likely]]
		return tcache_uri_key(alloc, request.uri, request.host,
				      request.status,
				      request.layout, request.layout_item,
				      request.check, request.check_header,
				      request.want_full_uri,
				      request.probe_path_suffixes, request.probe_suffix,
				      request.directory_index,
				      request.file_not_found,
				      request.read_file,
				      request.script_suffix,
				      request.path_exists,
				      !request.want.empty());

	if (request.widget_type != nullptr)
		return StringWithHash{request.widget_type};

	return StringWithHash{nullptr};
}

/* check whether the request could produce a cacheable response */
[[gnu::pure]]
static bool
tcache_request_evaluate(const TranslateRequest &request) noexcept
{
	return (request.uri != nullptr || request.widget_type != nullptr ||
		request.mount_listen_stream.data() != nullptr ||
		request.chain.data() != nullptr ||
		tcache_is_content_type_lookup(request)) &&
		request.chain_header == nullptr &&
		request.recover_session == nullptr &&
		request.http_auth.data() == nullptr && // TODO: allow caching HTTP_AUTH
		request.token_auth.data() == nullptr && // TODO: allow caching TOKEN_AUTH
		request.auth.data() == nullptr &&
		request.mount_listen_stream.size() < MAX_MOUNT_LISTEN_STREAM &&
		request.chain.size() <= MAX_CHAIN &&
		request.layout.size() <= MAX_CACHE_LAYOUT &&
		request.check.size() < MAX_CACHE_CHECK &&
		(request.check_header == nullptr ||
		 strlen(request.check_header) <= MAX_CACHE_CHECK_HEADER) &&
		request.want_full_uri.size() <= MAX_CACHE_WFU &&
		request.probe_path_suffixes.size() <= MAX_PROBE_PATH_SUFFIXES &&
		request.file_not_found.size() <= MAX_FILE_NOT_FOUND &&
		request.directory_index.size() <= MAX_DIRECTORY_INDEX &&
		request.read_file.size() <= MAX_READ_FILE &&
		request.authorization == nullptr;
}

/* check whether the response is cacheable */
[[gnu::pure]]
static bool
tcache_response_evaluate(const TranslateResponse &response) noexcept
{
	return response.max_age != std::chrono::seconds::zero() &&
		response.www_authenticate == nullptr &&
		response.authentication_info == nullptr;
}

/**
 * Does this REGEX_TAIL input start with something which the
 * "LoadBase" implementations and uri_absolute() collapse away?  The
 * regex would then be matched against a different string than the one
 * the response is applied to.
 */
static constexpr bool
IsNonCanonicalTail(std::string_view tail) noexcept
{
	return tail.starts_with('/') ||
		tail == "."sv || tail.starts_with("./"sv) ||
		tail == ".."sv || tail.starts_with("../"sv);
}

/**
 * Returns the string that shall be used for (inverse) regex matching.
 */
static std::string_view
tcache_regex_input(AllocatorPtr alloc,
		   std::string_view uri, const char *host, const char *user,
		   const TranslateResponse &response,
		   bool inverse=false) noexcept
{
	if (response.regex_tail) {
		assert(response.base != nullptr);
		assert(response.regex != nullptr ||
		       response.inverse_regex != nullptr);

		uri = require_base_tail(uri, response.base);

		if (IsNonCanonicalTail(uri))
			/* the tail which the response is applied to
			   has these collapsed away, so matching them
			   here would check a different string */
			return {};
	}

	if (inverse ? response.inverse_regex_unescape : response.regex_unescape) {
		assert(response.base != nullptr);
		assert(response.regex != nullptr ||
		       response.inverse_regex != nullptr);

		const char *unescaped_uri = uri_unescape_dup(alloc, uri);
		if (unescaped_uri == nullptr)
			return {};

		uri = unescaped_uri;
	}

	if (response.regex_on_host_uri) {
		if (uri.starts_with('/'))
			uri.remove_prefix(1);
		uri = alloc.Concat(host, '/', uri);
	}

	if (response.regex_on_user_uri)
		uri = alloc.Concat(user != nullptr ? user : "", '@', uri);

	if (!response.regex_raw)
		/* the cached response is applied to the normalized URI
		   path (TranslateResponse::CacheLoad()), so the
		   (inverse) regex must be matched against that same
		   string */
		uri = NormalizeUriPath(alloc, uri);

	return uri;
}

/**
 * Expand EXPAND_PATH_INFO specifications in all #resource_address
 * instances.
 *
 * Throws std::runtime_error on error.
 */
static void
tcache_expand_response(AllocatorPtr alloc, TranslateResponse &response,
		       RegexPointer regex,
		       std::string_view uri, const char *host, const char *user)
{
	assert(regex.IsDefined());

	assert(response.regex != nullptr);
	assert(response.base != nullptr);

	const TempPoolLease tpool;
	const AllocatorPtr t_alloc{tpool};

	if (response.regex_on_host_uri && strchr(host, '/') != nullptr)
		throw HttpMessageResponse(HttpStatus::BAD_REQUEST,
					  "Malformed Host header");

	uri = tcache_regex_input(t_alloc, uri, host, user, response);
	if (uri.data() == nullptr || (!response.unsafe_base &&
				      !uri_path_verify_paranoid(uri)))
		throw HttpMessageResponse(HttpStatus::BAD_REQUEST,
					  "Malformed URI");

	const auto match_data = regex.Match(uri);
	if (!match_data)
		/* shouldn't happen, as this has already been matched */
		throw HttpMessageResponse(HttpStatus::BAD_REQUEST,
					  "Regex mismatch");

	response.Expand(alloc, match_data);
}

static StringWithHash
tcache_store_response(AllocatorPtr alloc, TranslateResponse &dest,
		      const TranslateResponse &src,
		      const TranslateRequest &request,
		      const StringWithHash fallback_key)
{
	dest.CacheStore(alloc, src, request.uri);
	return dest.base != nullptr
		/* generate a new cache key for the BASE */
		? tcache_uri_key(alloc, dest.base, request.host,
				 request.status,
				 request.layout, request.layout_item,
				 request.check, request.check_header,
				 request.want_full_uri,
				 request.probe_path_suffixes, request.probe_suffix,
				 request.directory_index,
				 request.file_not_found,
				 request.read_file,
				 request.script_suffix,
				 request.path_exists,
				 !request.want.empty())
		/* no BASE, cache key unmodified */
		: alloc.Dup(fallback_key);
}

static const char *
tcache_vary_copy(AllocatorPtr alloc, const char *p,
		 const TranslateResponse &response,
		 TranslationCommand command) noexcept
{
	return p != nullptr && response.VaryContains(command)
		? alloc.Dup(p)
		: nullptr;
}

template<typename T>
static std::span<const T>
tcache_vary_copy(AllocatorPtr alloc, std::span<const T> value,
		 const TranslateResponse &response,
		 TranslationCommand command) noexcept
{
	return value.data() != nullptr && response.VaryContains(command)
		? alloc.Dup(value)
		: std::span<const T>{};
}

/**
 * @param strict in strict mode, nullptr values are a mismatch
 */
static bool
tcache_string_match(const char *a, const char *b, bool strict) noexcept
{
	if (a == nullptr || b == nullptr)
		return !strict && a == b;

	return StringIsEqual(a, b);
}

/**
 * @param strict in strict mode, nullptr values are a mismatch
 */
[[gnu::pure]]
static bool
tcache_buffer_match(std::span<const std::byte> a, std::span<const std::byte> b,
		    bool strict) noexcept
{
	if (a.data() == nullptr || b.data() == nullptr)
		return !strict && a.data() == b.data();

	return a.size() == b.size() &&
		memcmp(a.data(), b.data(), a.size()) == 0;
}

/**
 * @param strict in strict mode, nullptr values are a mismatch
 */
static bool
tcache_uri_match(std::string_view a, const char *b, bool strict) noexcept
{
	if (b == nullptr)
		return !strict;

	/* skip everything until the first slash; these may be prefixes
	   added by tcache_uri_key() */
	if (auto i = a.find('/'); i == a.npos)
		return false;
	else
		a = a.substr(i);

	return a == b;
}

/**
 * @param strict in strict mode, unknown commands and nullptr values are
 * a mismatch
 */
bool
TranslateCacheItem::VaryMatch(const TranslateRequest &other_request,
			      TranslationCommand command,
			      bool strict) const noexcept
{
	switch (command) {
	case TranslationCommand::URI:
		return tcache_uri_match(GetKey().value,
					other_request.uri, strict);

	case TranslationCommand::PARAM:
		return tcache_string_match(request.param,
					   other_request.param, strict);

	case TranslationCommand::SESSION:
		return tcache_buffer_match(request.session,
					   other_request.session, strict);

	case TranslationCommand::REALM_SESSION:
		return tcache_buffer_match(request.realm_session,
					   other_request.realm_session,
					   strict);

	case TranslationCommand::LISTENER_TAG:
		return tcache_string_match(request.listener_tag,
					   other_request.listener_tag, strict);

	case TranslationCommand::REMOTE_HOST:
		return tcache_string_match(request.remote_host,
					   other_request.remote_host, strict);

	case TranslationCommand::HOST:
		return tcache_string_match(request.host, other_request.host, strict);

	case TranslationCommand::LANGUAGE:
		return tcache_string_match(request.accept_language,
					   other_request.accept_language, strict);

	case TranslationCommand::USER_AGENT:
		return tcache_string_match(request.user_agent,
					   other_request.user_agent, strict);

	case TranslationCommand::QUERY_STRING:
		return tcache_string_match(request.query_string,
					   other_request.query_string, strict);

	case TranslationCommand::INTERNAL_REDIRECT:
		return tcache_buffer_match(request.internal_redirect,
					   other_request.internal_redirect, strict);

	case TranslationCommand::ENOTDIR_:
		return tcache_buffer_match(request.enotdir,
					   other_request.enotdir, strict);

	case TranslationCommand::USER:
		return tcache_string_match(request.user,
					   other_request.user, strict);

	default:
		return !strict;
	}
}

struct TranslateCacheMatchContext {
	const TranslateRequest &request;
	const bool find_base;

	bool Match(const CacheItem &_item) noexcept;
};

inline bool
TranslateCacheMatchContext::Match(const CacheItem &_item) noexcept
{
	const auto &item = static_cast<const TranslateCacheItem &>(_item);

	if (find_base && item.response.base == nullptr)
		/* this is a "base" lookup, but this response does not contain
		   a "BASE" packet */
		return false;

	const TempPoolLease tpool;

	if (item.response.base != nullptr && item.inverse_regex.IsDefined()) {
		auto input = tcache_regex_input(AllocatorPtr{tpool},
						request.uri, request.host,
						request.user, item.response, true);
		if (input.data() == nullptr || item.inverse_regex.Match(input))
			/* the URI matches the inverse regular expression */
			return false;
	}

	if (item.response.base != nullptr && item.regex.IsDefined()) {
		auto input = tcache_regex_input(AllocatorPtr{tpool},
						request.uri, request.host,
						request.user, item.response);
		if (input.data() == nullptr || !item.regex.Match(input))
			return false;
	}

	return item.VaryMatch(request, false);
}

TranslateCacheItem *
TranslationCache::Get(const TranslateRequest &request,
		      StringWithHash key, bool find_base) noexcept
{
	TranslateCacheMatchContext match_ctx{request, find_base};

	return (TranslateCacheItem *)
		cache.GetMatch(key, BIND_METHOD(match_ctx, &TranslateCacheMatchContext::Match));
}

TranslateCacheItem *
TranslationCache::Lookup(const TranslateRequest &request, StringWithHash key) noexcept
{
	TranslateCacheItem *item = Get(request, key, false);
	if (item != nullptr || request.uri == nullptr)
		return item;

	/* no match - look for matching BASE responses */

	const std::string_view new_key = key.value;
	assert(!new_key.empty());

	auto slash = new_key.rfind('/', std::min(new_key.size(),
						 MAX_BASE_LOOKUP) - 1);

	if (slash == new_key.size() - 1) {
		/* if the URI already ends with a slash, don't repeat the
		   original lookup - cut off this slash, and try again */

		slash = new_key.rfind('/', slash - 1);
	}

	while (slash != new_key.npos) {
		/* truncate string after slash */
		key = StringWithHash{new_key.substr(0, slash + 1)};

		item = Get(request, key, true);
		if (item != nullptr)
			return item;

		if (slash == 0)
			break;

		slash = new_key.rfind('/', slash - 1);
	}

	return nullptr;
}

struct TranslationCacheInvalidate {
	const TranslateRequest *request;

	std::span<const TranslationCommand> vary;

	const char *site, *tag;

	bool Match(const CacheItem &_item) noexcept {
		const auto &item = static_cast<const TranslateCacheItem &>(_item);

		return item.InvalidateMatch(vary, tag, *request, site);
	}
};

inline std::size_t
TranslationCache::InvalidateHost(const TranslateRequest &request,
				 std::span<const TranslationCommand> vary,
				 const char *tag) noexcept
{
	const std::string_view host = request.host != nullptr
		? std::string_view{request.host}
		: std::string_view{};

	return per_host.remove_and_dispose_key_if(host, [&request, vary, tag](const TranslateCacheItem &item){
		return item.InvalidateMatch(vary, tag, request);
	}, TranslateCacheItemRemoveDisposer{cache});
}

inline std::size_t
TranslationCache::InvalidateSite(const TranslateRequest &request,
				 std::span<const TranslationCommand> vary,
				 std::string_view site, const char *tag) noexcept
{
	return per_site.remove_and_dispose_key_if(site, [&request, vary, tag](const TranslateCacheItem &item){
		return item.InvalidateMatch(vary, tag, request);
	}, TranslateCacheItemRemoveDisposer{cache});
}

inline std::size_t
TranslationCache::InvalidateTag(const TranslateRequest &request,
				std::span<const TranslationCommand> vary,
				std::string_view tag) noexcept
{
	/* an item may have several #TranslateCacheItemTag instances,
	   and the disposer destroys all of them - including ones
	   which are still in this bucket; use
	   safe_remove_and_dispose_key_if() because it finishes
	   walking the bucket before invoking the first disposer */

	return per_tag.safe_remove_and_dispose_key_if(tag, [&request, vary](const TranslateCacheItemTag &i){
		return i.parent.InvalidateMatch(vary, nullptr, request);
	}, TranslateCacheItemRemoveDisposer{cache});
}

void
TranslationCache::Invalidate(const TranslateRequest &request,
			     std::span<const TranslationCommand> vary,
			     const char *site, const char *tag) noexcept
{
	[[maybe_unused]]
	std::size_t removed;

	if (site != nullptr)
		removed = InvalidateSite(request, vary, site, tag);
	else if (std::find(vary.begin(), vary.end(), TranslationCommand::HOST) != vary.end())
		removed = InvalidateHost(request, vary, tag);
	else if (tag != nullptr)
		removed = InvalidateTag(request, vary, tag);
	else {
		TranslationCacheInvalidate data{&request, vary, site, tag};
		removed = cache.RemoveAllMatch(BIND_METHOD(data, &TranslationCacheInvalidate::Match));
	}

	LogConcat(4, "TranslationCache", "invalidated ", removed, " cache items");
}

/**
 * Overload for RoundUpToPowerOfTwo() (from
 * `util/RoundPowerOfTwo.hxx`) which takes/returns an Event::Duration.
 */
static constexpr Event::Duration
RoundUpToPowerOfTwo(Event::Duration value) noexcept
{
	using rep = Event::Duration::rep;
	using unsigned_rep = std::make_unsigned_t<rep>;

	const auto scalar = std::bit_ceil(static_cast<unsigned_rep>(value.count()));
	return Event::Duration{static_cast<rep>(scalar)};
}

/**
 * Calculate an EXPIRE_TCACHE_TAG delay for the specified SITE string.
 * All translation cache items and child processes for this site shall
 * expire at the same time, but each site should get a different
 * expiry.
 */
static constexpr Event::Duration
CalculateExpireDelayForSite(const char *site) noexcept
{
	if (site == nullptr)
		return {};

	/**
	 * An approximation for the maximum delay, the range over
	 * which all sites are going to be distributed.
	 */
	static constexpr Event::Duration APPROXIMATE_MAX_DELAY = std::chrono::minutes{5};

	/**
	 * This is the real maximum delay, calculated as the next
	 * power of two, which can then be used to derive a bit mask
	 * to be applied to the site hash with bit-wise "and".
	 */
	static constexpr Event::Duration MAX_DELAY = RoundUpToPowerOfTwo(APPROXIMATE_MAX_DELAY);
	static constexpr std::size_t MASK = MAX_DELAY.count() - 1;

	const std::size_t hash = djb_hash_string(site);
	return Event::Duration(hash & MASK);
}

void
TranslationCache::ExpireTag(std::string_view tag, ExpireCallback callback) noexcept
{
	const auto now = cache.SteadyNow();
	per_tag.for_each_key(tag, [callback, now](TranslateCacheItemTag &item_tag){
		auto &item = item_tag.parent;
		const auto delay = CalculateExpireDelayForSite(item.response.site);
		const auto expires = item.ExpireEarlier(now + delay);
		callback(item.response, expires);
	});
}

inline const TranslateCacheItem *
TranslationCache::Store(const StringWithHash &_key, const TranslateRequest &request, bool find_base,
			const TranslateResponse &response)
{
	auto max_age = response.max_age;
	constexpr std::chrono::seconds max_max_age = std::chrono::hours(24);
	if (max_age < std::chrono::seconds::zero() || max_age > max_max_age)
		/* limit to one day */
		max_age = max_max_age;

	auto new_pool = pool_new_slice(*pool, "tcache_item", slice_pool);
	const AllocatorPtr alloc{new_pool};

	TranslateResponse new_response;

	const StringWithHash key =
		tcache_store_response(alloc, new_response, response,
				      request, _key);

	auto item = NewFromPool<TranslateCacheItem>(std::move(new_pool),
						    key, std::move(new_response),
						    cache.SteadyNow(),
						    max_age);


	item->request.param =
		tcache_vary_copy(alloc, request.param,
				 response, TranslationCommand::PARAM);

	item->request.session =
		tcache_vary_copy(alloc, request.session,
				 response, TranslationCommand::SESSION);

	item->request.realm_session =
		tcache_vary_copy(alloc, request.realm_session,
				 response, TranslationCommand::REALM_SESSION);

	item->request.listener_tag =
		tcache_vary_copy(alloc, request.listener_tag,
				 response, TranslationCommand::LISTENER_TAG);

	tcache_vary_copy(alloc, request.remote_host,
			 response, TranslationCommand::REMOTE_HOST);
	item->request.remote_host =
		tcache_vary_copy(alloc, request.remote_host,
				 response, TranslationCommand::REMOTE_HOST);
	item->request.host = tcache_vary_copy(alloc, request.host,
					      response, TranslationCommand::HOST);
	item->request.accept_language =
		tcache_vary_copy(alloc, request.accept_language,
				 response, TranslationCommand::LANGUAGE);
	item->request.user_agent =
		tcache_vary_copy(alloc, request.user_agent,
				 response, TranslationCommand::USER_AGENT);
	item->request.query_string =
		tcache_vary_copy(alloc, request.query_string,
				 response, TranslationCommand::QUERY_STRING);
	item->request.internal_redirect =
		tcache_vary_copy(alloc, request.internal_redirect,
				 response, TranslationCommand::INTERNAL_REDIRECT);
	item->request.enotdir =
		tcache_vary_copy(alloc, request.enotdir,
				 response, TranslationCommand::ENOTDIR_);
	item->request.user =
		tcache_vary_copy(alloc, request.user,
				 response, TranslationCommand::USER);

	assert(!item->response.easy_base ||
	       item->response.address.IsValidBase());

	LogConcat(4, "TranslationCache", "store ", key.value);

	if (response.regex != nullptr) {
		try {
			item->regex = response.CompileRegex(pcre_cache);
		} catch (...) {
			item->Destroy();
			throw;
		}
	} else {
		assert(!response.IsExpandable());
	}

	if (response.inverse_regex != nullptr) {
		try {
			item->inverse_regex = response.CompileInverseRegex(pcre_cache);
		} catch (...) {
			item->Destroy();
			throw;
		}
	}

	item->stats = pool_stats(item->GetPool());

	if (response.VaryContains(TranslationCommand::HOST))
		per_host.insert(*item);

	if (response.site != nullptr)
		per_site.insert(*item);

	for (const char *i : response.cache_tags)
		per_tag.insert(item->AddTag(i));

	++stats.stores;
	TranslateCacheMatchContext match_ctx{request, find_base};
	cache.PutMatch(*item, BIND_METHOD(match_ctx, &TranslateCacheMatchContext::Match));
	return item;
}

static constexpr std::string_view
UriWithoutQueryString(std::string_view uri) noexcept
{
	return Split(uri, '?').first;
}

/*
 * translate callback
 *
 */

void
TranslateCacheRequest::OnTranslateResponse(UniquePoolPtr<TranslateResponse> _response) noexcept
try {
	cache.active = true;

	auto &response = *_response;

	if (!response.invalidate.empty())
		cache.Invalidate(request,
				 response.invalidate,
				 nullptr, nullptr);

	if (!cacheable) {
		LogConcat(4, "TranslationCache", "ignore ", key.value);
	} else if (tcache_response_evaluate(response)) {
		cache.Store(key, request, find_base, response);
	} else {
		LogConcat(4, "TranslationCache", "nocache ", key.value);
	}

	if (request.uri != nullptr && response.IsExpandable()) {
		const std::string_view uri = UriWithoutQueryString(request.uri);
		tcache_expand_response(alloc, response,
				       response.CompileRegex(cache.pcre_cache),
				       uri, request.host,
				       request.user);
	} else if (response.easy_base) {
		/* create a writable copy and apply the BASE */
		const std::string_view uri = UriWithoutQueryString(request.uri);
		response.CacheLoad(alloc, response, uri);
	} else if (response.base != nullptr) {
		const std::string_view uri = request.uri;
		std::string_view tail = require_base_tail(uri, response.base);
		tail = UriWithoutQueryString(tail);
		if (!response.unsafe_base && !uri_path_verify_paranoid(tail))
			throw HttpMessageResponse(HttpStatus::BAD_REQUEST,
						  "Malformed URI");
	}

	handler->OnTranslateResponse(std::move(_response));
} catch (...) {
	_response.reset();

	handler->OnTranslateError(std::current_exception());
}

void
TranslateCacheRequest::OnTranslateError(std::exception_ptr ep) noexcept
{
	LogConcat(4, "TranslationCache", "error ", key.value);

	handler->OnTranslateError(ep);
}

static void
tcache_hit(AllocatorPtr alloc,
	   const char *uri, const char *host, const char *user,
	   StringWithHash key,
	   const TranslateCacheItem &item,
	   TranslateHandler &handler) noexcept
{
	auto response = UniquePoolPtr<TranslateResponse>::Make(alloc.GetPool());

	LogConcat(4, "TranslationCache", "hit ", key.value);

	try {
		response->CacheLoad(alloc, item.response,
				    uri ? std::string_view{uri} : std::string_view{});
	} catch (...) {
		handler.OnTranslateError(std::current_exception());
		return;
	}

	if (uri != nullptr && response->IsExpandable()) {
		try {
			tcache_expand_response(alloc, *response, item.regex,
					       uri, host, user);
		} catch (...) {
			handler.OnTranslateError(std::current_exception());
			return;
		}
	}

	handler.OnTranslateResponse(std::move(response));
}

inline void
TranslationCache::Miss(AllocatorPtr alloc,
		       const TranslateRequest &request, StringWithHash key,
		       bool cacheable,
		       const StopwatchPtr &parent_stopwatch,
		       TranslateHandler &handler,
		       CancellablePointer &cancel_ptr) noexcept
{
	auto tcr = alloc.New<TranslateCacheRequest>(alloc, *this,
						    request, key,
						    cacheable,
						    handler);

	if (cacheable)
		LogConcat(4, "TranslationCache", "miss ", key.value);

	next.SendRequest(alloc, request, parent_stopwatch,
			 *tcr, cancel_ptr);
}

[[gnu::pure]]
static bool
tcache_validate_mtime(const TranslateResponse &response,
		      StringWithHash key) noexcept
{
	if (response.validate_mtime.path == nullptr)
		return true;

	LogConcat(6, "TranslationCache", "[", key.value,
		  "] validate_mtime ", response.validate_mtime.mtime,
		  " ", response.validate_mtime.path);

	struct statx stx;
	if (statx(-1, response.validate_mtime.path,
		  AT_SYMLINK_NOFOLLOW|AT_STATX_DONT_SYNC,
		  STATX_TYPE|STATX_MTIME,
		  &stx) < 0) {
		if (errno == ENOENT && response.validate_mtime.mtime == 0) {
			/* the special value 0 matches when the file does not
			   exist */
			LogConcat(6, "TranslationCache", "[", key.value,
				  "] validate_mtime enoent ",
				  response.validate_mtime.path);
			return true;
		}

		LogConcat(3, "TranslationCache", "[", key.value,
			  "] failed to stat '", response.validate_mtime.path,
			  "': ", strerror(errno));
		return false;
	}

	if (!S_ISREG(stx.stx_mode)) {
		LogConcat(3, "TranslationCache", "[", key.value,
			  "] not a regular file: ", response.validate_mtime.path);
		return false;
	}

	if ((uint_least64_t)stx.stx_mtime.tv_sec == response.validate_mtime.mtime) {
		LogConcat(6, "TranslationCache", "[", key.value,
			  "] validate_mtime unmodified ",
			  response.validate_mtime.path);
		return true;
	} else {
		LogConcat(5, "TranslationCache", "[", key.value,
			  "] validate_mtime modified ",
			  response.validate_mtime.path);
		return false;
	}
}


/*
 * cache class
 *
 */

bool
TranslateCacheItem::Validate() const noexcept
{
	return tcache_validate_mtime(response, GetKey());
}

void
TranslateCacheItem::Destroy() noexcept
{
	pool_trash(pool);
	this->~TranslateCacheItem();
}

/*
 * constructor
 *
 */

TranslationCache::TranslationCache(struct pool &_pool, EventLoop &event_loop,
				   Pcre::Cache &_pcre_cache,
				   TranslationService &_next,
				   unsigned max_size,
				   bool handshake_cacheable)
	:pool(pool_new_dummy(&_pool, "translate_cache")),
	 slice_pool(4096, 32768, "translate_cache"),
	 pcre_cache(_pcre_cache),
	 cache(event_loop, max_size, this),
	 next(_next), active(handshake_cacheable)
{
	assert(max_size > 0);
}

TranslationCache::~TranslationCache() noexcept = default;

void
TranslationCache::ForkCow(bool inherit) noexcept
{
	slice_pool.ForkCow(inherit);
}

void
TranslationCache::Populate() noexcept
{
	slice_pool.Populate();
}

void
TranslationCache::Flush() noexcept
{
	cache.Flush();
	slice_pool.Compress();
}


/*
 * methods
 *
 */

void
TranslationCache::SendRequest(AllocatorPtr alloc,
			      const TranslateRequest &request,
			      const StopwatchPtr &parent_stopwatch,
			      TranslateHandler &handler,
			      CancellablePointer &cancel_ptr) noexcept
{
	const bool cacheable = active && tcache_request_evaluate(request);

	const auto key = cacheable
		? tcache_request_key(alloc, request)
		: StringWithHash{nullptr};
	TranslateCacheItem *item = cacheable
		? Lookup(request, key)
		: nullptr;
	if (item != nullptr) {
		++stats.hits;
		tcache_hit(alloc, request.uri, request.host, request.user, key,
			   *item, handler);
	} else {
		++stats.misses;
		Miss(alloc, request, key, cacheable,
		     parent_stopwatch,
		     handler, cancel_ptr);
	}
}

void
TranslationCache::OnCacheItemAdded(const CacheItem &_item) noexcept
{
	const auto &item = (const TranslateCacheItem &)_item;
	stats.allocator += item.stats;
}

void
TranslationCache::OnCacheItemRemoved(const CacheItem &_item) noexcept
{
	const auto &item = (const TranslateCacheItem &)_item;
	stats.allocator -= item.stats;
}
