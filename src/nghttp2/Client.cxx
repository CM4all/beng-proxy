// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "Client.hxx"
#include "Util.hxx"
#include "Error.hxx"
#include "SocketUtil.hxx"
#include "IstreamDataSource.hxx"
#include "Option.hxx"
#include "Callbacks.hxx"
#include "istream/LengthIstream.hxx"
#include "istream/MultiFifoBufferIstream.hxx"
#include "istream/New.hxx"
#include "fs/FilteredSocket.hxx"
#include "lib/fmt/ToBuffer.hxx"
#include "lib/fmt/Unsafe.hxx"
#include "net/SocketProtocolError.hxx"
#include "uri/Verify.hxx"
#include "util/Cancellable.hxx"
#include "util/NumberParser.hxx"
#include "util/StaticVector.hxx"
#include "http/BodyLimits.hxx"
#include "http/Client.hxx" // for class HttpClientError
#include "http/CommonHeaders.hxx"
#include "http/HeaderLimits.hxx"
#include "http/Method.hxx"
#include "http/ResponseHandler.hxx"
#include "stopwatch.hxx"
#include "strmap.hxx"
#include "AllocatorPtr.hxx"

#include <nghttp2/nghttp2.h>

#include <cassert>
#include <type_traits> // for std::underlying_type_t

using std::string_view_literals::operator""sv;

namespace NgHttp2 {

static constexpr Event::Duration write_timeout = std::chrono::seconds(30);

class ClientConnection::Request final
	: Cancellable, MultiFifoBufferIstreamHandler,
	  IstreamDataSourceHandler,
	  public IntrusiveListHook<IntrusiveHookMode::NORMAL>
{
	const AllocatorPtr alloc;

	[[no_unique_address]]
	const StopwatchPtr stopwatch;

	ClientConnection &connection;

	HttpResponseHandler &handler;

	StringMap response_headers;

	MultiFifoBufferIstream *response_body_control = nullptr;

	std::unique_ptr<IstreamDataSource> request_body;

	int32_t id = -1;

	uint_least32_t total_header_size = 0;

	HttpStatus status = HttpStatus::OK;

	enum class State : uint_least8_t {
		INITIAL,

		/**
		 * Receiving response headers.
		 */
		HEADERS,

		/**
		 * Receiving the response body.  The
		 * #HttpResponseHandler has been invoked already.
		 */
		BODY,
	} state = State::INITIAL;

public:
	explicit Request(AllocatorPtr _alloc,
			 StopwatchPtr &&_stopwatch,
			 ClientConnection &_connection,
			 HttpResponseHandler &_handler,
			 CancellablePointer &cancel_ptr) noexcept
		:alloc(_alloc),
		 stopwatch(std::move(_stopwatch)),
		 connection(_connection), handler(_handler)
	{
		cancel_ptr = *this;
	}

	~Request() noexcept {
		if (id >= 0) {
			if (response_body_control)
				Consume(response_body_control->GetAvailable());

			if (request_body) {
				/* this call makes libnghttp2 discard
				   the #IstreamDataSource pointer */
				nghttp2_submit_rst_stream(connection.session.get(),
							  NGHTTP2_FLAG_NONE,
							  id, NGHTTP2_CANCEL);
				connection.DeferWrite();
			}

			/* clear stream_user_data to ignore future
			   callbacks on this stream */
			nghttp2_session_set_stream_user_data(connection.session.get(),
							     id, nullptr);
		}

		connection.RemoveRequest(*this);
	}

	void Destroy() noexcept {
		this->~Request();
	}

	void DestroyEof() noexcept {
		assert(response_body_control != nullptr);

		auto *rbc = response_body_control;
		Destroy();
		rbc->SetEof();
	}

	void AbortError(std::exception_ptr &&e) noexcept;

	void DeferWrite() noexcept {
		connection.DeferWrite();
	}

	void SendRequest(HttpMethod method, const char *uri,
			 StringMap &&headers,
			 UnusedIstreamPtr body) noexcept;

	/**
	 * Are we still waiting for the (final) response header block?
	 * If not, then a HEADERS frame is a trailer.
	 */
	bool IsReceivingHeaders() const noexcept {
		return state == State::HEADERS;
	}

	int SubmitResponse(bool has_response_body) noexcept;

	int OnEndDataFrame() noexcept;

	int OnStreamCloseCallback(uint32_t error_code) noexcept;

	static int OnStreamCloseCallback(nghttp2_session *session,
					 int32_t stream_id,
					 uint32_t error_code, void *) noexcept {
		auto *request = (Request *)
			nghttp2_session_get_stream_user_data(session, stream_id);
		if (request == nullptr)
			return 0;

		return request->OnStreamCloseCallback(error_code);
	}

	int OnSpecialHeader(std::string_view name, std::string_view value) noexcept;
	int OnHttpHeader(std::string_view name, std::string_view value) noexcept;
	int OnHeaderCallback(std::string_view name, std::string_view value) noexcept;

	static int OnHeaderCallback(nghttp2_session *session,
				    const nghttp2_frame *frame,
				    const uint8_t *name, size_t namelen,
				    const uint8_t *value, size_t valuelen,
				    uint8_t, void *) noexcept {
		if (frame->hd.type != NGHTTP2_HEADERS)
			return 0;

		auto *request = (Request *)
			nghttp2_session_get_stream_user_data(session, frame->hd.stream_id);
		if (request == nullptr)
			return 0;

		return request->OnHeaderCallback({(const char *)name, namelen},
						 {(const char *)value, valuelen});
	}

	int OnDataChunkReceivedCallback(std::span<const std::byte> data) noexcept;

	static int OnDataChunkReceivedCallback(nghttp2_session *session,
					       [[maybe_unused]] uint8_t flags,
					       int32_t stream_id,
					       const uint8_t *data,
					       size_t len,
					       [[maybe_unused]] void *user_data) noexcept {
		auto &c = *(ClientConnection *)user_data;
#ifndef NDEBUG
		c.unconsumed += len;
#endif

		auto *request = (Request *)
			nghttp2_session_get_stream_user_data(session, stream_id);
		if (request == nullptr) {
#ifndef NDEBUG
			c.unconsumed -= len;
#endif
			nghttp2_session_consume(session, stream_id, len);
			c.DeferWrite();
			return 0;
		}

		return request->OnDataChunkReceivedCallback(std::as_bytes(std::span{data, len}));
	}

private:
	void Consume(size_t nbytes) noexcept {
		assert(id >= 0);

#ifndef NDEBUG
		assert(connection.unconsumed >= nbytes);
		connection.unconsumed -= nbytes;
#endif

		nghttp2_session_consume(connection.session.get(), id, nbytes);
		DeferWrite();
	}

	void AbortResponseHeaders(std::exception_ptr &&e) noexcept {
		assert(state != State::BODY);
		assert(response_body_control == nullptr);

		auto &_handler = handler;
		Destroy();
		_handler.InvokeError(std::move(e));
	}

	void AbortResponseBody(std::exception_ptr &&e) noexcept {
		assert(state == State::BODY);
		assert(response_body_control != nullptr);

		Consume(response_body_control->GetAvailable());

		auto *rbc = response_body_control;
		response_body_control = nullptr;
		Destroy();
		rbc->DestroyError(std::move(e));
	}

	nghttp2_data_provider MakeRequestDataProvider(UnusedIstreamPtr &&istream) noexcept {
		assert(!request_body);
		assert(istream);

		IstreamDataSourceHandler &h = *this;
		request_body = std::make_unique<IstreamDataSource>(std::move(istream),
								   h);
		return request_body->MakeDataProvider();
	}

	/* virtual methods from class Cancellable */
	void Cancel() noexcept override;

	/* virtual methods from class MultiFifoBufferIstreamHandler */
	void OnFifoBufferIstreamConsumed(size_t nbytes) noexcept override {
		assert(state == State::BODY);
		assert(response_body_control != nullptr);

		Consume(nbytes);
	}

	void OnFifoBufferIstreamClosed() noexcept override {
		assert(state == State::BODY);
		assert(response_body_control != nullptr);
		assert(id >= 0);

		/* TOOD don't bother to send RST if the end of the
		   stream is near */

		nghttp2_submit_rst_stream(connection.session.get(),
					  NGHTTP2_FLAG_NONE,
					  id, NGHTTP2_CANCEL);
		DeferWrite();

		/* the stream is now CLOSING, so libnghttp2 has
		   dropped its reference to #request_body */
		request_body.reset();

		Destroy();
	}

	/* virtual methods from class IstreamDataSourceHandler */
	void OnIstreamDataSourceReady() noexcept override {
		assert(request_body);
		assert(connection.socket);

		nghttp2_session_resume_data(connection.session.get(), id);
		DeferWrite();
	}
};

void
ClientConnection::Request::AbortError(std::exception_ptr &&e) noexcept
{
	switch (state) {
	case State::INITIAL:
		Destroy();
		break;

	case State::HEADERS:
		AbortResponseHeaders(std::move(e));
		break;

	case State::BODY:
		AbortResponseBody(std::move(e));
		break;
	}
}

inline void
ClientConnection::Request::SendRequest(HttpMethod method, const char *uri,
				       StringMap &&headers,
				       UnusedIstreamPtr body) noexcept
{
	assert(state == State::INITIAL);
	assert(id < 0);
	assert(response_body_control == nullptr);

	StaticVector<nghttp2_nv, 256> hdrs;
	hdrs.push_back(MakeNv(":method"sv, http_method_to_string(method)));
	hdrs.push_back(MakeNv(":scheme"sv, "http"sv)); // TODO

	const char *host = headers.Remove(host_header);
	if (host != nullptr)
		hdrs.push_back(MakeNv(":authority"sv, host));

	hdrs.push_back(MakeNv(":path"sv, uri));

	char content_length_buffer[32];
	if (body) {
		if (const auto body_length = body.GetLength();
		    body_length.exhaustive) {
			/* can't use fmt::format_int because it
			   doesn't have a default constructor */
			hdrs.push_back(MakeNv("content-length"sv,
					      FmtUnsafeSV(content_length_buffer,
							  "{}"sv, body_length.length)));
		}
	}

	for (const auto &i : headers) {
		if (hdrs.full()) {
			AbortResponseHeaders(std::make_exception_ptr(std::runtime_error{"Too many request headers"}));
			return;
		}

		hdrs.push_back(MakeNv(i.key, i.value));
	}

	nghttp2_data_provider dp, *dpp = nullptr;
	if (body) {
		dp = MakeRequestDataProvider(std::move(body));
		dpp = &dp;
	}

	id = nghttp2_submit_request(connection.session.get(), nullptr,
				    hdrs.data(), hdrs.size(),
				    dpp,
				    this);
	if (id < 0) {
		AbortResponseHeaders(std::make_exception_ptr(MakeError(id, "nghttp2_submit_request() failed")));
		return;
	}

	state = State::HEADERS;

	DeferWrite();
}

void
ClientConnection::Request::Cancel() noexcept
{
	assert(id >= 0);

	nghttp2_submit_rst_stream(connection.session.get(), NGHTTP2_FLAG_NONE,
				  id, NGHTTP2_CANCEL);
	DeferWrite();

	/* the stream is now CLOSING, so libnghttp2 has dropped its
	   reference to #request_body */
	request_body.reset();

	Destroy();
}

inline int
ClientConnection::Request::OnSpecialHeader(std::string_view name,
					   std::string_view value) noexcept
{
	if (name == ":status"sv) {
		if (value.size() != 3)
			return 0;

		if (std::underlying_type_t<HttpStatus> numeric_status;
		    ParseIntegerTo(value, numeric_status) &&
		    http_status_is_valid(static_cast<HttpStatus>(numeric_status)))
			status = static_cast<HttpStatus>(numeric_status);
	}

	return 0;
}

inline int
ClientConnection::Request::OnHttpHeader(std::string_view name,
					std::string_view value) noexcept
{
	if (value.size() >= MAX_HTTP_HEADER_SIZE) {
		AbortResponseHeaders(std::make_exception_ptr(SocketProtocolError{"Response header is too long"}));
		return 0;
	}

	response_headers.Add(alloc, alloc.DupZ(name), alloc.DupZ(value));
	return 0;
}

inline int
ClientConnection::Request::OnHeaderCallback(std::string_view name,
					    std::string_view value) noexcept
{
	if (!IsReceivingHeaders())
		/* this is a trailer; ignore it */
		return 0;

	total_header_size += name.size() + value.size();
	if (total_header_size > MAX_TOTAL_HTTP_HEADER_SIZE) {
		AbortResponseHeaders(std::make_exception_ptr(SocketProtocolError{"Too many response headers"}));
		return 0;
	}

	if (name.size() < 2)
		return 0;
	else if (name.front() == ':')
		return OnSpecialHeader(name, value);
	else
		return OnHttpHeader(name, value);
}

inline int
ClientConnection::Request::OnDataChunkReceivedCallback(std::span<const std::byte> data) noexcept
{
	// TODO: limit the MultiFifoBuffer size

	if (!response_body_control) {
		Consume(data.size());
		return 0;
	}

	response_body_control->Push(data);
	response_body_control->SubmitBuffer();

	return 0;
}

int
ClientConnection::Request::SubmitResponse(bool has_response_body) noexcept
{
	assert(state == State::HEADERS);
	assert(response_body_control == nullptr);

	if (http_status_is_info(status)) {
		/* this is an interim response (1xx); discard it and
		   wait for the final response (which nghttp2 reports
		   with category NGHTTP2_HCAT_HEADERS) */
		status = HttpStatus::OK;
		response_headers.Clear();
		return 0;
	}

	// TODO close stream if response body is ignored?

	if (has_response_body && !http_status_is_empty(status)) {
		MultiFifoBufferIstreamHandler &fbi_handler = *this;
		response_body_control =
			alloc.New<MultiFifoBufferIstream>(alloc.GetPool(),
							  fbi_handler);
		UnusedIstreamPtr body{response_body_control};

		const char *content_length =
			response_headers.Remove(content_length_header);
		if (content_length != nullptr) {
			/* only digits; strtoull() used to accept a
			   sign and wrap "-1" around to a length of
			   16 EiB */
			if (const auto length = ParseInteger<uint_least64_t>(content_length);
			    length && *length <= MAX_HTTP_BODY_SIZE)
				body = NewIstreamPtr<LengthIstream>(alloc.GetPool(),
								    std::move(body),
								    *length);
		}

		state = State::BODY;

		handler.InvokeResponse(status, std::move(response_headers),
				       std::move(body));
	} else {
		// TODO reset stream if has_response_body?

		auto &_handler = handler;

		/* if there is no response body, destroy this Request
		   object before invoking the handler, just in case
		   the handler destroys the memory pool, freeing this
		   Request; without a response body, it can't give us
		   feedback */
		Destroy();

		_handler.InvokeResponse(status, std::move(response_headers),
					UnusedIstreamPtr{});
	}

	return 0;
}

int
ClientConnection::Request::OnEndDataFrame() noexcept
{
	if (!response_body_control)
		return 0;

	DestroyEof();

	return 0;
}

int
ClientConnection::Request::OnStreamCloseCallback(uint32_t error_code) noexcept
{
	AbortError(std::make_exception_ptr(MakeError(error_code, "Stream closed")));
	return 0;
}

ClientConnection::ClientConnection(std::unique_ptr<FilteredSocket> _socket,
				   ConnectionHandler &_handler)
	:socket(std::move(_socket)),
	 handler(_handler),
	 defer_invoke_idle(socket->GetEventLoop(),
			   BIND_THIS_METHOD(InvokeIdle))
{
	socket->Reinit(write_timeout, *this);

	NgHttp2::Option option;
	nghttp2_option_set_no_auto_window_update(option.get(), true);

	NgHttp2::SessionCallbacks callbacks;
	nghttp2_session_callbacks_set_send_callback(callbacks.get(), SendCallback);
	nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks.get(),
							     OnFrameRecvCallback);
	nghttp2_session_callbacks_set_on_stream_close_callback(callbacks.get(),
							       Request::OnStreamCloseCallback);
	nghttp2_session_callbacks_set_on_header_callback(callbacks.get(),
							 Request::OnHeaderCallback);
	nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks.get(),
								  Request::OnDataChunkReceivedCallback);

	session = NgHttp2::Session::NewClient(callbacks.get(), this,
					      option.get());

	static constexpr nghttp2_settings_entry iv[] = {
		{NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, MAX_CONCURRENT_STREAMS},
		{NGHTTP2_SETTINGS_ENABLE_PUSH, false},
	};

	const auto rv = nghttp2_submit_settings(session.get(), NGHTTP2_FLAG_NONE,
						iv, std::size(iv));
	if (rv != 0)
		throw MakeError(rv, "nghttp2_submit_settings() failed");

	DeferWrite();

	if (!socket->HasUring())
		socket->ScheduleRead();
}

ClientConnection::~ClientConnection() noexcept
{
	/* all requests must be finished/canceled before this object
	   gets destructed */
	assert(requests.empty());
	assert(unconsumed == 0);
}

void
ClientConnection::SendRequest(AllocatorPtr alloc,
			      StopwatchPtr stopwatch,
			      HttpMethod method, const char *uri,
			      StringMap &&headers,
			      UnusedIstreamPtr body,
			      HttpResponseHandler &_handler,
			      CancellablePointer &cancel_ptr) noexcept
{
	if (!uri_path_verify_quick(uri)) [[unlikely]] {
		body.Clear();
		_handler.InvokeError(std::make_exception_ptr(HttpClientError(HttpClientErrorCode::UNSPECIFIED,
									     FmtBuffer<256>("malformed request URI {:?}"sv, uri))));
		return;
	}

	auto *request = alloc.New<Request>(alloc,
					   std::move(stopwatch), *this,
					   _handler, cancel_ptr);
	requests.push_front(*request);
	defer_invoke_idle.Cancel();
	request->SendRequest(method, uri, std::move(headers), std::move(body));
}

void
ClientConnection::DeferWrite() noexcept
{
	socket->DeferWrite();
}

void
ClientConnection::RemoveRequest(Request &request) noexcept
{
	assert(!requests.empty());

	requests.erase(requests.iterator_to(request));

	if (requests.empty()) {
		assert(unconsumed == 0);
		defer_invoke_idle.ScheduleIdle();
	}
}

void
ClientConnection::AbortAllRequests(std::exception_ptr &&e) noexcept
{
	while (!requests.empty())
		requests.front().AbortError(std::exception_ptr{e});
}

void
ClientConnection::SessionTerminated() noexcept
{
	AbortAllRequests(std::make_exception_ptr(SocketProtocolError{"HTTP/2 session terminated"}));

	handler.OnNgHttp2ConnectionClosed();
}

ssize_t
ClientConnection::SendCallback(std::span<const std::byte> src) noexcept
{
	return SendToBuffer(*socket, src);
}

int
ClientConnection::OnFrameRecvCallback(const nghttp2_frame &frame) noexcept
{
	switch (frame.hd.type) {
	case NGHTTP2_HEADERS:
		if (frame.hd.flags & NGHTTP2_FLAG_END_HEADERS) {
			void *stream_data = nghttp2_session_get_stream_user_data(session.get(),
										 frame.hd.stream_id);
			if (stream_data == nullptr)
				return 0;

			auto &request = *(Request *)stream_data;

			if (!request.IsReceivingHeaders())
				/* this is a trailer; the response has
				   been submitted already (and
				   OnHeaderCallback() has ignored this
				   header block), so all we can do is
				   finish the response body */
				return (frame.hd.flags & NGHTTP2_FLAG_END_STREAM) != 0
					? request.OnEndDataFrame()
					: 0;

			return request.SubmitResponse((frame.hd.flags & NGHTTP2_FLAG_END_STREAM) == 0);
		}
		break;

	case NGHTTP2_DATA:
		if (frame.hd.flags & NGHTTP2_FLAG_END_STREAM) {
			void *stream_data = nghttp2_session_get_stream_user_data(session.get(),
										 frame.hd.stream_id);
			if (stream_data == nullptr)
				return 0;

			auto &request = *(Request *)stream_data;
			return request.OnEndDataFrame();
		}

		break;

	case NGHTTP2_SETTINGS:
		for (size_t i = 0; i < frame.settings.niv; ++i)
			if (frame.settings.iv[i].settings_id == NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS)
				max_concurrent_streams = std::min<size_t>(frame.settings.iv[i].value,
									  MAX_CONCURRENT_STREAMS);
		break;

	case NGHTTP2_GOAWAY:
		handler.OnNgHttp2ConnectionGoAway();
		break;

	default:
		break;
	}
	return 0;
}

BufferedResult
ClientConnection::OnBufferedData()
{
	const auto result = ReceiveFromSocketBuffer(session.get(), *socket);

	if (result != BufferedResult::DESTROYED && IsSessionDone(session.get())) {
		SessionTerminated();
		return BufferedResult::DESTROYED;
	}

	return result;
}

bool
ClientConnection::OnBufferedClosed() noexcept
{
	AbortAllRequests(std::make_exception_ptr(SocketClosedPrematurelyError{}));

	handler.OnNgHttp2ConnectionClosed();
	return false;
}

bool
ClientConnection::OnBufferedWrite()
{
	if (!OnSocketWrite(session.get(), *socket))
		return false;

	if (IsSessionDone(session.get())) {
		/* the terminating GOAWAY has been flushed */
		SessionTerminated();
		return false;
	}

	return true;
}

void
ClientConnection::OnBufferedError(std::exception_ptr e) noexcept
{
	AbortAllRequests(std::exception_ptr{e});

	handler.OnNgHttp2ConnectionError(std::move(e));
}

} // namespace NgHttp2
