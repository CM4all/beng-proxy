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
#include "istream/UnusedPtr.hxx"
#include "memory/SlicePool.hxx"
#include "event/SocketEvent.hxx"
#include "event/FineTimerEvent.hxx"
#include "net/SocketPair.hxx"
#include "net/StaticSocketAddress.hxx"
#include "net/UniqueSocketDescriptor.hxx"
#include "pool/UniquePtr.hxx"
#include "util/Cancellable.hxx"
#include "stopwatch.hxx"

#include <nghttp2/nghttp2.h>

#include <gtest/gtest.h>

#include <span>

using std::string_view_literals::operator""sv;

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

	FakeClient(EventLoop &event_loop,
		   UniqueSocketDescriptor &&_socket) noexcept
		:socket(std::move(_socket)),
		 event(event_loop, BIND_THIS_METHOD(OnSocketReady), socket)
	{
		nghttp2_session_callbacks *callbacks;
		nghttp2_session_callbacks_new(&callbacks);
		nghttp2_session_callbacks_set_send_callback(callbacks, SendCallback);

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

	void SendRequest() noexcept {
		const nghttp2_nv nv[] = {
			NgHttp2::MakeNv(":method"sv, "GET"sv),
			NgHttp2::MakeNv(":scheme"sv, "http"sv),
			NgHttp2::MakeNv(":path"sv, "/"sv),
			NgHttp2::MakeNv(":authority"sv, "localhost"sv),
		};

		nghttp2_submit_request(session, nullptr, nv, std::size(nv),
				       nullptr, nullptr);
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
	: HttpServerConnectionHandler, HttpServerRequestHandler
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
	};

private:
	ServerResult &result;

	const Mode mode;

	const StaticSocketAddress address;

	SlicePool request_slice_pool{8192, 256, "Requests"};

	NgHttp2::ServerConnection connection;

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

		case Mode::RESPOND:
			auto [body, control] =
				istream_delayed_new(*request.pool,
						    connection.GetEventLoop());
			control.cancel_ptr = result.response_body_cancel;
			request.SendResponse(HttpStatus::OK, {},
					     std::move(body));
			break;
		}
	}

	/* virtual methods from class HttpServerConnectionHandler */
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
