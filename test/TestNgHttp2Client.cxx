// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "TestInstance.hxx"
#include "RecordingHttpResponseHandler.hxx"
#include "nghttp2/Client.hxx"
#include "nghttp2/Util.hxx"
#include "fs/FilteredSocket.hxx"
#include "http/Method.hxx"
#include "istream/Sink.hxx"
#include "istream/UnusedPtr.hxx"
#include "istream/istream_string.hxx"
#include "pool/Ptr.hxx"
#include "event/SocketEvent.hxx"
#include "event/FineTimerEvent.hxx"
#include "net/SocketPair.hxx"
#include "net/UniqueSocketDescriptor.hxx"
#include "pool/pool.hxx"
#include "util/Cancellable.hxx"
#include "AllocatorPtr.hxx"
#include "stopwatch.hxx"
#include "strmap.hxx"

#include <nghttp2/nghttp2.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>

using std::string_view_literals::operator""sv;

namespace {

static constexpr auto response_body = "hello"sv;

static constexpr uint32_t server_max_concurrent_streams = 4;

/**
 * A minimal HTTP/2 server which answers every request with a
 * canned response.  It exists because our own #NgHttp2::ServerConnection
 * cannot generate the response variants this test needs.
 */
class FakeServer final {
public:
	enum class Mode {
		/**
		 * "200 OK" with a body, followed by a trailer HEADERS
		 * frame.
		 */
		TRAILER,

		/**
		 * "100 Continue" followed by the final "200 OK".
		 */
		INFORMATIONAL,

		/**
		 * "200 OK" with a body, followed by RST_STREAM.
		 */
		RST_AFTER_BODY,

		/**
		 * "200 OK" with a body, then the connection is closed.
		 */
		CLOSE_AFTER_BODY,

		/**
		 * "200 OK" with a "content-length" header which is
		 * larger than the body that follows.
		 */
		CONTENT_LENGTH_TOO_LARGE,

		/**
		 * "200 OK" with a "content-length" header which is
		 * smaller than the body that follows.
		 */
		CONTENT_LENGTH_TOO_SMALL,

		/**
		 * A header which is too long; the stream is left
		 * open.
		 */
		LONG_HEADER,

		/**
		 * "204 No Content" without END_STREAM; the stream is
		 * left open.
		 */
		NO_CONTENT_OPEN,
	};

private:
	const UniqueSocketDescriptor socket;

	Mode mode;

	nghttp2_session *session;

	SocketEvent event;

	/**
	 * Shut down the socket after the current send?
	 */
	bool shutdown_pending = false;

public:
	/**
	 * The number of request HEADERS frames received.
	 */
	unsigned n_requests = 0;

	/**
	 * The number of RST_STREAM frames received.
	 */
	unsigned n_resets = 0;

	FakeServer(EventLoop &event_loop, UniqueSocketDescriptor &&_socket,
		   Mode _mode) noexcept
		:socket(std::move(_socket)), mode(_mode),
		 event(event_loop, BIND_THIS_METHOD(OnSocketReady), socket)
	{
		nghttp2_session_callbacks *callbacks;
		nghttp2_session_callbacks_new(&callbacks);
		nghttp2_session_callbacks_set_send_callback(callbacks, SendCallback);
		nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks,
								     OnFrameRecvCallback);
		nghttp2_session_callbacks_set_on_frame_send_callback(callbacks,
								     OnFrameSendCallback);

		nghttp2_session_server_new(&session, callbacks, this);
		nghttp2_session_callbacks_del(callbacks);

		static constexpr nghttp2_settings_entry iv[] = {
			{NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, server_max_concurrent_streams},
		};

		nghttp2_submit_settings(session, NGHTTP2_FLAG_NONE,
					iv, std::size(iv));
		nghttp2_session_send(session);

		event.ScheduleRead();
	}

	~FakeServer() noexcept {
		event.Cancel();
		nghttp2_session_del(session);
	}

	FakeServer(const FakeServer &) = delete;
	FakeServer &operator=(const FakeServer &) = delete;

	void SetMode(Mode _mode) noexcept {
		mode = _mode;
	}

private:
	void SubmitResponse(int32_t stream_id) noexcept {
		switch (mode) {
		case Mode::TRAILER:
		case Mode::RST_AFTER_BODY:
		case Mode::CLOSE_AFTER_BODY:
			{
				const nghttp2_nv nv[] = {
					NgHttp2::MakeNv(":status"sv, "200"sv),
				};

				nghttp2_data_provider dp{};
				dp.read_callback = ReadCallback;

				nghttp2_submit_response(session, stream_id,
							nv, std::size(nv), &dp);
			}

			break;

		case Mode::CONTENT_LENGTH_TOO_LARGE:
		case Mode::CONTENT_LENGTH_TOO_SMALL:
			{
				const nghttp2_nv nv[] = {
					NgHttp2::MakeNv(":status"sv, "200"sv),
					NgHttp2::MakeNv("content-length"sv,
							mode == Mode::CONTENT_LENGTH_TOO_LARGE
							? "1024"sv
							: "3"sv),
				};

				nghttp2_data_provider dp{};
				dp.read_callback = ReadCallback;

				nghttp2_submit_response(session, stream_id,
							nv, std::size(nv), &dp);
			}

			break;

		case Mode::INFORMATIONAL:
			{
				const nghttp2_nv informational[] = {
					NgHttp2::MakeNv(":status"sv, "100"sv),
				};

				nghttp2_submit_headers(session, NGHTTP2_FLAG_NONE,
						       stream_id, nullptr,
						       informational,
						       std::size(informational),
						       nullptr);

				const nghttp2_nv final_[] = {
					NgHttp2::MakeNv(":status"sv, "200"sv),
					NgHttp2::MakeNv("x-final"sv, "yes"sv),
				};

				nghttp2_submit_response(session, stream_id,
							final_, std::size(final_),
							nullptr);
			}

			break;

		case Mode::LONG_HEADER:
			{
				const std::string long_value(8192, 'x');
				const nghttp2_nv nv[] = {
					NgHttp2::MakeNv(":status"sv, "200"sv),
					NgHttp2::MakeNv("x-long"sv, long_value),
				};

				nghttp2_submit_headers(session, NGHTTP2_FLAG_NONE,
						       stream_id, nullptr,
						       nv, std::size(nv),
						       nullptr);
			}

			break;

		case Mode::NO_CONTENT_OPEN:
			{
				const nghttp2_nv nv[] = {
					NgHttp2::MakeNv(":status"sv, "204"sv),
				};

				nghttp2_submit_headers(session, NGHTTP2_FLAG_NONE,
						       stream_id, nullptr,
						       nv, std::size(nv),
						       nullptr);
			}

			break;
		}
	}

	int OnFrameRecv(const nghttp2_frame &frame) noexcept {
		if (frame.hd.type == NGHTTP2_HEADERS &&
		    frame.headers.cat == NGHTTP2_HCAT_REQUEST)
			++n_requests;

		if (frame.hd.type == NGHTTP2_RST_STREAM)
			++n_resets;

		if (frame.hd.type == NGHTTP2_HEADERS &&
		    frame.headers.cat == NGHTTP2_HCAT_REQUEST &&
		    (frame.hd.flags & NGHTTP2_FLAG_END_STREAM) != 0)
			SubmitResponse(frame.hd.stream_id);

		return 0;
	}

	void OnSocketReady(unsigned) noexcept {
		std::byte buffer[16384];

		ssize_t nbytes;
		while ((nbytes = socket.ReadNoWait(buffer)) > 0)
			nghttp2_session_mem_recv(session,
						 (const uint8_t *)buffer,
						 nbytes);

		nghttp2_session_send(session);

		if (shutdown_pending) {
			shutdown_pending = false;
			socket.ShutdownWrite();
		}
	}

	static ssize_t SendCallback(nghttp2_session *, const uint8_t *data,
				    size_t length, int,
				    void *user_data) noexcept {
		auto &s = *(FakeServer *)user_data;

		auto nbytes = s.socket.WriteNoWait({(const std::byte *)data, length});
		if (nbytes < 0)
			return NGHTTP2_ERR_CALLBACK_FAILURE;

		return nbytes;
	}

	static int OnFrameRecvCallback(nghttp2_session *,
				       const nghttp2_frame *frame,
				       void *user_data) noexcept {
		auto &s = *(FakeServer *)user_data;
		return s.OnFrameRecv(*frame);
	}

	/**
	 * Abort the stream after the DATA frame has been sent, so the
	 * client has a response body when the error arrives.
	 */
	static int OnFrameSendCallback(nghttp2_session *session,
				       const nghttp2_frame *frame,
				       void *user_data) noexcept {
		auto &s = *(FakeServer *)user_data;

		if (frame->hd.type != NGHTTP2_DATA)
			return 0;

		switch (s.mode) {
		case Mode::TRAILER:
		case Mode::INFORMATIONAL:
		case Mode::CONTENT_LENGTH_TOO_LARGE:
		case Mode::CONTENT_LENGTH_TOO_SMALL:
		case Mode::LONG_HEADER:
		case Mode::NO_CONTENT_OPEN:
			break;

		case Mode::RST_AFTER_BODY:
			nghttp2_submit_rst_stream(session, NGHTTP2_FLAG_NONE,
						  frame->hd.stream_id,
						  NGHTTP2_INTERNAL_ERROR);
			break;

		case Mode::CLOSE_AFTER_BODY:
			s.shutdown_pending = true;
			break;
		}

		return 0;
	}

	static ssize_t ReadCallback(nghttp2_session *session, int32_t stream_id,
				    uint8_t *buf, size_t length,
				    uint32_t *data_flags,
				    nghttp2_data_source *,
				    void *user_data) noexcept {
		auto &s = *(FakeServer *)user_data;

		if (length < response_body.size())
			return NGHTTP2_ERR_CALLBACK_FAILURE;

		std::copy(response_body.begin(), response_body.end(),
			  (char *)buf);

		*data_flags = NGHTTP2_DATA_FLAG_EOF;

		if (s.mode != Mode::CONTENT_LENGTH_TOO_LARGE &&
		    s.mode != Mode::CONTENT_LENGTH_TOO_SMALL)
			/* NO_END_STREAM because the stream is
			   terminated by the trailer HEADERS frame, by
			   RST_STREAM or by closing the connection */
			*data_flags |= NGHTTP2_DATA_FLAG_NO_END_STREAM;

		if (s.mode == Mode::TRAILER) {
			const nghttp2_nv nv[] = {
				NgHttp2::MakeNv("x-trailer"sv, "foo"sv),
			};

			nghttp2_submit_trailer(session, stream_id,
					       nv, std::size(nv));
		}

		return response_body.size();
	}
};

class MyConnectionHandler final : public NgHttp2::ConnectionHandler {
public:
	std::exception_ptr error;
	bool closed = false;

	void OnNgHttp2ConnectionError(std::exception_ptr &&e) noexcept override {
		error = std::move(e);
	}

	void OnNgHttp2ConnectionClosed() noexcept override {
		closed = true;
	}
};

/**
 * Destroys the #ClientConnection when it is closed, like
 * NgHttp2::Stock::Item does; #BufferedSocket requires its handler to
 * do that.
 */
class OwningConnectionHandler final : public NgHttp2::ConnectionHandler {
public:
	std::unique_ptr<NgHttp2::ClientConnection> connection;

	std::exception_ptr error;
	bool closed = false;

	void OnNgHttp2ConnectionError(std::exception_ptr &&e) noexcept override {
		error = std::move(e);
		connection.reset();
	}

	void OnNgHttp2ConnectionClosed() noexcept override {
		closed = true;
		connection.reset();
	}
};

/**
 * Counts the number of OnHttpResponse() invocations; invoking it more
 * than once is a bug.
 */
struct CountingHttpResponseHandler final : RecordingHttpResponseHandler {
	unsigned n_responses = 0;

	using RecordingHttpResponseHandler::RecordingHttpResponseHandler;

	void OnHttpResponse(HttpStatus _status, StringMap &&_headers,
			    UnusedIstreamPtr _body) noexcept override {
		++n_responses;
		RecordingHttpResponseHandler::OnHttpResponse(_status,
							     std::move(_headers),
							     std::move(_body));
	}
};

/**
 * Releases its pool reference as soon as the response body has
 * arrived, so that the response body #Istream holds the last one;
 * destroying that #Istream then frees the memory which contains the
 * request.  This is what the #HttpCache pass-through does.
 */
class PoolReleasingResponseHandler final
	: public HttpResponseHandler, IstreamSink
{
	PoolPtr pool;

	EventLoop &event_loop;

public:
	std::exception_ptr error, body_error;
	bool have_response = false, body_eof = false;

	PoolReleasingResponseHandler(struct pool &parent_pool,
				     EventLoop &_event_loop) noexcept
		:pool(pool_new_libc(&parent_pool, "request")),
		 event_loop(_event_loop) {}

	struct pool &GetPool() const noexcept {
		return *pool;
	}

	/* virtual methods from class HttpResponseHandler */
	void OnHttpResponse(HttpStatus, StringMap &&,
			    UnusedIstreamPtr _body) noexcept override {
		have_response = true;

		if (_body)
			SetInput(std::move(_body));

		pool.reset();
	}

	void OnHttpError(std::exception_ptr _error) noexcept override {
		error = std::move(_error);
		pool.reset();
		event_loop.Break();
	}

	/* virtual methods from class IstreamHandler */
	std::size_t OnData(std::span<const std::byte>) noexcept override {
		/* leave the data in the buffer, so the abort has to
		   account for it */
		return 0;
	}

	void OnEof() noexcept override {
		ClearInput();
		body_eof = true;
		event_loop.Break();
	}

	void OnError(std::exception_ptr &&_error) noexcept override {
		ClearInput();
		body_error = std::move(_error);
		event_loop.Break();
	}
};

struct Instance : TestInstance {
	/**
	 * Break the #EventLoop if the test does not finish, so a
	 * failure does not hang the test suite.
	 */
	FineTimerEvent timeout{event_loop, BIND_THIS_METHOD(OnTimeout)};

	Instance() noexcept {
		timeout.Schedule(std::chrono::seconds{10});
	}

	void OnTimeout() noexcept {
		event_loop.Break();
	}
};

} // anonymous namespace

/**
 * A response which is terminated by a trailer HEADERS frame must be
 * delivered to the #HttpResponseHandler exactly once.
 */
TEST(NgHttp2Client, Trailer)
{
	Instance instance;

	auto [client_fd, server_fd] = CreateStreamSocketPairNonBlock();

	FakeServer server{instance.event_loop, std::move(server_fd),
			  FakeServer::Mode::TRAILER};

	MyConnectionHandler connection_handler;
	NgHttp2::ClientConnection connection{
		std::make_unique<FilteredSocket>(instance.event_loop,
						 std::move(client_fd),
						 FdType::FD_SOCKET),
		connection_handler,
	};

	CountingHttpResponseHandler handler{instance.root_pool,
					    instance.event_loop};
	const AllocatorPtr alloc{handler.pool};

	StringMap request_headers;
	request_headers.Add(alloc, "host", "localhost");

	CancellablePointer cancel_ptr;
	connection.SendRequest(alloc, nullptr,
			       HttpMethod::GET, "/",
			       std::move(request_headers), {},
			       handler, cancel_ptr);

	instance.event_loop.Run();

	EXPECT_EQ(handler.n_responses, 1u);
	EXPECT_EQ(handler.state, RecordingHttpResponseHandler::State::END);
	EXPECT_EQ(handler.status, HttpStatus::OK);
	EXPECT_EQ(handler.body, response_body);
	EXPECT_FALSE(handler.error);
}

/**
 * The final response after a "100 Continue" must be delivered, not the
 * informational one.  nghttp2 reports that final response with category
 * NGHTTP2_HCAT_HEADERS, i.e. the same category as a trailer.
 */
TEST(NgHttp2Client, InformationalResponse)
{
	Instance instance;

	auto [client_fd, server_fd] = CreateStreamSocketPairNonBlock();

	FakeServer server{instance.event_loop, std::move(server_fd),
			  FakeServer::Mode::INFORMATIONAL};

	MyConnectionHandler connection_handler;
	NgHttp2::ClientConnection connection{
		std::make_unique<FilteredSocket>(instance.event_loop,
						 std::move(client_fd),
						 FdType::FD_SOCKET),
		connection_handler,
	};

	CountingHttpResponseHandler handler{instance.root_pool,
					    instance.event_loop};
	const AllocatorPtr alloc{handler.pool};

	StringMap request_headers;
	request_headers.Add(alloc, "host", "localhost");

	CancellablePointer cancel_ptr;
	connection.SendRequest(alloc, nullptr,
			       HttpMethod::GET, "/",
			       std::move(request_headers), {},
			       handler, cancel_ptr);

	instance.event_loop.Run();

	EXPECT_EQ(handler.n_responses, 1u);
	EXPECT_EQ(handler.status, HttpStatus::OK);
	EXPECT_EQ(handler.headers.count("x-final"), 1u);
	EXPECT_FALSE(handler.error);
}

/**
 * The server declares a "content-length" which does not match the
 * response body it really sends.
 */
static void
RunContentLengthMismatch(FakeServer::Mode mode,
			 CountingHttpResponseHandler &handler,
			 Instance &instance)
{
	auto [client_fd, server_fd] = CreateStreamSocketPairNonBlock();

	FakeServer server{instance.event_loop, std::move(server_fd), mode};

	/* libnghttp2 may terminate the whole session, and then the
	   connection gets closed */
	OwningConnectionHandler connection_handler;
	connection_handler.connection =
		std::make_unique<NgHttp2::ClientConnection>(
			std::make_unique<FilteredSocket>(instance.event_loop,
							 std::move(client_fd),
							 FdType::FD_SOCKET),
			connection_handler);

	const AllocatorPtr alloc{handler.pool};

	StringMap request_headers;
	request_headers.Add(alloc, "host", "localhost");

	CancellablePointer cancel_ptr;
	connection_handler.connection->SendRequest(alloc, nullptr,
						   HttpMethod::GET, "/",
						   std::move(request_headers), {},
						   handler, cancel_ptr);

	instance.event_loop.Run();
}

TEST(NgHttp2Client, ContentLengthTooLarge)
{
	Instance instance;
	CountingHttpResponseHandler handler{instance.root_pool,
					    instance.event_loop};

	RunContentLengthMismatch(FakeServer::Mode::CONTENT_LENGTH_TOO_LARGE,
				 handler, instance);

	EXPECT_EQ(handler.status, HttpStatus::OK);
	EXPECT_EQ(handler.state, RecordingHttpResponseHandler::State::BODY_ERROR);
	EXPECT_TRUE(handler.error);
}

TEST(NgHttp2Client, ContentLengthTooSmall)
{
	Instance instance;
	CountingHttpResponseHandler handler{instance.root_pool,
					    instance.event_loop};

	RunContentLengthMismatch(FakeServer::Mode::CONTENT_LENGTH_TOO_SMALL,
				 handler, instance);

	EXPECT_EQ(handler.status, HttpStatus::OK);
	EXPECT_EQ(handler.state, RecordingHttpResponseHandler::State::BODY_ERROR);
	EXPECT_TRUE(handler.error);
}

/**
 * A request URI which the HTTP/1.1 client would reject must fail
 * without opening a stream.
 */
TEST(NgHttp2Client, MalformedUri)
{
	Instance instance;

	auto [client_fd, server_fd] = CreateStreamSocketPairNonBlock();

	FakeServer server{instance.event_loop, std::move(server_fd),
			  FakeServer::Mode::TRAILER};

	MyConnectionHandler connection_handler;
	NgHttp2::ClientConnection connection{
		std::make_unique<FilteredSocket>(instance.event_loop,
						 std::move(client_fd),
						 FdType::FD_SOCKET),
		connection_handler,
	};

	for (const char *uri : {"/foo bar", "/foo\r\nx-foo: bar", "/\xc3\xa4", "foo"}) {
		CountingHttpResponseHandler handler{instance.root_pool,
						    instance.event_loop};
		const AllocatorPtr alloc{handler.pool};

		StringMap request_headers;
		request_headers.Add(alloc, "host", "localhost");

		CancellablePointer cancel_ptr;
		connection.SendRequest(alloc, nullptr,
				       HttpMethod::POST, uri,
				       std::move(request_headers),
				       istream_string_new(*handler.pool, "body"),
				       handler, cancel_ptr);

		EXPECT_EQ(handler.state, RecordingHttpResponseHandler::State::ERROR);
		EXPECT_TRUE(handler.error);
		EXPECT_EQ(handler.n_responses, 0u);
	}

	/* the connection is still usable */

	CountingHttpResponseHandler handler{instance.root_pool,
					    instance.event_loop};
	const AllocatorPtr alloc{handler.pool};

	StringMap request_headers;
	request_headers.Add(alloc, "host", "localhost");

	CancellablePointer cancel_ptr;
	connection.SendRequest(alloc, nullptr,
			       HttpMethod::GET, "/",
			       std::move(request_headers), {},
			       handler, cancel_ptr);

	instance.event_loop.Run();

	EXPECT_EQ(handler.n_responses, 1u);
	EXPECT_EQ(handler.status, HttpStatus::OK);
	EXPECT_EQ(server.n_requests, 1u);
}

/**
 * The stream is aborted while the response body is being received.
 * The request must be destroyed before the error is delivered,
 * because delivering it frees the pool which contains the request.
 */
static void
TestAbortDuringResponseBody(FakeServer::Mode mode)
{
	Instance instance;

	auto [client_fd, server_fd] = CreateStreamSocketPairNonBlock();

	FakeServer server{instance.event_loop, std::move(server_fd), mode};

	OwningConnectionHandler connection_handler;
	connection_handler.connection =
		std::make_unique<NgHttp2::ClientConnection>(
			std::make_unique<FilteredSocket>(instance.event_loop,
							 std::move(client_fd),
							 FdType::FD_SOCKET),
			connection_handler);

	PoolReleasingResponseHandler handler{instance.root_pool,
					     instance.event_loop};

	{
		const AllocatorPtr alloc{handler.GetPool()};

		StringMap request_headers;
		request_headers.Add(alloc, "host", "localhost");

		CancellablePointer cancel_ptr;
		connection_handler.connection->SendRequest(alloc, nullptr,
							   HttpMethod::GET, "/",
							   std::move(request_headers), {},
							   handler, cancel_ptr);
	}

	instance.event_loop.Run();

	EXPECT_TRUE(handler.have_response);
	EXPECT_FALSE(handler.error);
	EXPECT_TRUE(handler.body_error);
	EXPECT_FALSE(handler.body_eof);
}

TEST(NgHttp2Client, ResetDuringResponseBody)
{
	TestAbortDuringResponseBody(FakeServer::Mode::RST_AFTER_BODY);
}

TEST(NgHttp2Client, CloseDuringResponseBody)
{
	TestAbortDuringResponseBody(FakeServer::Mode::CLOSE_AFTER_BODY);
}

/**
 * The server leaves the stream open after a response which the
 * client does not want to read further.  The client must reset the
 * stream, or else the server's concurrency limit gets exhausted.
 */
static void
TestResetAbandonedStream(FakeServer::Mode mode,
			 RecordingHttpResponseHandler::State expected_state)
{
	Instance instance;

	auto [client_fd, server_fd] = CreateStreamSocketPairNonBlock();

	FakeServer server{instance.event_loop, std::move(server_fd), mode};

	MyConnectionHandler connection_handler;
	NgHttp2::ClientConnection connection{
		std::make_unique<FilteredSocket>(instance.event_loop,
						 std::move(client_fd),
						 FdType::FD_SOCKET),
		connection_handler,
	};

	static constexpr unsigned n = 2 * server_max_concurrent_streams;

	for (unsigned i = 0; i < n; ++i) {
		CountingHttpResponseHandler handler{instance.root_pool,
						    instance.event_loop};
		const AllocatorPtr alloc{handler.pool};

		StringMap request_headers;
		request_headers.Add(alloc, "host", "localhost");

		CancellablePointer cancel_ptr;
		connection.SendRequest(alloc, nullptr,
				       HttpMethod::GET, "/",
				       std::move(request_headers), {},
				       handler, cancel_ptr);

		instance.event_loop.Run();

		ASSERT_EQ(handler.state, expected_state);
	}

	/* the connection is still usable */

	server.SetMode(FakeServer::Mode::TRAILER);

	CountingHttpResponseHandler handler{instance.root_pool,
					    instance.event_loop};
	const AllocatorPtr alloc{handler.pool};

	StringMap request_headers;
	request_headers.Add(alloc, "host", "localhost");

	CancellablePointer cancel_ptr;
	connection.SendRequest(alloc, nullptr,
			       HttpMethod::GET, "/",
			       std::move(request_headers), {},
			       handler, cancel_ptr);

	instance.event_loop.Run();

	EXPECT_EQ(handler.n_responses, 1u);
	EXPECT_EQ(handler.state, RecordingHttpResponseHandler::State::END);
	EXPECT_EQ(server.n_requests, n + 1);
	EXPECT_EQ(server.n_resets, n);
}

TEST(NgHttp2Client, ResetAfterLongHeader)
{
	TestResetAbandonedStream(FakeServer::Mode::LONG_HEADER,
				 RecordingHttpResponseHandler::State::ERROR);
}

TEST(NgHttp2Client, ResetAfterNoContent)
{
	TestResetAbandonedStream(FakeServer::Mode::NO_CONTENT_OPEN,
				 RecordingHttpResponseHandler::State::NO_BODY);
}
