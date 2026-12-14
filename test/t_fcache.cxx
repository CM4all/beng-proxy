// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "http/rl/BlockingResourceLoader.hxx"
#include "http/rl/MirrorResourceLoader.hxx"
#include "http/cache/FilterCache.hxx"
#include "http/Address.hxx"
#include "strmap.hxx"
#include "http/ResponseHandler.hxx"
#include "ResourceAddress.hxx"
#include "istream/UnusedPtr.hxx"
#include "istream/istream_string.hxx"
#include "pool/pool.hxx"
#include "pool/Ptr.hxx"
#include "pool/RootPool.hxx"
#include "event/Loop.hxx"
#include "util/PrintException.hxx"
#include "util/Cancellable.hxx"
#include "stats/CacheStats.hxx"
#include "stopwatch.hxx"

#include <stdlib.h>

static void
TestCancelBlocking()
{
	struct Context final : HttpResponseHandler {
		EventLoop event_loop;
		RootPool root_pool;

		BlockingResourceLoader resource_loader;
		FilterCache *fcache = filter_cache_new(root_pool, 65536,
						       event_loop, resource_loader);

		~Context() noexcept {
			filter_cache_close(fcache);
		}

		/* virtual methods from class HttpResponseHandler */
		void OnHttpResponse(HttpStatus, StringMap &&,
				    UnusedIstreamPtr) noexcept override {
			abort();
		}

		void OnHttpError(std::exception_ptr) noexcept override {
			abort();
		}
	};

	Context context;
	CancellablePointer cancel_ptr;

	auto request_pool = pool_new_linear(context.root_pool, "Request", 8192);
	filter_cache_request(*context.fcache, request_pool, nullptr,
			     nullptr, nullptr,
			     StringWithHash{"foo"}, HttpStatus::OK, {},
			     istream_string_new(*request_pool, "bar"),
			     context, cancel_ptr);

	cancel_ptr.Cancel();
}

static void
TestNoBody()
{
	struct Context final : HttpResponseHandler {
		EventLoop event_loop;
		RootPool root_pool;

		MirrorResourceLoader resource_loader;
		FilterCache *fcache = filter_cache_new(root_pool, 65536,
						       event_loop, resource_loader);

		~Context() noexcept {
			filter_cache_close(fcache);
		}

		/* virtual methods from class HttpResponseHandler */
		void OnHttpResponse(HttpStatus, StringMap &&,
				    UnusedIstreamPtr) noexcept override {
		}

		void OnHttpError(std::exception_ptr) noexcept override {
			abort();
		}
	};

	Context context;
	CancellablePointer cancel_ptr;

	auto request_pool = pool_new_linear(context.root_pool, "Request", 8192);
	filter_cache_request(*context.fcache, *request_pool, nullptr,
			     nullptr, nullptr,
			     StringWithHash{"foo"}, HttpStatus::OK, {},
			     nullptr,
			     context, cancel_ptr);
}

/**
 * A filter which always responds "204 No Content".
 */
class NoContentResourceLoader final : public ResourceLoader {
public:
	/* virtual methods from class ResourceLoader */
	void SendRequest(struct pool &,
			 const StopwatchPtr &,
			 const ResourceRequestParams &,
			 HttpMethod,
			 const ResourceAddress &,
			 StringMap &&,
			 UnusedIstreamPtr body,
			 HttpResponseHandler &handler,
			 CancellablePointer &) noexcept override {
		body.Clear();
		handler.InvokeResponse(HttpStatus::NO_CONTENT, {}, nullptr);
	}
};

static void
TestNoContent()
{
	struct Context final : HttpResponseHandler {
		EventLoop event_loop;
		RootPool root_pool;

		NoContentResourceLoader resource_loader;
		FilterCache *fcache = filter_cache_new(root_pool, 65536,
						       event_loop, resource_loader);

		HttpStatus status{};

		~Context() noexcept {
			filter_cache_close(fcache);
		}

		/* virtual methods from class HttpResponseHandler */
		void OnHttpResponse(HttpStatus _status, StringMap &&,
				    UnusedIstreamPtr body) noexcept override {
			status = _status;
			if (body)
				abort();
		}

		void OnHttpError(std::exception_ptr) noexcept override {
			abort();
		}
	};

	Context context;
	HttpAddress http_address{false, "localhost:8080", "/filter"};
	const ResourceAddress address{http_address};

	for (unsigned i = 0; i < 2; ++i) {
		CancellablePointer cancel_ptr;
		auto request_pool = pool_new_linear(context.root_pool, "Request", 8192);
		filter_cache_request(*context.fcache, *request_pool, nullptr,
				     nullptr, address,
				     StringWithHash{"foo"}, HttpStatus::OK, {},
				     istream_string_new(*request_pool, "bar"),
				     context, cancel_ptr);
		if (context.status != HttpStatus::NO_CONTENT)
			abort();
		context.status = {};
	}

	const auto stats = filter_cache_get_stats(*context.fcache);
	if (stats.hits != 1)
		abort();
}

int
main(int, char **)
try {
		TestCancelBlocking();
		TestNoBody();
		TestNoContent();
		return EXIT_SUCCESS;
} catch (const std::exception &e) {
		PrintException(e);
		return EXIT_FAILURE;
}
