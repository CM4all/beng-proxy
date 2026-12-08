// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "Client.hxx"
#include "Body.hxx"
#include "CommonHeaders.hxx"
#include "Upgrade.hxx"
#include "ResponseHandler.hxx"
#include "HeaderParser.hxx"
#include "HeaderWriter.hxx"
#include "http/BodyLimits.hxx"
#include "http/HeaderLimits.hxx"
#include "http/List.hxx"
#include "http/Method.hxx"
#include "istream/Bucket.hxx"
#include "istream/Sink.hxx"
#include "istream/UnusedPtr.hxx"
#include "istream/ConcatIstream.hxx"
#include "istream/OptionalIstream.hxx"
#include "istream/ChunkedIstream.hxx"
#include "istream/DechunkIstream.hxx"
#include "istream/istream_string.hxx"
#include "istream/istream_null.hxx"
#include "memory/GrowingBuffer.hxx"
#include "memory/istream_gb.hxx"
#include "uri/Verify.hxx"
#include "stopwatch.hxx"
#include "strmap.hxx"
#include "fs/Lease.hxx"
#include "AllocatorPtr.hxx"
#include "lib/fmt/RuntimeError.hxx"
#include "lib/fmt/ToBuffer.hxx"
#include "event/DeferEvent.hxx"
#include "system/Error.hxx"
#include "net/SocketProtocolError.hxx"
#include "io/Logger.hxx"
#include "io/SpliceSupport.hxx"
#include "util/Cancellable.hxx"
#include "util/Cast.hxx"
#include "util/CharUtil.hxx"
#include "util/DestructObserver.hxx"
#include "util/NumberParser.hxx"
#include "util/SpanCast.hxx"
#include "util/StringCompare.hxx"
#include "util/StringSplit.hxx"
#include "util/StringStrip.hxx"
#include "util/Exception.hxx"

#include <utility> // for std::unreachable()

#include <assert.h>
#include <sys/uio.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>

using std::string_view_literals::operator""sv;

bool
IsHttpClientServerFailure(std::exception_ptr ep) noexcept
{
	const auto *e = FindNested<HttpClientError>(ep);
	return e != nullptr &&
		e->GetCode() != HttpClientErrorCode::UNSPECIFIED;
}

bool
IsHttpClientRetryFailure(std::exception_ptr ep) noexcept
{
	if (FindNested<SocketClosedPrematurelyError>(ep))
		return true;
	else if (const auto *e = FindNested<HttpClientError>(ep)) {
		switch (e->GetCode()) {
		case HttpClientErrorCode::UNSPECIFIED:
			return false;

		case HttpClientErrorCode::REFUSED:
		case HttpClientErrorCode::IO:
		case HttpClientErrorCode::GARBAGE:
			return true;
		}

		return false;
	} else
		return false;
}

/**
 * With a request body of this size or larger, we send "Expect:
 * 100-continue".
 */
static constexpr off_t EXPECT_100_THRESHOLD = 8192;

static constexpr auto http_client_timeout = std::chrono::minutes{2};

class HttpClient final : BufferedSocketHandler, IstreamSink, Cancellable, DestructAnchor, PoolLeakDetector {
	enum class BucketResult {
		/**
		 * No bucket data is available.  Fall back to
		 * Istream::Read().
		 */
		FALLBACK,

		/**
		 * No data is available right now.  Wait for the
		 * IstreamHandler::OnIstreamReady() call.
		 */
		LATER,

		/**
		 * Some data has been transferred, more data will be
		 * available later.
		 */
		MORE,

		/**
		 * More data is available.  Repeat the call now.
		 */
		AGAIN,

		/**
		 * Writing to our socket blocks.
		 */
		BLOCKING,

		/**
		 * The #Istream is now empty.
		 */
		DEPLETED,

		/**
		 * This object has been destroyed inside the function.
		 */
		DESTROYED,
	};

	struct ResponseBodyReader final : HttpBodyReader {
		template<typename P>
		explicit ResponseBodyReader(P &&_pool) noexcept
			:HttpBodyReader(std::forward<P>(_pool)) {}

		HttpClient &GetClient() noexcept {
			return ContainerCast(*this, &HttpClient::response_body_reader);
		}

		/* virtual methods from class Istream */

		void _SetDirect(FdTypeMask mask) noexcept override {
			GetClient().SetDirect(mask);
		}

		IstreamLength _GetLength() noexcept override {
			return GetClient().GetLength();
		}

		void _Read() noexcept override {
			GetClient().Read();
		}

		void _FillBucketList(IstreamBucketList &list) override {
			GetClient().FillBucketList(list);
		}

		ConsumeBucketResult _ConsumeBucketList(std::size_t nbytes) noexcept override {
			return GetClient().ConsumeBucketList(nbytes);
		}

		void _ConsumeDirect(std::size_t nbytes) noexcept override {
			HttpBodyReader::_ConsumeDirect(nbytes);

			if (IsEOF())
				GetClient().SocketDone();
		}

		void _Close() noexcept override {
			GetClient().Close();
		}

	protected:
		/* virtual methods from class DechunkHandler */
		void OnDechunkEndSeen() noexcept final {
			HttpBodyReader::OnDechunkEndSeen();

			/* the socket is not needed anymore, but we
			   can't release it right now because it would
			   invalidate the buffer pointers
			   DechunkIstream is currently working with,
			   therefore defer the SocketDone() call */
			GetClient().defer_socket_done.Schedule();
		}

		DechunkInputAction OnDechunkEnd() noexcept final {
			GetClient().SocketDone();
			GetClient().stopwatch.RecordEvent("end");
			return DechunkInputAction::CLOSE;
		}
	};

	struct pool &pool;
	struct pool &caller_pool;

	const char *const peer_name;

	[[no_unique_address]]
	const StopwatchPtr stopwatch;

	EventLoop &event_loop;

	DeferEvent defer_socket_done{event_loop, BIND_THIS_METHOD(SocketDone)};

	/* I/O */
	FilteredSocketLease socket;

	/* request */
	struct Request {
		/**
		 * This #OptionalIstream blocks sending the request body until
		 * the server has confirmed "100 Continue".
		 */
		SharedPoolPtr<OptionalIstreamControl> pending_body;

		/**
		 * Did this request ask for a protocol upgrade?  Only
		 * then may the server answer with "101".
		 */
		bool upgrade;

		/**
		 * This flag is set when the request istream has submitted
		 * data.  It is used to check whether the request istream is
		 * unavailable, to unschedule the socket write event.
		 */
		bool got_data;

		HttpResponseHandler &handler;

		explicit Request(HttpResponseHandler &_handler) noexcept
			:handler(_handler) {}
	} request;

	/* response */
	struct Response {
		enum class State : uint8_t {
			STATUS,
			HEADERS,
			BODY,
			END,
		} state;

		/**
		 * This flag is true in HEAD requests.  HEAD responses may
		 * contain a Content-Length header, but no response body will
		 * follow (RFC 2616 4.3).
		 */
		bool no_body;

		/**
		 * This flag is true if we are currently calling the HTTP
		 * response handler.  During this period,
		 * http_client_response_stream_read() does nothing, to prevent
		 * recursion.
		 */
		bool in_handler;

		/**
		 * Are we currently inside _Read()?  We need to keep
		 * track of that to avoid invoking
		 * handler.OnIstreamReady() if the handler is
		 * currently invoking _Read().
		 */
		bool in_read;

		HttpStatus status;
		StringMap headers;

		std::size_t total_header_size = 0;

		/**
		 * The response body pending to be submitted to the
		 * #HttpResponseHandler.
		 */
		UnusedIstreamPtr body;
	} response;

	ResponseBodyReader response_body_reader;

	/* connection settings */
	bool keep_alive = true;

public:
	HttpClient(struct pool &_pool, struct pool &_caller_pool,
		   StopwatchPtr &&_stopwatch,
		   FilteredSocket &_socket, Lease &lease,
		   const char *_peer_name,
		   HttpMethod method, const char *uri,
		   const StringMap &headers,
		   GrowingBuffer &&more_headers,
		   UnusedIstreamPtr body, bool expect_100,
		   HttpResponseHandler &handler,
		   CancellablePointer &cancel_ptr) noexcept;

	~HttpClient() noexcept {
		if (!socket.IsReleased())
			ReleaseSocket(false, PutAction::DESTROY);
	}

private:
	struct pool &GetPool() const noexcept {
		return pool;
	}

	/**
	 * @return false if the #HttpClient has released the socket
	 */
	[[gnu::pure]]
	bool IsConnected() const noexcept {
		return socket.IsConnected();
	}

	void DeferWrite() noexcept {
		assert(IsConnected());

		socket.DeferWrite();
	}

	void ScheduleWrite() noexcept {
		assert(IsConnected());

		socket.ScheduleWrite();
	}

	/**
	 * Release the socket held by this object.
	 */
	void ReleaseSocket(bool preserve, PutAction action) noexcept {
		assert(!socket.IsReleased());

		if (HasInput()) {
			/* the request body is still being
			   transferred */
			CloseInput();

			/* closing a partially transferred request
			   body means the HTTP connection is dirty, so
			   we need to disable keep-alive */
			action = PutAction::DESTROY;
		}

		socket.Release(preserve, action);
	}

	void SocketDone() noexcept {
		assert(response.state == Response::State::END ||
		       response_body_reader.IsSocketDone(socket));

		defer_socket_done.Cancel();

		if (!IsConnected())
			return;

		if (response.state == Response::State::END
		    ? !socket.IsEmpty()
		    : response_body_reader.HasExcessData(socket)) {
			/* the server has sent more than this
			   response, so the connection is out of sync
			   and must not be reused */
			LogConcat(2, peer_name, "excess data after HTTP response");
			keep_alive = false;
		}

		/* we don't need the socket anymore, we've got
		   everything we need in the input buffer */
		ReleaseSocket(true, keep_alive ? PutAction::REUSE : PutAction::DESTROY);
	}

	void Destroy() noexcept {
		/* this pool reference ensures that our destructor can finish
		   execution even if HttpBodyReader's reference is released in
		   its destructor (which is called from within our
		   destructor) */
		const ScopePoolRef ref(pool);

		DeleteFromPool(pool, this);
	}

	void DestroyInvokeError(std::exception_ptr ep) noexcept {
		auto &_handler = request.handler;
		Destroy();
		_handler.InvokeError(std::move(ep));
	}

	std::exception_ptr PrefixError(std::exception_ptr ep) const noexcept {
		return NestException(ep,
				     FmtRuntimeError("error on HTTP connection to {:?}"sv,
						     peer_name));
	}

	void AbortResponseHeaders(std::exception_ptr &&ep) noexcept;
	void AbortResponseBody(std::exception_ptr &&ep) noexcept;
	void AbortResponse(std::exception_ptr &&ep) noexcept;

	void AbortResponseHeaders(HttpClientErrorCode code, const char *msg) noexcept {
		AbortResponseHeaders(std::make_exception_ptr(HttpClientError(code, msg)));
	}

	void AbortResponse(HttpClientErrorCode code, const char *msg) noexcept {
		AbortResponse(std::make_exception_ptr(HttpClientError(code, msg)));
	}

	void ResponseFinished() noexcept;

	void SetDirect(FdTypeMask mask) noexcept;

	[[gnu::pure]]
	IstreamLength GetLength() const noexcept;

	void Read() noexcept;

	void FillBucketList(IstreamBucketList &list) noexcept;
	Istream::ConsumeBucketResult ConsumeBucketList(std::size_t nbytes) noexcept;

	void Close() noexcept;

	/**
	 * Try to transfer data from #input via
	 * Istream::FillBucketList().  Does not do internal
	 * housekeeping; see TryWriteBuckets().
	 *
	 * Throws on error.
	 */
	BucketResult TryWriteBuckets2();

	/**
	 * Like TryWriteBuckets2(), but handle AGAIN.
	 */
	BucketResult TryWriteBucketsLoop();

	/**
	 * Like TryWriteBuckets2(), but catches/handles its exceptions
	 * and adds internal housekeeping.
	 */
	BucketResult TryWriteBuckets() noexcept;

	/**
	 * Throws on error.
	 */
	void ParseStatusLine(std::string_view line);

	/**
	 * Throws on error.
	 */
	void HeadersFinished();

	/**
	 * Throws on error.
	 */
	void HandleLine(std::string_view line);

	/**
	 * Throws on error.
	 */
	BufferedResult ParseHeaders(std::string_view b);

	/**
	 * Throws on error.
	 */
	BufferedResult FeedHeaders(std::span<const std::byte> b);

	void ResponseBodyEOF() noexcept;

	BufferedResult FeedBody(std::span<const std::byte> b) noexcept;

	DirectResult TryResponseDirect(SocketDescriptor fd, FdType fd_type) noexcept;

	/* virtual methods from class BufferedSocketHandler */
	BufferedResult OnBufferedData() override;
	DirectResult OnBufferedDirect(SocketDescriptor fd, FdType fd_type) override;
	bool OnBufferedHangup() noexcept override;
	bool OnBufferedClosed() noexcept override;
	bool OnBufferedRemaining(std::size_t remaining) noexcept override;
	bool OnBufferedWrite() override;
	enum write_result OnBufferedBroken() noexcept override;
	void OnBufferedError(std::exception_ptr e) noexcept override;

	/* virtual methods from class Cancellable */
	void Cancel() noexcept override;

	/* virtual methods from class IstreamHandler */
	IstreamReadyResult OnIstreamReady() noexcept override;
	std::size_t OnData(std::span<const std::byte> src) noexcept override;
	IstreamDirectResult OnDirect(FdType type, FileDescriptor fd,
				     off_t offset, std::size_t max_length,
				     bool then_eof) noexcept override;
	void OnEof() noexcept override;
	void OnError(std::exception_ptr &&ep) noexcept override;
};

/**
 * Abort receiving the response status/headers from the HTTP server.
 */
void
HttpClient::AbortResponseHeaders(std::exception_ptr &&ep) noexcept
{
	assert(response.state == Response::State::STATUS ||
	       response.state == Response::State::HEADERS);

	/* need to call PrefixError() before ReleaseSocket() because
	   the former uses the "peer_name" field which points to
	   memory owned by the socket */
	ep = PrefixError(std::move(ep));

	if (IsConnected())
		ReleaseSocket(false, PutAction::DESTROY);

	DestroyInvokeError(std::move(ep));
}

/**
 * Abort receiving the response status/headers from the HTTP server.
 */
void
HttpClient::AbortResponseBody(std::exception_ptr &&ep) noexcept
{
	assert(response.state == Response::State::BODY);

	if (HasInput())
		CloseInput();

	if (response_body_reader.GotEndChunk()) {
		/* avoid recursing from DechunkIstream: when DechunkIstream
		   reports EOF, and that handler closes the HttpClient, which
		   then destroys HttpBodyReader, which finally destroys
		   DechunkIstream ... */
	} else {
		response_body_reader.InvokeError(PrefixError(std::move(ep)));
	}

	Destroy();
}

/**
 * Abort receiving the response status/headers/body from the HTTP
 * server.
 */
void
HttpClient::AbortResponse(std::exception_ptr &&ep) noexcept
{
	assert(response.state == Response::State::STATUS ||
	       response.state == Response::State::HEADERS ||
	       response.state == Response::State::BODY);

	if (response.state != Response::State::BODY)
		AbortResponseHeaders(std::move(ep));
	else
		AbortResponseBody(std::move(ep));
}


/*
 * istream implementation for the response body
 *
 */

inline void
HttpClient::SetDirect(FdTypeMask mask) noexcept
{
	assert(response_body_reader.IsSocketDone(socket) || !socket.HasEnded());
	assert(response.state == Response::State::BODY);

	if (IsConnected())
		socket.SetDirect((mask & static_cast<FdTypeMask>(socket.GetType())) != 0);
}

inline IstreamLength
HttpClient::GetLength() const noexcept
{
	assert(response_body_reader.IsSocketDone(socket) || !socket.HasEnded());
	assert(response.state == Response::State::BODY);

	return response_body_reader.GetLength(socket);
}

inline void
HttpClient::Read() noexcept
{
	assert(response_body_reader.IsSocketDone(socket) ||
	       /* the following condition avoids calling
		  FilteredSocketLease::HasEnded() when it would
		  assert-fail; this can happen if the socket has been
		  disconnected while there was still pending data, but our
		  handler had been blocking it; in that case,
		  HttpBodyReader::SocketEOF() leaves handling this
		  condition to the dechunker, which however is never
		  called while the handler blocks */
	       (response_body_reader.IsChunked() && !IsConnected()) ||
	       !socket.HasEnded());
	assert(response.state == Response::State::BODY);
	assert(!response.in_read);
	assert(response_body_reader.HasHandler());

	if (response.in_handler)
		/* avoid recursion; the http_response_handler caller will
		   continue parsing the response if possible */
		return;

	response.in_read = true;

	if (socket.Read() == BufferedReadResult::DESTROYED)
		return;

	response.in_read = false;
}

inline void
HttpClient::FillBucketList(IstreamBucketList &list) noexcept
{
	assert(response_body_reader.IsSocketDone(socket) ||
	       (response_body_reader.IsChunked() && !IsConnected()) ||
	       !socket.HasEnded());
	assert(response.state == Response::State::BODY);

	response_body_reader.FillBucketList(socket, list);
}

inline Istream::ConsumeBucketResult
HttpClient::ConsumeBucketList(std::size_t nbytes) noexcept
{
	assert(response_body_reader.IsSocketDone(socket) ||
	       (response_body_reader.IsChunked() && !IsConnected()) ||
	       !socket.HasEnded());
	assert(response.state == Response::State::BODY);

	return response_body_reader.ConsumeBucketList(socket, nbytes);
}

inline void
HttpClient::Close() noexcept
{
	assert(response.state == Response::State::BODY);

	stopwatch.RecordEvent("close");

	if (defer_socket_done.IsPending())
		/* this event didn't have a chance yet to fire, but
		   the socket can probably be reused; this is the last
		   chance to do that; we're probably being closed
		   after _FillBucketList() has indicated
		   end-of-file */
		SocketDone();

	Destroy();
}

namespace {
struct RequestBodyCanceled {};
}

inline HttpClient::BucketResult
HttpClient::TryWriteBuckets2()
{
	assert(HasInput());

	if (socket.HasFilter())
		return BucketResult::FALLBACK;

	IstreamBucketList list;
	input.FillBucketList(list);

	if (const auto v = list.ToIovec(); !v.empty()) [[likely]] {
		ssize_t nbytes = socket.WriteV(v);
		if (nbytes < 0) [[unlikely]] {
			if (nbytes == WRITE_BLOCKING)
				[[likely]]
				return BucketResult::BLOCKING;

			if (nbytes == WRITE_DESTROYED)
				return BucketResult::DESTROYED;

			if (nbytes == WRITE_BROKEN)
				/* our input has already been closed by
				   OnBufferedBroken() */
				throw RequestBodyCanceled{};

			const int _errno = errno;

			throw HttpClientError(HttpClientErrorCode::IO,
					      FmtBuffer<64>("write error ({})",
							    strerror(_errno)));
		}

		const auto r = input.ConsumeBucketList(nbytes);
		assert(r.consumed == (std::size_t)nbytes);

		if (r.eof)
			return BucketResult::DEPLETED;

		if (static_cast<std::size_t>(nbytes) < list.GetTotalBufferSize()) [[unlikely]]
			/* not everything was submitted to the socket:
			   a write event must be scheduled on our
			   socket */
			return BucketResult::MORE;
	}

	switch (list.GetMore()) {
	case IstreamBucketList::More::NO:
		return BucketResult::DEPLETED;

	case IstreamBucketList::More::PUSH:
		return BucketResult::LATER;

	case IstreamBucketList::More::PULL:
		return BucketResult::MORE;

	case IstreamBucketList::More::AGAIN:
		return BucketResult::AGAIN;

	case IstreamBucketList::More::FALLBACK:
		return BucketResult::FALLBACK;
	}

	std::unreachable();
}

inline HttpClient::BucketResult
HttpClient::TryWriteBucketsLoop()
{
	assert(HasInput());

	BucketResult result;

	for (unsigned i = 0; i < 4; ++i) {
		result = TryWriteBuckets2();
		if (result != BucketResult::AGAIN)
			break;
	}

	return result;
}

HttpClient::BucketResult
HttpClient::TryWriteBuckets() noexcept
{
	assert(HasInput());

	BucketResult result;

	try {
		result = TryWriteBucketsLoop();
	} catch (RequestBodyCanceled) {
		assert(!HasInput());
		stopwatch.RecordEvent("request_canceled");
		return BucketResult::DEPLETED;
	} catch (...) {
		stopwatch.RecordEvent("send_error");
		AbortResponse(std::current_exception());
		return BucketResult::DESTROYED;
	}

	switch (result) {
	case BucketResult::FALLBACK:
	case BucketResult::LATER:
		assert(HasInput());
		break;

	case BucketResult::MORE:
	case BucketResult::BLOCKING:
	case BucketResult::AGAIN:
		assert(HasInput());
		ScheduleWrite();
		break;

	case BucketResult::DEPLETED:
		assert(HasInput());
		assert(!request.pending_body);

		stopwatch.RecordEvent("request_end");
		CloseInput();
		socket.ScheduleRead();
		socket.UnscheduleWrite();
		break;

	case BucketResult::DESTROYED:
		break;
	}

	return result;
}

inline void
HttpClient::ParseStatusLine(std::string_view line)
{
	assert(response.state == Response::State::STATUS);

	if (!SkipPrefix(line, "HTTP/"sv)) {
		stopwatch.RecordEvent("malformed");

		throw HttpClientError(HttpClientErrorCode::GARBAGE,
				      "malformed HTTP status line");
	}

	const auto [_, status] = Split(line, ' ');
	if (status.size() < 3 || !IsDigitASCII(status[0]) ||
	    !IsDigitASCII(status[1]) || !IsDigitASCII(status[2])) [[unlikely]] {
		stopwatch.RecordEvent("malformed");

		throw HttpClientError(HttpClientErrorCode::GARBAGE,
				      "no HTTP status found");
	}

	response.status = static_cast<HttpStatus>(((status[0] - '0') * 10 + status[1] - '0') * 10 + status[2] - '0');
	if (!http_status_is_valid(response.status)) [[unlikely]] {
		stopwatch.RecordEvent("malformed");

		throw HttpClientError(HttpClientErrorCode::GARBAGE,
				      FmtBuffer<64>("invalid HTTP status {}",
						    static_cast<unsigned>(response.status)));
	}

	response.state = Response::State::HEADERS;
}

inline void
HttpClient::HeadersFinished()
{
	stopwatch.RecordEvent("headers");

	if (http_status_is_info(response.status) &&
	    response.status != HttpStatus::CONTINUE &&
	    !(response.status == HttpStatus::SWITCHING_PROTOCOLS &&
	      request.upgrade))
		/* an interim response must never be passed to the
		   handler as if it were the final one; RFC 9110 7.8
		   also forbids switching to a protocol the client did
		   not ask for */
		throw HttpClientError(HttpClientErrorCode::UNSPECIFIED,
				      "unexpected interim response");

	/* these checks are here and not in FeedHeaders() because this
	   method is about to switch #state away from HEADERS and
	   create the response body, and only AbortResponseHeaders()
	   can deal with an error */

	if (response.status == HttpStatus::CONTINUE) {
		if (!request.pending_body || !HasInput())
			throw HttpClientError(HttpClientErrorCode::UNSPECIFIED,
					      "unexpected status 100");

		if (!IsConnected())
			throw HttpClientError(HttpClientErrorCode::UNSPECIFIED,
					      "Peer closed the socket prematurely after status 100");
	} else if (request.pending_body && http_is_upgrade(response.status) &&
		   !IsConnected())
		/* a SocketFilter may deliver these headers after the
		   peer has closed */
		throw HttpClientError(HttpClientErrorCode::UNSPECIFIED,
				      "Peer closed the socket prematurely after status 101");

	auto &response_headers = response.headers;

	if (const char *header_connection = response_headers.Remove(connection_header);
	    header_connection != nullptr &&
	    http_list_contains_i(header_connection, "close"))
		keep_alive = false;

	if (http_status_is_empty(response.status) &&
	    /* "100 Continue" requires special handling here, because the
	       final response following it may contain a body */
	    response.status != HttpStatus::CONTINUE)
		response.no_body = true;

	if (response.no_body || response.status == HttpStatus::CONTINUE) {
		response.state = Response::State::END;
		return;
	}

	const char *transfer_encoding =
		response_headers.Remove(transfer_encoding_header);
	const char *content_length_string =
		response_headers.Remove(content_length_header);

	/* remove the other hop-by-hop response headers */
	response_headers.Remove(proxy_authenticate_header);

	const bool upgrade =
		transfer_encoding == nullptr && content_length_string == nullptr &&
		http_is_upgrade(response.status, response_headers);
	if (upgrade) {
		/* unsolicited "101" responses were already rejected
		   above */
		assert(request.upgrade);

		keep_alive = false;
	}

	off_t content_length;
	bool chunked;
	if (transfer_encoding == nullptr ||
	    strcasecmp(transfer_encoding, "chunked") != 0) {
		/* not chunked */

		if (content_length_string == nullptr) [[unlikely]] {
			if (keep_alive) {
				stopwatch.RecordEvent("malformed");

				throw HttpClientError(HttpClientErrorCode::UNSPECIFIED,
						      "no Content-Length response header");
			}
			content_length = (off_t)-1;
		} else {
			/* RFC 9110 8.6 allows only digits here; a sign
			   or trailing garbage means the sender and we
			   may disagree on where the body ends, and an
			   absurdly large value cannot be a real body */
			const auto length = ParseInteger<uint_least64_t>(content_length_string);
			if (!length || *length > MAX_HTTP_BODY_SIZE) [[unlikely]] {
				stopwatch.RecordEvent("malformed");

				throw HttpClientError(HttpClientErrorCode::UNSPECIFIED,
						      "invalid Content-Length header in response");
			}

			content_length = *length;

			if (content_length == 0) {
				response.state = Response::State::END;
				return;
			}
		}

		chunked = false;
	} else {
		/* chunked */

		content_length = (off_t)-1;
		chunked = true;
	}

	response.body = response_body_reader.Init(event_loop,
						  content_length,
						  chunked);

	response.state = Response::State::BODY;
	response.in_read = false;
}

inline void
HttpClient::HandleLine(std::string_view line)
{
	assert(response.state == Response::State::STATUS ||
	       response.state == Response::State::HEADERS);

	if (response.state == Response::State::STATUS)
		ParseStatusLine(StripRight(line));
	else if (!line.empty()) {
		if (line.size() >= MAX_HTTP_HEADER_SIZE)
			throw HttpClientError(HttpClientErrorCode::GARBAGE,
					      "Response header is too long");

		response.total_header_size += line.size();
		if (response.total_header_size >= MAX_TOTAL_HTTP_HEADER_SIZE)
			throw HttpClientError(HttpClientErrorCode::GARBAGE,
					      "Too many response headers");

		if (!header_parse_line(caller_pool, response.headers,
				       StripRight(line)))
			throw HttpClientError(HttpClientErrorCode::GARBAGE,
					      "malformed HTTP header line");
	} else
		HeadersFinished();
}

void
HttpClient::ResponseFinished() noexcept
{
	assert(response.state == Response::State::END);

	stopwatch.RecordEvent("end");

	if (!socket.IsEmpty()) {
		LogConcat(2, peer_name, "excess data after HTTP response");
		keep_alive = false;
	}

	if (!HasInput() && IsConnected())
		ReleaseSocket(false, keep_alive ? PutAction::REUSE : PutAction::DESTROY);

	Destroy();
}

inline BufferedResult
HttpClient::ParseHeaders(const std::string_view b)
{
	assert(response.state == Response::State::STATUS ||
	       response.state == Response::State::HEADERS);
	assert(!b.empty());

	/* parse line by line */
	std::string_view remaining = b;
	while (true) {
		auto s = Split(remaining, '\n');
		if (s.second.data() == nullptr)
			break;

		std::string_view line = s.first;
		remaining = s.second;

		/* RFC 9112 2.2: the terminator is LF with one
		   optional CR; strip no more than that, or else a
		   line consisting of whitespace would end the header
		   section here and nowhere else (response
		   smuggling) */
		if (line.ends_with('\r'))
			line.remove_suffix(1);

		/* handle this line */
		HandleLine(line);

		if (response.state != Response::State::HEADERS) {
			/* header parsing is finished */
			socket.DisposeConsumed(remaining.data() - b.data());
			return BufferedResult::AGAIN;
		}
	}

	/* remove the parsed part of the buffer */
	socket.DisposeConsumed(remaining.data() - b.data());
	return BufferedResult::MORE;
}

void
HttpClient::ResponseBodyEOF() noexcept
{
	assert(response.state == Response::State::BODY);
	assert(response_body_reader.IsEOF());

	response.state = Response::State::END;

	auto *handler = response_body_reader.PrepareEof();

	ResponseFinished();

	if (handler != nullptr)
		handler->OnEof();
}

inline BufferedResult
HttpClient::FeedBody(std::span<const std::byte> b) noexcept
{
	assert(response.state == Response::State::BODY);

	std::size_t nbytes;

	{
		const DestructObserver destructed(*this);
		nbytes = response_body_reader.FeedBody(b);

		if (nbytes == 0)
			return destructed
				? BufferedResult::DESTROYED
				: BufferedResult::OK;
	}

	socket.DisposeConsumed(nbytes);

	if (response_body_reader.IsSocketDone(socket))
		SocketDone();

	if (response_body_reader.IsEOF()) {
		ResponseBodyEOF();
		return BufferedResult::DESTROYED;
	}

	if (nbytes < b.size())
		return BufferedResult::OK;

	if (response_body_reader.RequireMore())
		return BufferedResult::MORE;

	return BufferedResult::OK;
}

BufferedResult
HttpClient::FeedHeaders(std::span<const std::byte> b)
{
	assert(response.state == Response::State::STATUS ||
	       response.state == Response::State::HEADERS);

	if (const BufferedResult result = ParseHeaders(ToStringView(b));
	    result != BufferedResult::AGAIN)
		return result;

	/* the headers are finished, we can now report the response to
	   the handler */
	assert(response.state == Response::State::BODY ||
	       response.state == Response::State::END);

	if (response.status == HttpStatus::CONTINUE) {
		assert(response.state == Response::State::END);
		assert(request.pending_body);
		assert(HasInput());
		assert(IsConnected());

		/* reset state, we're now expecting the real response */
		response.state = Response::State::STATUS;

		request.pending_body->Resume();
		request.pending_body.reset();

		DeferWrite();

		/* try again */
		return BufferedResult::AGAIN;
	} else if (request.pending_body) {
		if (http_is_upgrade(response.status)) {
			assert(IsConnected());

			/* the server switches protocols; only now may
			   the client's bytes be forwarded */
			request.pending_body->Resume();
			request.pending_body.reset();

			DeferWrite();
		} else {
			/* the server begins sending a response - he's not
			   interested in the request body, discard it now */
			request.pending_body->Discard();
			request.pending_body.reset();
		}
	}

	if ((response.state == Response::State::END ||
	     response_body_reader.IsSocketDone(socket)))
		SocketDone();

	const DestructObserver destructed(*this);

	if (!response.body && !response.no_body)
		response.body = istream_null_new(caller_pool);

	if (response.state == Response::State::END) {
		auto &handler = request.handler;
		const auto status = response.status;
		auto headers = std::move(response.headers);
		auto body = std::move(response.body);

		ResponseFinished();
		handler.InvokeResponse(status, std::move(headers),
				       std::move(body));
		return BufferedResult::DESTROYED;
	}

	response.in_handler = true;
	request.handler.InvokeResponse(response.status,
				       std::move(response.headers),
				       std::move(response.body));
	if (destructed)
		return BufferedResult::DESTROYED;

	response.in_handler = false;

	if (response_body_reader.IsEOF()) {
		ResponseBodyEOF();
		return BufferedResult::DESTROYED;
	}

	/* now do the response body */
	return BufferedResult::AGAIN;
}

inline DirectResult
HttpClient::TryResponseDirect(SocketDescriptor fd, FdType fd_type) noexcept
{
	assert(IsConnected());
	assert(response.state == Response::State::BODY);

	const DestructObserver destructed{*this};

	switch (response_body_reader.TryDirect(fd, fd_type)) {
	case IstreamDirectResult::BLOCKING:
		/* the destination fd blocks */
		return DirectResult::BLOCKING;

	case IstreamDirectResult::CLOSED:
		/* the stream (and the whole connection) has been closed
		   during the direct() callback */
		return destructed
			? DirectResult::CLOSED
			: DirectResult::OK;

	case IstreamDirectResult::ERRNO:
		if (errno == EAGAIN)
			/* the source fd (= ours) blocks */
			return DirectResult::EMPTY;

		return DirectResult::ERRNO;

	case IstreamDirectResult::END:
		if (HasInput())
			CloseInput();

		response_body_reader.SocketEOF(0);
		Destroy();
		return DirectResult::CLOSED;

	case IstreamDirectResult::OK:
		if (response_body_reader.IsEOF()) {
			ResponseBodyEOF();
			return DirectResult::CLOSED;
		}

		return DirectResult::OK;

	case IstreamDirectResult::ASYNC:
		assert(!response_body_reader.IsEOF());
		return DirectResult::OK;
	}

	std::unreachable();
}

/*
 * socket_wrapper handler
 *
 */

BufferedResult
HttpClient::OnBufferedData()
{
	switch (response.state) {
	case Response::State::STATUS:
	case Response::State::HEADERS:
		try {
			return FeedHeaders(socket.ReadBuffer());
		} catch (...) {
			AbortResponseHeaders(std::current_exception());
			return BufferedResult::DESTROYED;
		}

	case Response::State::BODY:
		if (response_body_reader.IsSocketDone(socket))
			SocketDone();

		if (!response.in_read) {
			const auto old_consumed_serial = response_body_reader.GetConsumedSerial();
			switch (response_body_reader.InvokeReady()) {
			case IstreamReadyResult::OK:
				if (response_body_reader.RequireMore() &&
				    response_body_reader.GetConsumedSerial() != old_consumed_serial)
					return BufferedResult::MORE;

				return BufferedResult::OK;

			case IstreamReadyResult::FALLBACK:
				break;

			case IstreamReadyResult::CLOSED:
				return BufferedResult::DESTROYED;
			}
		}

		/* this empty check is needed just in case
		   InvokeReady() has drained it */
		if (const auto r = socket.ReadBuffer(); !r.empty()) [[likely]]
			return FeedBody(r);

		return BufferedResult::OK;

	case Response::State::END:
		break;
	}

	std::unreachable();
}

DirectResult
HttpClient::OnBufferedDirect(SocketDescriptor fd, FdType fd_type)
{
	return TryResponseDirect(fd, fd_type);

}

bool
HttpClient::OnBufferedHangup() noexcept
{
	stopwatch.RecordEvent("hup");

	keep_alive = false;

	if (HasInput()) {
		CloseInput();
		socket.UnscheduleWrite();
	}

	return true;
}

bool
HttpClient::OnBufferedClosed() noexcept
{
	stopwatch.RecordEvent("end");

	if (HasInput()) {
		/* the peer will not read the request body anymore,
		   and our callbacks require a connected socket */
		CloseInput();
		socket.UnscheduleWrite();
	}

	/* close the socket, but don't release it just yet; data may be
	   still in flight in a SocketFilter (e.g. SSL/TLS); we'll do that
	   in OnBufferedRemaining() which gets called after the
	   SocketFilter has completed */
	socket.Close();

	return true;
}

bool
HttpClient::OnBufferedRemaining(std::size_t remaining) noexcept
{
	if (remaining == 0 && response.state == Response::State::STATUS) {
		AbortResponseHeaders(HttpClientErrorCode::REFUSED,
				     "Server closed the socket prematurely without sending any response data");
		return false;
	}

	if (!socket.IsReleased())
		/* by now, the SocketFilter has processed all incoming data,
		   and is available in the buffer; we can release the socket
		   lease, but keep the (decrypted) input buffer */
		/* note: the socket can't be reused, because it was closed by
		   the peer; this method gets called only after
		   OnBufferedClosed() */
		ReleaseSocket(true, PutAction::DESTROY);

	if (response.state < Response::State::BODY)
		/* this information comes too early, we can't use it */
		return true;

	if (response_body_reader.SocketEOF(remaining)) {
		/* there's data left in the buffer: continue serving the
		   buffer */
		return true;
	} else {
		/* finished: close the HTTP client */
		Destroy();
		return false;
	}
}

bool
HttpClient::OnBufferedWrite()
{
	assert(HasInput());

	request.got_data = false;

	switch (TryWriteBuckets()) {
	case BucketResult::FALLBACK:
		assert(HasInput());
		break;

	case BucketResult::LATER:
		assert(HasInput());
		socket.UnscheduleWrite();
		return true;

	case BucketResult::MORE:
	case BucketResult::BLOCKING:
	case BucketResult::AGAIN:
		assert(HasInput());
		return true;

	case BucketResult::DEPLETED:
		assert(!HasInput());
		socket.UnscheduleWrite();
		return true;

	case BucketResult::DESTROYED:
		return false;
	}

	const DestructObserver destructed(*this);

	input.Read();

	const bool result = !destructed && IsConnected();
	if (result && HasInput()) {
		if (request.got_data)
			ScheduleWrite();
		else
			socket.UnscheduleWrite();
	}

	return result;
}

enum write_result
HttpClient::OnBufferedBroken() noexcept
{
	/* the server has closed the connection, probably because he's not
	   interested in our request body - that's ok; now we wait for his
	   response */

	keep_alive = false;

	if (HasInput()) {
		CloseInput();

		/* cancel the write interest, including the
		   SocketFilter's own */
		socket.UnscheduleWrite();
	}

	socket.ScheduleRead();

	return WRITE_BROKEN;
}

void
HttpClient::OnBufferedError(std::exception_ptr ep) noexcept
{
	stopwatch.RecordEvent("recv_error");
	AbortResponse(NestException(ep,
				    HttpClientError(HttpClientErrorCode::IO,
						    "HTTP client socket error")));
}

/*
 * istream handler for the request
 *
 */

IstreamReadyResult
HttpClient::OnIstreamReady() noexcept
{
	assert(IsConnected());

	switch (TryWriteBuckets()) {
	case BucketResult::FALLBACK:
		assert(HasInput());
		return IstreamReadyResult::FALLBACK;

	case BucketResult::LATER:
		assert(HasInput());
		socket.UnscheduleWrite();
		return IstreamReadyResult::OK;

	case BucketResult::MORE:
	case BucketResult::BLOCKING:
	case BucketResult::AGAIN:
		assert(HasInput());
		return IstreamReadyResult::OK;

	case BucketResult::DEPLETED:
		assert(!HasInput());
		socket.UnscheduleWrite();
		return IstreamReadyResult::CLOSED;

	case BucketResult::DESTROYED:
		return IstreamReadyResult::CLOSED;
	}

	std::unreachable();
}

std::size_t
HttpClient::OnData(std::span<const std::byte> src) noexcept
{
	assert(IsConnected());

	request.got_data = true;

	ssize_t nbytes = socket.Write(src);
	if (nbytes >= 0) [[likely]] {
		ScheduleWrite();
		return (std::size_t)nbytes;
	}

	if (nbytes == WRITE_BLOCKING || nbytes == WRITE_DESTROYED ||
	    nbytes == WRITE_BROKEN) [[likely]]
		return 0;

	int _errno = errno;

	stopwatch.RecordEvent("send_error");

	AbortResponse(NestException(std::make_exception_ptr(MakeErrno(_errno,
								      "Write error")),
				    HttpClientError(HttpClientErrorCode::IO,
						    "write error")));
	return 0;
}

IstreamDirectResult
HttpClient::OnDirect(FdType type, FileDescriptor fd, off_t offset,
		     std::size_t max_length, bool then_eof) noexcept
{
	assert(IsConnected());

	request.got_data = true;

	ssize_t nbytes = socket.WriteFrom(fd, type, ToOffsetPointer(offset),
					  max_length);
	if (nbytes > 0) [[likely]] {
		input.ConsumeDirect(nbytes);

		if (then_eof && static_cast<std::size_t>(nbytes) == max_length) {
			stopwatch.RecordEvent("request_end");

			CloseInput();
			socket.UnscheduleWrite();
			socket.ScheduleRead();
			return IstreamDirectResult::CLOSED;
		}

		ScheduleWrite();
		return IstreamDirectResult::OK;
	} else if (nbytes == WRITE_BLOCKING)
		return IstreamDirectResult::BLOCKING;
	else if (nbytes == WRITE_DESTROYED || nbytes == WRITE_BROKEN)
		return IstreamDirectResult::CLOSED;
	else if (nbytes == WRITE_SOURCE_EOF)
		return IstreamDirectResult::END;
	else {
		if (errno == EAGAIN) [[likely]] {
			request.got_data = false;
			socket.UnscheduleWrite();
		}

		return IstreamDirectResult::ERRNO;
	}
}

void
HttpClient::OnEof() noexcept
{
	stopwatch.RecordEvent("request_end");

	assert(HasInput());
	ClearInput();

	socket.UnscheduleWrite();
	socket.ScheduleRead();
}

void
HttpClient::OnError(std::exception_ptr &&ep) noexcept
{
	assert(response.state == Response::State::STATUS ||
	       response.state == Response::State::HEADERS ||
	       response.state == Response::State::BODY ||
	       response.state == Response::State::END);

	stopwatch.RecordEvent("request_error");

	assert(HasInput());
	ClearInput();

	switch (response.state) {
	case Response::State::STATUS:
	case Response::State::HEADERS:
		AbortResponseHeaders(std::move(ep));
		break;

	case Response::State::BODY:
		AbortResponseBody(std::move(ep));
		break;

	case Response::State::END:
		break;
	}
}

/*
 * async operation
 *
 */

inline void
HttpClient::Cancel() noexcept
{
	stopwatch.RecordEvent("cancel");

	/* Cancellable::Cancel() can only be used before the response was
	   delivered to our callback */
	assert(response.state == Response::State::STATUS ||
	       response.state == Response::State::HEADERS);

	Destroy();
}

/*
 * constructor
 *
 */

inline
HttpClient::HttpClient(struct pool &_pool, struct pool &_caller_pool,
		       StopwatchPtr &&_stopwatch,
		       FilteredSocket &_socket, Lease &lease,
		       const char *_peer_name,
		       HttpMethod method, const char *uri,
		       const StringMap &headers,
		       GrowingBuffer &&headers2,
		       UnusedIstreamPtr body, bool expect_100,
		       HttpResponseHandler &handler,
		       CancellablePointer &cancel_ptr) noexcept
	:PoolLeakDetector(_pool),
	 pool(_pool), caller_pool(_caller_pool),
	 /* copy the name because it is owned by the socket lease
	    which is released before we are done */
	 peer_name(p_strdup(&_pool, _peer_name)),
	 stopwatch(std::move(_stopwatch)),
	 event_loop(_socket.GetEventLoop()),
	 socket(_socket, lease, http_client_timeout, *this),
	 request(handler),
	 response_body_reader(pool)
{
	response.state = HttpClient::Response::State::STATUS;
	response.no_body = http_method_is_empty(method);

	cancel_ptr = *this;

	/* request line */

	const AllocatorPtr alloc(GetPool());
	const char *p = alloc.Concat(http_method_to_string(method), ' ', uri,
				     " HTTP/1.1\r\n");
	auto request_line_stream = istream_string_new(GetPool(), p);

	/* headers */

	const bool upgrade = body && http_is_supported_upgrade(headers);
	request.upgrade = upgrade;
	if (upgrade) {
		/* forward hop-by-hop headers requesting the protocol
		   upgrade */
		header_write(headers2, "connection", "upgrade");

		const char *value = headers.Get(upgrade_header);
		assert(value != nullptr);
		header_write(headers2, "upgrade", value);

		/* the bytes following the request headers are not a
		   request body; withhold them until the server has
		   agreed to switch protocols, or else a server which
		   declines the upgrade parses them as further
		   pipelined requests */
		auto optional = istream_optional_new(GetPool(), std::move(body));
		body = std::move(optional.first);
		request.pending_body = std::move(optional.second);
	} else if (body) {
		const auto body_length = body.GetLength();

		if (!body_length.exhaustive) {
			header_write(headers2, "transfer-encoding", "chunked");

			body = istream_chunked_new(GetPool(), std::move(body));
		} else {
			header_write_begin(headers2, "content-length"sv);
			headers2.Fmt("{}", body_length.length);
			header_write_finish(headers2);
		}

		if (expect_100 && (!body_length.exhaustive || body_length.length >= EXPECT_100_THRESHOLD)) {
			/* large request body: ask the server for confirmation
			   that he's really interested */
			header_write(headers2, "expect", "100-continue");

			auto optional = istream_optional_new(GetPool(), std::move(body));
			body = std::move(optional.first);
			request.pending_body = std::move(optional.second);
		} else {
			/* short request body: send it immediately */
		}
	}

	headers_copy_most(headers, headers2);
	headers2.Write("\r\n"sv);

	auto header_stream = istream_gb_new(GetPool(), std::move(headers2));

	/* request istream */

	SetInput(NewConcatIstream(GetPool(),
				  std::move(request_line_stream),
				  std::move(header_stream),
				  std::move(body)));
	input.SetDirect(istream_direct_mask_to(socket.GetType()));

	socket.ScheduleRead();
	DeferWrite();
}

void
http_client_request(struct pool &caller_pool,
		    StopwatchPtr stopwatch,
		    FilteredSocket &socket, Lease &lease,
		    const char *peer_name,
		    HttpMethod method, const char *uri,
		    const StringMap &headers,
		    GrowingBuffer &&more_headers,
		    UnusedIstreamPtr body, bool expect_100,
		    HttpResponseHandler &handler,
		    CancellablePointer &cancel_ptr) noexcept
{
	assert(http_method_is_valid(method));

	if (!uri_path_verify_quick(uri)) {
		lease.ReleaseLease(PutAction::DESTROY);
		body.Clear();

		handler.InvokeError(std::make_exception_ptr(HttpClientError(HttpClientErrorCode::UNSPECIFIED,
									    FmtBuffer<256>("malformed request URI {:?}"sv, uri))));
		return;
	}

	NewFromPool<HttpClient>(caller_pool, caller_pool, caller_pool,
				std::move(stopwatch),
				socket,
				lease,
				peer_name,
				method, uri,
				headers, std::move(more_headers),
				std::move(body), expect_100,
				handler, cancel_ptr);
}
