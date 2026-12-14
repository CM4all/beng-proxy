// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "Internal.hxx"
#include "Request.hxx"
#include "Handler.hxx"
#include "http/CommonHeaders.hxx"
#include "http/HeaderLimits.hxx"
#include "http/Method.hxx"
#include "http/Upgrade.hxx"
#include "pool/pool.hxx"
#include "strmap.hxx"
#include "http/HeaderParser.hxx"
#include "istream/istream_null.hxx"
#include "http/List.hxx"
#include "util/NumberParser.hxx"
#include "util/SpanCast.hxx"
#include "util/StringAPI.hxx"
#include "util/StringCompare.hxx"
#include "util/StringSplit.hxx"
#include "util/StringStrip.hxx"
#include "AllocatorPtr.hxx"

#include <iterator> // for std::next()
#include <limits>
#include <utility> // for std::unreachable(), std::cmp_less_equal()

#include <string.h>
#include <errno.h>

using std::string_view_literals::operator""sv;

/**
 * Parse the HTTP request method at the beginning of the given string
 * and return it, together with a pointer to the first character after
 * the space after the method.
 *
 * Returns HttpMethod{} if the method was not recognized.
 */
[[gnu::pure]]
static std::pair<HttpMethod, const char *>
ParseHttpMethod(const char *s) noexcept
{
	switch (s[0]) {
	case 'D':
		if (s[1] == 'E' && s[2] == 'L' && s[3] == 'E' &&
		    s[4] == 'T' && s[5] == 'E' && s[6] == ' ') [[likely]]
			return {HttpMethod::DELETE, s + 7};

		break;

	case 'G':
		if (s[1] == 'E' && s[2] == 'T' && s[3] == ' ') [[likely]]
			return {HttpMethod::GET, s + 4};

		break;

	case 'P':
		if (s[1] == 'O' && s[2] == 'S' && s[3] == 'T' &&
		    s[4] == ' ') [[likely]]
			return {HttpMethod::POST, s + 5};
		else if (s[1] == 'U' && s[2] == 'T' && s[3] == ' ')
			return {HttpMethod::PUT, s + 4};
		else if (auto patch = StringAfterPrefix(s + 1, "ATCH "))
			return {HttpMethod::PATCH, patch};
		else if (auto propfind = StringAfterPrefix(s + 1, "ROPFIND "))
			return {HttpMethod::PROPFIND, propfind};
		else if (auto proppatch = StringAfterPrefix(s + 1, "ROPPATCH "))
			return {HttpMethod::PROPPATCH, proppatch};

		break;

	case 'R':
		if (auto report = StringAfterPrefix(s + 1, "EPORT "))
			return {HttpMethod::REPORT, report};

		break;

	case 'H':
		if (s[1] == 'E' && s[2] == 'A' && s[3] == 'D' &&
		    s[4] == ' ') [[likely]]
			return {HttpMethod::HEAD, s + 5};

		break;

	case 'O':
		if (auto options = StringAfterPrefix(s + 1, "PTIONS "))
			return {HttpMethod::OPTIONS, options};

		break;

	case 'T':
		if (auto trace = StringAfterPrefix(s + 1, "RACE "))
			return {HttpMethod::TRACE, trace};

		break;

	case 'M':
		if (auto mkcol = StringAfterPrefix(s + 1, "KCOL "))
			return {HttpMethod::MKCOL, mkcol};
		else if (auto move = StringAfterPrefix(s + 1, "OVE "))
			return {HttpMethod::MOVE, move};

		break;

	case 'C':
		if (auto copy = StringAfterPrefix(s + 1, "OPY "))
			return {HttpMethod::COPY, copy};

		break;

	case 'L':
		if (auto lock = StringAfterPrefix(s + 1, "OCK "))
			return {HttpMethod::LOCK, lock};

		break;

	case 'U':
		if (auto unlock = StringAfterPrefix(s + 1, "NLOCK "))
			return {HttpMethod::UNLOCK, unlock};

		break;

	case 'Q':
		if (auto query = StringAfterPrefix(s + 1, "UERY "sv))
			return {HttpMethod::QUERY, query};

		break;
	}

	return {};
}

inline bool
HttpServerConnection::ParseRequestLine(std::string_view line) noexcept
{
	assert(request.read_state == Request::START);
	assert(request.request == nullptr);
	assert(!response.pending_drained);

	if (line.size() < 5) [[unlikely]] {
		ProtocolError("malformed request line");
		return false;
	}

	const auto [method, rest] = ParseHttpMethod(line.data());
	if (method == HttpMethod{}) {
		/* invalid request method */

		ProtocolError("unrecognized request method");
		return false;
	}

	if (rest > line.data() + line.size()) [[unlikely]] {
		/* ParseHttpMethod() has matched the space which
		   StripRight() has removed from this line, i.e. the
		   request line contains no URI */
		ProtocolError("malformed request line");
		return false;
	}

	line.remove_prefix(rest - line.data());

	const auto space = line.find(' ');
	if (space == line.npos || space + 6 > line.size() ||
	    memcmp(line.data() + space + 1, "HTTP/", 5) != 0) [[unlikely]] {
		/* refuse HTTP 0.9 requests */
		static constexpr auto msg =
			"This server requires HTTP 1.1."sv;

		ssize_t nbytes = socket->Write(std::as_bytes(std::span{msg}));
		if (nbytes != WRITE_DESTROYED)
			Done();
		return false;
	}

	auto uri = line.substr(0, space);

	if (uri.size() >= 8192) {
		request.SetError(HttpStatus::REQUEST_URI_TOO_LONG,
				 "Request URI is too long\n");
		request.ignore_headers = true;

		/* truncate the URI so it doesn't hog the logs */
		uri = uri.substr(0, 1024);
	}

	request.request = NewRequest(method, uri);
	request.read_state = Request::HEADERS;

	return true;
}

inline bool
HttpServerConnection::HeadersFinished(bool has_more) noexcept
{
	assert(request.body_state == Request::BodyState::START);

	/* cancel the request_header_timeout */
	read_timer.Cancel();

	auto &r = *request.request;
	r.stopwatch.RecordEvent("request_headers");

	wait_tracker.Reset();

	handler->RequestHeadersFinished(r);

	/* disable the idle+headers timeout; the request body timeout will
	   be tracked by FilteredSocket (auto-refreshing) */
	idle_timer.Cancel();

	if (const auto h = r.headers.EqualRange(host_header);
	    h.first != h.second && std::next(h.first) != h.second)
		/* RFC 9112 3.2: more than one "Host" header makes the
		   request malformed */
		request.SetError(HttpStatus::BAD_REQUEST, "Duplicate Host header\n");

	if (const auto h = r.headers.EqualRange(upgrade_header);
	    h.first != h.second && std::next(h.first) != h.second)
		/* more than one "Upgrade" header is equivalent to a
		   list value; one of them would survive the Remove()
		   below and make everybody downstream treat this as
		   an upgrade request */
		request.SetError(HttpStatus::BAD_REQUEST, "Duplicate Upgrade header\n");

	request.expect_100_continue = false;
	if (const char *const expect = r.headers.Remove(expect_header);
	    expect != nullptr) {
		if (StringIsEqual(expect, "100-continue"))
			/* ignore the "expect:100-continue" if we
			   already have some request body data in the
			   socket buffer */
			request.expect_100_continue = !has_more;
		else
			request.SetError(HttpStatus::EXPECTATION_FAILED, "Unrecognized expectation\n");
	}

	const char *const connection = r.headers.Remove(connection_header);
	keep_alive = connection == nullptr || !http_list_contains_i(connection, "close");

	if (request.ignore_headers)
		/* we have skipped at least one header, which means we
		   have no information about a possible request body;
		   close the connection after sending the error
		   response, because otherwise the request body moght
		   be parsed as another request */
		keep_alive = false;

	request.upgrade = connection != nullptr &&
		http_list_contains_i(connection, "upgrade") &&
		http_is_supported_upgrade(r.headers.Get(upgrade_header));

	if (!request.upgrade)
		/* drop the hop-by-hop "Upgrade" header unless this
		   really is an upgrade request */
		r.headers.Remove(upgrade_header);

	const char *const transfer_encoding = r.headers.Remove(transfer_encoding_header);
	const char *const content_length_string = r.headers.Remove(content_length_header);

	if (r.headers.Contains(transfer_encoding_header) ||
	    r.headers.Contains(content_length_header)) [[unlikely]] {
		ProtocolError("duplicate Transfer-Encoding or Content-Length request header");
		return false;
	}

	if (transfer_encoding != nullptr &&
	    content_length_string != nullptr) [[unlikely]] {
		/* RFC 9112 6.1 */
		ProtocolError("both Transfer-Encoding and Content-Length request headers");
		return false;
	}

	off_t content_length = -1;
	const bool chunked = transfer_encoding != nullptr && StringIsEqualIgnoreCase(transfer_encoding, "chunked");
	if (transfer_encoding != nullptr && !chunked) [[unlikely]] {
		/* unknown Transfer-Encoding - we have no idea how it
		   works, so we should reject the whole request and
		   shut down the connection */
		ProtocolError("unsupported Transfer-Encoding request header");
		return false;
	}

	if (!chunked) {
		if (request.upgrade) {
			if (content_length_string != nullptr) {
				ProtocolError("cannot upgrade with Content-Length request header");
				return false;
			}

			/* forward incoming data as-is */

			keep_alive = false;
		} else if (content_length_string == nullptr) {
			/* no body at all */

			request.read_state = Request::END;
#ifndef NDEBUG
			request.body_state = Request::BodyState::NONE;
#endif

			return true;
		} else {
			/* RFC 9110 8.6 allows only digits here; a sign
			   or trailing garbage means the sender and we
			   may disagree on where the body ends */
			const auto length = ParseInteger<uint_least64_t>(content_length_string);
			if (!length ||
			    !std::cmp_less_equal(*length, std::numeric_limits<off_t>::max())) [[unlikely]] {
				ProtocolError("invalid Content-Length header in HTTP request");
				return false;
			}

			content_length = *length;

			if (content_length == 0) {
				/* empty body */

				r.body = istream_null_new(r.pool);
				request.read_state = Request::END;
#ifndef NDEBUG
				request.body_state = Request::BodyState::EMPTY;
#endif

				return true;
			}
		}
	} else if (request.upgrade) {
		ProtocolError("cannot upgrade chunked request");
		return false;
	}

	request_body_reader = NewFromPool<RequestBodyReader>(r.pool, r.pool,
							     *this);
	r.body = request_body_reader->Init(GetEventLoop(), content_length,
					   chunked);

	request.read_state = Request::BODY;
#ifndef NDEBUG
	request.body_state = Request::BodyState::READING;
#endif
	request.in_read = false;

	return true;
}

inline bool
HttpServerConnection::HandleLine(std::string_view line, bool has_more) noexcept
{
	assert(request.read_state == Request::START ||
	       request.read_state == Request::HEADERS);

	if (request.read_state == Request::START) [[unlikely]] {
		assert(request.request == nullptr);

		return ParseRequestLine(StripRight(line));
	} else if (!line.empty()) [[likely]] {
		assert(request.read_state == Request::HEADERS);
		assert(request.request != nullptr);

		if (request.ignore_headers)
			return true;

		if (line.size() >= MAX_HTTP_HEADER_SIZE) {
			request.SetError(HttpStatus::REQUEST_HEADER_FIELDS_TOO_LARGE,
					 "Request header is too long\n");
			request.ignore_headers = true;
			return true;
		}

		if (!header_parse_line(*request.request->pool,
				       request.request->headers,
				       StripRight(line))) {
			ProtocolError("malformed HTTP header line");
			return false;
		}

		return true;
	} else {
		assert(request.read_state == Request::HEADERS);
		assert(request.request != nullptr);

		return HeadersFinished(has_more);
	}
}

inline BufferedResult
HttpServerConnection::FeedHeaders(const std::string_view b) noexcept
{
	assert(request.read_state == Request::START ||
	       request.read_state == Request::HEADERS);

	if (request.bytes_received >= MAX_TOTAL_HTTP_HEADER_SIZE) {
		assert(request.read_state == Request::HEADERS);

		socket->DisposeConsumed(b.size());

		request.SetError(HttpStatus::REQUEST_HEADER_FIELDS_TOO_LARGE,
				 "Too many request headers\n");
		if (!HeadersFinished(true))
			return BufferedResult::DESTROYED;

		/* reset the keep_alive flag after it was set by
		   HeadersFinished(); we need to disable keep-alive
		   because we're not parsing the rest of what we
		   received */
		keep_alive = false;

		/* pretend everything's ok; the actual error will be
		   generated by SubmitRequest() */
		return BufferedResult::OK;
	}

	std::string_view remaining = b;
	while (true) {
		auto [line, _remaining] = Split(remaining, '\n');
		if (_remaining.data() == nullptr)
			break;

		remaining = _remaining;

		/* RFC 9112 2.2: the terminator is LF with one
		   optional CR; strip no more than that, or else a
		   line consisting of whitespace would end the header
		   section here and nowhere else (request smuggling) */
		if (line.ends_with('\r'))
			line.remove_suffix(1);

		if (!HandleLine(line, !remaining.empty()))
			return BufferedResult::DESTROYED;

		if (request.read_state != Request::HEADERS)
			break;
	}

	const std::size_t consumed = remaining.data() - b.data();
	request.bytes_received += consumed;
	socket->DisposeConsumed(consumed);

	return request.read_state == Request::HEADERS
		? BufferedResult::MORE
		: BufferedResult::OK;
}

inline bool
HttpServerConnection::SubmitRequest() noexcept
{
	const DestructObserver destructed(*this);

	if (request.error_status != HttpStatus{}) {
		request.request->body.Clear();
		request.request->SendMessage(request.error_status, request.error_message);
		if (destructed)
			return false;
	} else {
		request.in_handler = true;
		request_handler.HandleHttpRequest(*request.request,
						  request.request->stopwatch,
						  request.cancel_ptr);
		if (destructed)
			return false;

		request.in_handler = false;

		if (request.read_state == Request::BODY &&
		    socket->IsConnected() &&
		    !request_body_reader->IsSocketDone(*socket)) {
			ScheduleReadTimeoutTimer();
		}
	}

	return true;
}

BufferedResult
HttpServerConnection::Feed(std::span<const std::byte> b) noexcept
{
	assert(!response.pending_drained);

	switch (request.read_state) {
		BufferedResult result;

	case Request::START:
		if (score == HttpServerScore::NEW)
			score = HttpServerScore::FIRST;

		if (!read_timer.IsPending())
			read_timer.Schedule(request_header_timeout);

		[[fallthrough]];

	case Request::HEADERS:
		result = FeedHeaders(ToStringView(b));
		if (result == BufferedResult::OK && request.WasSubmitted()) {
			if (request.read_state == Request::BODY)
				result = BufferedResult::AGAIN;

			if (!SubmitRequest())
				result = BufferedResult::DESTROYED;
		}

		return result;

	case Request::BODY:
		return FeedRequestBody(b);

	case Request::ABANDONED_BODY:
	case Request::END:
		/* check if the connection was closed by the client while we
		   were processing the request */

		if (socket->IsFull())
			/* the buffer is full, the peer has been pipelining too
			   much - that would disallow us to detect a disconnect;
			   let's disable keep-alive now and discard all data */
			keep_alive = false;

		if (!keep_alive) {
			/* discard all pipelined input when keep-alive has been
			   disabled */
			socket->DisposeConsumed(b.size());
			return BufferedResult::OK;
		}

		return BufferedResult::MORE;
	}

	std::unreachable();
}

DirectResult
HttpServerConnection::TryRequestBodyDirect(SocketDescriptor fd, FdType fd_type) noexcept
{
	assert(IsValid());
	assert(request.read_state == Request::BODY);
	assert(!response.pending_drained);

	MaybeSend100Continue();

	const DestructObserver destructed{*this};

	switch (request_body_reader->TryDirect(fd, fd_type)) {
	case IstreamDirectResult::BLOCKING:
		/* the destination fd blocks */
		request.body_handler_blocks = true;
		CancelReadTimeoutTimer();
		return DirectResult::BLOCKING;

	case IstreamDirectResult::CLOSED:
		/* the stream (and the whole connection) has been closed
		   during the direct() callback (-3); no further checks */
		return destructed
			? DirectResult::CLOSED
			: DirectResult::OK;

	case IstreamDirectResult::ERRNO:
		if (errno == EAGAIN)
			return DirectResult::EMPTY;

		return DirectResult::ERRNO;

	case IstreamDirectResult::END:
		return DirectResult::END;

	case IstreamDirectResult::OK:
		if (request_body_reader->IsEOF()) {
			CancelSend100Continue();
			request.read_state = Request::END;
#ifndef NDEBUG
			request.body_state = Request::BodyState::CLOSED;
#endif

			CancelReadTimeoutTimer();

			if (socket->IsConnected())
				socket->SetDirect(false);

			request_body_reader->DestroyEof();
			return destructed
				? DirectResult::CLOSED
				: DirectResult::OK;
		}

		request.body_handler_blocks = false;

		/* refresh the request body timeout */
		ScheduleReadTimeoutTimer();

		return DirectResult::OK;

	case IstreamDirectResult::ASYNC:
		assert(!request_body_reader->IsEOF());
		return DirectResult::OK;
	}

	std::unreachable();
}
