// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "TestInstance.hxx"
#include "nghttp2/Server.hxx"
#include "nghttp2/Util.hxx"
#include "fs/FilteredSocket.hxx"
#include "http/Headers.hxx"
#include "http/IncomingRequest.hxx"
#include "http/Status.hxx"
#include "http/server/Handler.hxx"
#include "istream/DelayedIstream.hxx"
#include "istream/StringSink.hxx"
#include "istream/UnusedPtr.hxx"
#include "memory/SlicePool.hxx"
#include "event/SocketEvent.hxx"
#include "event/FineTimerEvent.hxx"
#include "net/SocketPair.hxx"
#include "net/StaticSocketAddress.hxx"
#include "net/UniqueSocketDescriptor.hxx"
#include "pool/UniquePtr.hxx"
#include "pool/pool.hxx"
#include "util/Cancellable.hxx"
#include "stopwatch.hxx"

#include <nghttp2/nghttp2.h>

#include <gtest/gtest.h>

#include <optional>
#include <span>

#include <dlfcn.h>

using std::string_view_literals::operator""sv;

/**
 * If set, our nghttp2_submit_response() wrapper fails.
 */
static bool fail_submit_response = false;

/**
 * Overrides the libnghttp2 function so tests can simulate its
 * failure.
 */
extern "C" int
nghttp2_submit_response(nghttp2_session *session, int32_t stream_id,
			const nghttp2_nv *nva, size_t nvlen,
			const nghttp2_data_provider *data_prd)
{
	if (fail_submit_response)
		return NGHTTP2_ERR_NOMEM;

	using F = decltype(&nghttp2_submit_response);
	static const auto next = (F)dlsym(RTLD_NEXT, "nghttp2_submit_response");
	return next(session, stream_id, nva, nvlen, data_prd);
}

namespace {

/**
 * A minimal HTTP/2 client which drives our #NgHttp2::ServerConnection.
 */
class FakeClient {
	const UniqueSocketDescriptor socket;

	nghttp2_session *session;

	SocketEvent event;

public:
	/**
	 * Was the connection closed by the peer?
	 */
	bool eof = false;

	/**
	 * Break the #EventLoop when a stream is closed?
	 */
	bool break_on_stream_close = false;

	/**
	 * The error code of the most recently closed stream.
	 */
	std::optional<uint32_t> stream_close_error;

	FakeClient(EventLoop &event_loop,
		   UniqueSocketDescriptor &&_socket) noexcept
		:socket(std::move(_socket)),
		 event(event_loop, BIND_THIS_METHOD(OnSocketReady), socket)
	{
		nghttp2_session_callbacks *callbacks;
		nghttp2_session_callbacks_new(&callbacks);
		nghttp2_session_callbacks_set_send_callback(callbacks, SendCallback);
		nghttp2_session_callbacks_set_on_stream_close_callback(callbacks, OnStreamCloseCallback);
		nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks, OnFrameRecvCallback);

		nghttp2_session_client_new(&session, callbacks, this);
		nghttp2_session_callbacks_del(callbacks);

		nghttp2_submit_settings(session, NGHTTP2_FLAG_NONE, nullptr, 0);

		event.ScheduleRead();
	}

	~FakeClient() noexcept {
		event.Cancel();
		nghttp2_session_del(session);
	}

	FakeClient(const FakeClient &) = delete;
	FakeClient &operator=(const FakeClient &) = delete;

	/**
	 * @param with_body if true, send a POST request whose body
	 * never ends
	 * @return the stream id
	 */
	int32_t SendRequest(bool with_body=false) noexcept {
		const nghttp2_nv nv[] = {
			NgHttp2::MakeNv(":method"sv, with_body ? "POST"sv : "GET"sv),
			NgHttp2::MakeNv(":scheme"sv, "http"sv),
			NgHttp2::MakeNv(":path"sv, "/"sv),
			NgHttp2::MakeNv(":authority"sv, "localhost"sv),
		};

		const int32_t id = with_body
			? nghttp2_submit_headers(session, NGHTTP2_FLAG_NONE,
						 -1, nullptr,
						 nv, std::size(nv), nullptr)
			: nghttp2_submit_request(session, nullptr,
						 nv, std::size(nv),
						 nullptr, nullptr);
		nghttp2_session_send(session);
		return id;
	}

	/**
	 * Reset the stream, followed by a PING; the PING ACK breaks
	 * the #EventLoop after the server has handled the reset.
	 */
	void ResetStream(int32_t id) noexcept {
		nghttp2_submit_rst_stream(session, NGHTTP2_FLAG_NONE,
					  id, NGHTTP2_CANCEL);
		nghttp2_submit_ping(session, NGHTTP2_FLAG_NONE, nullptr);
		nghttp2_session_send(session);
	}

	/**
	 * Send a SETTINGS frame whose payload length is not a multiple
	 * of 6.  That is a connection error (FRAME_SIZE_ERROR) which
	 * makes libnghttp2 terminate the session on the peer.
	 */
	void SendMalformedFrame() noexcept {
		static constexpr uint8_t frame[]{
			0, 0, 1, /* payload length */
			static_cast<uint8_t>(NGHTTP2_SETTINGS),
			0, /* flags */
			0, 0, 0, 0, /* stream id */
			0, /* payload */
		};

		socket.WriteNoWait(std::as_bytes(std::span{frame}));
	}

private:
	void OnSocketReady(unsigned) noexcept {
		std::byte buffer[16384];

		ssize_t nbytes;
		while ((nbytes = socket.ReadNoWait(buffer)) > 0)
			nghttp2_session_mem_recv(session,
						 (const uint8_t *)buffer,
						 nbytes);

		if (nbytes == 0) {
			eof = true;
			event.Cancel();
			event.GetEventLoop().Break();
			return;
		}

		nghttp2_session_send(session);
	}

	static ssize_t SendCallback(nghttp2_session *, const uint8_t *data,
				    size_t length, int,
				    void *user_data) noexcept {
		auto &c = *(FakeClient *)user_data;

		auto nbytes = c.socket.WriteNoWait({(const std::byte *)data, length});
		if (nbytes < 0)
			return NGHTTP2_ERR_CALLBACK_FAILURE;

		return nbytes;
	}

	static int OnStreamCloseCallback(nghttp2_session *, int32_t,
					 uint32_t error_code,
					 void *user_data) noexcept {
		auto &c = *(FakeClient *)user_data;

		c.stream_close_error = error_code;
		if (c.break_on_stream_close)
			c.event.GetEventLoop().Break();
		return 0;
	}

	static int OnFrameRecvCallback(nghttp2_session *,
				       const nghttp2_frame *frame,
				       void *user_data) noexcept {
		auto &c = *(FakeClient *)user_data;

		if (frame->hd.type == NGHTTP2_PING &&
		    (frame->hd.flags & NGHTTP2_FLAG_ACK) != 0)
			c.event.GetEventLoop().Break();
		return 0;
	}
};

/**
 * Records a Cancel() call and whether the connection was already
 * closed at that point.
 */
struct CancelRecorder final : Cancellable {
	const bool &connection_closed;

	bool canceled = false;

	/**
	 * Only valid if #canceled is set.
	 */
	bool after_connection_closed;

	explicit CancelRecorder(const bool &_connection_closed) noexcept
		:connection_closed(_connection_closed) {}

	void Cancel() noexcept override {
		canceled = true;
		after_connection_closed = connection_closed;
	}
};

class TestServerConnection;

struct ServerResult {
	/**
	 * The connection; it clears this pointer when it destroys
	 * itself.
	 */
	TestServerConnection *connection = nullptr;

	std::exception_ptr connection_error;

	unsigned n_requests = 0;

	unsigned n_stream_resets = 0;

	/**
	 * A value read from request pool memory after
	 * SendResponse() returned.
	 */
	int value_after_response = 0;

	bool connection_closed = false;

	/**
	 * Was the pending request canceled?
	 */
	CancelRecorder request_cancel{connection_closed};

	/**
	 * Was the response body closed?
	 */
	CancelRecorder response_body_cancel{connection_closed};
};

class TestServerConnection final
	: HttpServerConnectionHandler, HttpServerRequestHandler,
	  StringSinkHandler
{
public:
	enum class Mode {
		/**
		 * Hold the request; never generate a response.
		 */
		HOLD,

		/**
		 * Respond right away with a body which never becomes
		 * ready.
		 */
		RESPOND,

		/**
		 * Like #RESPOND, but nghttp2_submit_response() fails.
		 */
		REFUSE,

		/**
		 * Read the request body and respond to its error
		 * (like LbRequest does).
		 */
		BODY,
	};

private:
	ServerResult &result;

	const Mode mode;

	const StaticSocketAddress address;

	SlicePool request_slice_pool{8192, 256, "Requests"};

	NgHttp2::ServerConnection connection;

	IncomingHttpRequest *body_request;

	CancellablePointer body_cancel_ptr;

public:
	TestServerConnection(struct pool &pool, EventLoop &event_loop,
			     UniqueSocketDescriptor &&fd,
			     ServerResult &_result, Mode _mode) noexcept
		:result(_result), mode(_mode), address(fd.GetLocalAddress()),
		 connection(pool,
			    UniquePoolPtr<FilteredSocket>::Make(pool, event_loop,
								std::move(fd),
								FdType::FD_SOCKET),
			    address, address,
			    request_slice_pool, *this, *this)
	{
		result.connection = this;
	}

	/* virtual methods from class HttpServerRequestHandler */
	void HandleHttpRequest(IncomingHttpRequest &request,
			       const StopwatchPtr &,
			       CancellablePointer &cancel_ptr) noexcept override {
		++result.n_requests;

		switch (mode) {
		case Mode::HOLD:
			cancel_ptr = result.request_cancel;
			break;

		case Mode::BODY:
			cancel_ptr = result.request_cancel;
			body_request = &request;
			NewStringSink(*request.pool, std::move(request.body),
				      *this, body_cancel_ptr);
			break;

		case Mode::RESPOND:
		case Mode::REFUSE:
			auto [body, control] =
				istream_delayed_new(*request.pool,
						    connection.GetEventLoop());
			control.cancel_ptr = result.response_body_cancel;

			/* callers keep using objects allocated from
			   the request pool after SendResponse() */
			const int *value = NewFromPool<int>(*request.pool, 42);

			fail_submit_response = mode == Mode::REFUSE;
			request.SendResponse(HttpStatus::OK, {},
					     std::move(body));
			fail_submit_response = false;

			result.value_after_response = *value;
			break;
		}
	}

	/* virtual methods from class StringSinkHandler */
	void OnStringSinkSuccess(std::string &&) noexcept override {
		body_request->SendMessage(HttpStatus::OK, "OK"sv);
	}

	void OnStringSinkError(std::exception_ptr) noexcept override {
		body_request->SendMessage(HttpStatus::BAD_GATEWAY, "Error"sv);
	}

	/* virtual methods from class HttpServerConnectionHandler */
	void OnStreamReset() noexcept override {
		++result.n_stream_resets;
	}

	void HttpConnectionError(std::exception_ptr e) noexcept override {
		result.connection_error = std::move(e);
		result.connection = nullptr;
		delete this;
	}

	void HttpConnectionClosed() noexcept override {
		result.connection_closed = true;
		result.connection = nullptr;
		delete this;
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
 * After libnghttp2 has terminated the session, the connection must be
 * closed, canceling the requests which are still being handled.
 */
TEST(NgHttp2Server, TerminatedSession)
{
	Instance instance;

	auto [client_fd, server_fd] = CreateStreamSocketPairNonBlock();

	ServerResult result;
	new TestServerConnection(instance.root_pool, instance.event_loop,
				 std::move(server_fd), result,
				 TestServerConnection::Mode::HOLD);

	FakeClient client{instance.event_loop, std::move(client_fd)};

	/* both are written to the socket before the event loop runs,
	   so the server receives the request and the protocol error in
	   one call */
	client.SendRequest();
	client.SendMalformedFrame();

	instance.event_loop.Run();

	EXPECT_EQ(result.n_requests, 1u);
	EXPECT_TRUE(result.connection_closed);
	EXPECT_TRUE(result.request_cancel.canceled);
	EXPECT_FALSE(result.connection_error);
	EXPECT_TRUE(client.eof);

	delete result.connection;
}

/**
 * A response which the library discards because the session is being
 * terminated must destroy the request, closing its response body.
 */
TEST(NgHttp2Server, ResponseNotSent)
{
	Instance instance;

	auto [client_fd, server_fd] = CreateStreamSocketPairNonBlock();

	ServerResult result;
	new TestServerConnection(instance.root_pool, instance.event_loop,
				 std::move(server_fd), result,
				 TestServerConnection::Mode::RESPOND);

	FakeClient client{instance.event_loop, std::move(client_fd)};

	/* the response is submitted while the protocol error is still
	   in the socket buffer; the session is terminated before the
	   response HEADERS frame is serialized */
	client.SendRequest();
	client.SendMalformedFrame();

	instance.event_loop.Run();

	EXPECT_EQ(result.n_requests, 1u);
	EXPECT_TRUE(result.response_body_cancel.canceled);

	/* the discarded response destroyed the request; without that,
	   it would stay until the connection is closed */
	EXPECT_FALSE(result.response_body_cancel.after_connection_closed);

	EXPECT_TRUE(result.connection_closed);
	EXPECT_FALSE(result.connection_error);
	EXPECT_TRUE(client.eof);

	delete result.connection;
}

/**
 * If libnghttp2 refuses the response, SendResponse() must not destroy
 * the request synchronously, because the caller may still use the
 * request pool; the stream is reset instead.
 */
TEST(NgHttp2Server, ResponseRefused)
{
	Instance instance;

	auto [client_fd, server_fd] = CreateStreamSocketPairNonBlock();

	ServerResult result;
	new TestServerConnection(instance.root_pool, instance.event_loop,
				 std::move(server_fd), result,
				 TestServerConnection::Mode::REFUSE);

	FakeClient client{instance.event_loop, std::move(client_fd)};
	client.break_on_stream_close = true;

	client.SendRequest();

	instance.event_loop.Run();

	EXPECT_EQ(result.n_requests, 1u);
	EXPECT_EQ(result.value_after_response, 42);

	EXPECT_EQ(client.stream_close_error, NGHTTP2_INTERNAL_ERROR);

	/* a reset by the server does not count */
	EXPECT_EQ(result.n_stream_resets, 0u);

	/* the request was destroyed when the stream was closed, not
	   only together with the connection */
	EXPECT_TRUE(result.response_body_cancel.canceled);
	EXPECT_FALSE(result.connection_closed);
	EXPECT_FALSE(client.eof);

	delete result.connection;
}

/**
 * A stream reset by the client before a response was submitted is
 * reported to the handler.
 */
TEST(NgHttp2Server, StreamReset)
{
	Instance instance;

	auto [client_fd, server_fd] = CreateStreamSocketPairNonBlock();

	ServerResult result;
	new TestServerConnection(instance.root_pool, instance.event_loop,
				 std::move(server_fd), result,
				 TestServerConnection::Mode::HOLD);

	FakeClient client{instance.event_loop, std::move(client_fd)};
	client.ResetStream(client.SendRequest());

	instance.event_loop.Run();

	EXPECT_EQ(result.n_requests, 1u);
	EXPECT_TRUE(result.request_cancel.canceled);
	EXPECT_EQ(result.n_stream_resets, 1u);
	EXPECT_FALSE(result.connection_closed);

	delete result.connection;
}

/**
 * A reset of a request with an unfinished body is reported to the
 * handler exactly once, even though the request handler sees only a
 * request body error and responds to it instead of being canceled.
 */
TEST(NgHttp2Server, StreamResetWithBody)
{
	Instance instance;

	auto [client_fd, server_fd] = CreateStreamSocketPairNonBlock();

	ServerResult result;
	new TestServerConnection(instance.root_pool, instance.event_loop,
				 std::move(server_fd), result,
				 TestServerConnection::Mode::BODY);

	FakeClient client{instance.event_loop, std::move(client_fd)};
	client.ResetStream(client.SendRequest(true));

	instance.event_loop.Run();

	EXPECT_EQ(result.n_requests, 1u);
	EXPECT_FALSE(result.request_cancel.canceled);
	EXPECT_EQ(result.n_stream_resets, 1u);
	EXPECT_FALSE(result.connection_closed);

	delete result.connection;
}
