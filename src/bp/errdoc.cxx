// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "Request.hxx"
#include "CoLoadResource.hxx"
#include "PendingResponse.hxx"
#include "Instance.hxx"
#include "http/Headers.hxx"
#include "http/IncomingRequest.hxx"
#include "http/Method.hxx"
#include "translation/CoTranslate.hxx"
#include "co/Task.hxx"
#include "io/Logger.hxx"

static auto
MakeErrdocTranslateRequest(TranslateRequest r,
			   std::span<const std::byte> error_document,
			   HttpStatus status) noexcept
{
	r.error_document = error_document;
	r.status = status;

	/* this lookup is about the error document, not about the file
	   which was matched by GetScriptSuffix() */
	r.script_suffix = nullptr;

	return r;
}

Co::Task<PendingResponse>
Request::DispatchErrdocResponse(std::span<const std::byte> error_document)
{
	assert(error_document.data() != nullptr);
	assert(co_response);

	const auto tp = co_await
		CoTranslate(GetTranslationService(), pool,
			    MakeErrdocTranslateRequest(translate.request,
						       error_document,
						       co_response->status),
			    stopwatch);
	const auto &t = *tp;

	if ((t.status != HttpStatus{} &&
	     !http_status_is_success(t.status)) ||
	    !t.address.IsDefined())
		/* translation server did not specify an error
		   document: submit the original response as-is */
		co_return std::move(*co_response);

	const auto response = co_await
		CoLoadResource(*instance.cached_resource_loader, pool,
			       stopwatch, {},
			       HttpMethod::GET,
			       t.address,
			       {}, nullptr);

	if (!http_status_is_success(response->status))
		/* the error document failed: submit the original
		   as-is */
		co_return std::move(*co_response);

	/* the transformations and the CHAIN were selected for the
	   original resource, not for the error document */
	CancelChainAndTransformations();

	/* submit the error document which we just received, but keep
	   the status of the failed request */
	co_return PendingResponse(co_response->status,
				  ForwardResponseHeaders(co_response->status,
							 std::move(response->headers).ToMap(pool),
							 nullptr, nullptr,
							 t.response_header_forward),
				  std::move(response->body));
}

void
Request::OnErrdocCompletion(std::exception_ptr &&e) noexcept
{
	assert(co_response);

	/* the coroutine has released itself; Request::Cancel()
	   relies on this */
	assert(!co_handler);

	if (e)
		logger(2, "error on error document: ", std::move(e));

	DispatchResponse(std::move(*co_response));
}
