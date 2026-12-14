// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "TestInstance.hxx"
#include "NullSocketFilterFactory.hxx"
#include "NopThreadSocketFilterFactory.hxx"
#include "NopSocketFilterFactory.hxx"
#include "http/server/Public.hxx"
#include "http/server/Handler.hxx"
#include "http/IncomingRequest.hxx"
#include "http/Client.hxx"
#include "http/Headers.hxx"
#include "http/Method.hxx"
#include "http/ResponseHandler.hxx"
#include "lease.hxx"
#include "pool/pool.hxx"
#include "pool/Holder.hxx"
#include "pool/SharedPtr.hxx"
#include "pool/UniquePtr.hxx"
#include "istream/UnusedPtr.hxx"
#include "istream/UnusedHoldPtr.hxx"
#include "istream/ApproveIstream.hxx"
#include "istream/BlockIstream.hxx"
#include "istream/ConcatIstream.hxx"
#include "istream/DelayedIstream.hxx"
#include "istream/InjectIstream.hxx"
#include "istream/HeadIstream.hxx"
#include "istream/LaterIstream.hxx"
#include "istream/BlockIstream.hxx"
#include "istream/ZeroIstream.hxx"
#include "istream/istream_string.hxx"
#include "istream/New.hxx"
#include "istream/NoBucketIstream.hxx"
#include "istream/NoLengthIstream.hxx"
#include "istream/NullSink.hxx"
#include "istream/StringSink.hxx"
#include "memory/GrowingBuffer.hxx"
#include "memory/SinkGrowingBuffer.hxx"
#include "memory/SlicePool.hxx"
#include "memory/istream_gb.hxx"
#include "fs/FilteredSocket.hxx"
#include "fs/Lease.hxx"
#include "event/FineTimerEvent.hxx"
#include "net/SocketPair.hxx"
#include "net/UniqueSocketDescriptor.hxx"
#include "system/Error.hxx"
#include "util/Cancellable.hxx"
#include "util/Exception.hxx"
#include "util/IterableSplitString.hxx"
#include "util/PrintException.hxx"
#include "util/StringCompare.hxx"
#include "stopwatch.hxx"

#include <gtest/gtest.h>

#include <functional>
#include <optional>
#include <utility> // for std::unreachable()

#include <stdio.h>
#include <stdlib.h>

using std::string_view_literals::operator""sv;

class RawClient final : BufferedSocketHandler {
	static constexpr Event::Duration TIMEOUT = std::chrono::minutes{2};

	EventLoop &event_loop;

	FilteredSocketLease socket;

	std::string response;

	std::exception_ptr error;

public:
	RawClient(FilteredSocket &_socket, Lease &lease) noexcept
		:event_loop(_socket.GetEventLoop()),
		 socket(_socket, lease, TIMEOUT, *this)
	{
		socket.ScheduleRead();
	}

	~RawClient() noexcept {
		if (!socket.IsReleased())
			socket.Release(false, PutAction::DESTROY);
	}

	void Write(std::span<const std::byte> src) {
		const auto nbytes = socket.Write(src);
		if (nbytes < 0)
			throw MakeErrno("Failed to send request");

		if (static_cast<std::size_t>(nbytes) < src.size())
			throw std::runtime_error{"Short send"};
	}

	std::string_view GetResponse() const {
		if (error)
			std::rethrow_exception(error);

		return response;
	}

	void SkipResponse(std::size_t n) noexcept {
		assert(!error);
		assert(response.size() >= n);

		response.erase(0, n);
	}

	bool SkipResponse(std::string_view needle) {
		if (error)
			std::rethrow_exception(error);

		if (!GetResponse().starts_with(needle))
			return false;

		SkipResponse(needle.size());
		return true;
	}

	std::string TakeResponse() {
		if (error)
			std::rethrow_exception(error);

		return std::move(response);
	}

	void ReleaseSocket(bool preserve, PutAction action) noexcept {
		socket.Release(preserve, action);
	}

private:
	/* virtual methods from class BufferedSocketHandler */
	BufferedResult OnBufferedData() override {
		const auto r = socket.ReadBuffer();
		response.append(ToStringView(r));
		socket.DisposeConsumed(r.size());
		event_loop.Break();
		return BufferedResult::OK;
	}

	bool OnBufferedClosed() noexcept override {
		socket.Close();
		event_loop.Break();
		return true;
	}

	bool OnBufferedWrite() override {
		return true;
	}

	void OnBufferedError(std::exception_ptr e) noexcept override {
		error = std::move(e);
		event_loop.Break();
	}
};

class Server final
	: PoolHolder,
	  HttpServerConnectionHandler, HttpServerRequestHandler,
	  Lease, BufferedSocketHandler
{
	SlicePool request_slice_pool{8192, 256, "Requests"};

	HttpServerConnection *connection = nullptr;

	std::function<void(IncomingHttpRequest &request,
			   CancellablePointer &cancel_ptr)> request_handler;

	FilteredSocket client_fs;

	bool has_filter;

	bool client_fs_released = false;

	bool break_closed = false;

public:
	Server(struct pool &_pool, EventLoop &event_loop,
	       SocketFilterFactory &factory);

	~Server() noexcept {
		CloseClientSocket();
		CheckCloseConnection();
	}

	bool HasFilter() const noexcept {
		return has_filter;
	}

	using PoolHolder::GetPool;

	auto &GetEventLoop() noexcept {
		return client_fs.GetEventLoop();
	}

	void SetRequestHandler(std::invocable<IncomingHttpRequest &, CancellablePointer &> auto handler) noexcept {
		request_handler = std::move(handler);
	}

	void CloseConnection() noexcept {
		http_server_connection_close(connection);
		connection = nullptr;
	}

	void CheckCloseConnection() noexcept {
		if (connection != nullptr)
			CloseConnection();
	}

	std::unique_ptr<RawClient> MakeRawClient() noexcept {
		Lease &lease = *this;
		return std::make_unique<RawClient>(client_fs, lease);
	}

	void SendRequest(HttpMethod method, const char *uri,
			 const StringMap &headers,
			 UnusedIstreamPtr body, bool expect_100,
			 HttpResponseHandler &handler,
			 CancellablePointer &cancel_ptr) noexcept {
		http_client_request(*pool, nullptr, client_fs, *this,
				    "foo",
				    method, uri, headers, {},
				    std::move(body), expect_100,
				    handler, cancel_ptr);
	}

	void CloseClientSocket() noexcept {
		if (client_fs.IsValid()) {
			if (client_fs.IsConnected())
				client_fs.Close();
			client_fs.Destroy();
		}
	}

	void WaitClosed() {
		if (connection == nullptr)
			return;

		break_closed = true;
		GetEventLoop().Run();
		break_closed = false;

		ASSERT_EQ(connection, nullptr);
	}

private:
	/* virtual methods from class HttpServerConnectionHandler */
	void HandleHttpRequest(IncomingHttpRequest &request,
			       const StopwatchPtr &parent_stopwatch,
			       CancellablePointer &cancel_ptr) noexcept override;
	void HttpConnectionError(std::exception_ptr e) noexcept override;
	void HttpConnectionClosed() noexcept override;

	/* virtual methods from class Lease */
	PutAction ReleaseLease(PutAction action) noexcept override {
		client_fs_released = true;

		if (action == PutAction::REUSE && client_fs.IsValid() &&
		    client_fs.IsConnected()) {
			client_fs.Reinit(Event::Duration(-1), *this);
			client_fs.UnscheduleWrite();
			return PutAction::REUSE;
		} else {
			CloseClientSocket();
			return PutAction::DESTROY;
		}
	}

	/* virtual methods from class BufferedSocketHandler */
	BufferedResult OnBufferedData() override {
		fprintf(stderr, "unexpected data in idle TCP connection");
		CloseClientSocket();
		return BufferedResult::DESTROYED;
	}

	bool OnBufferedClosed() noexcept override {
		CloseClientSocket();
		return false;
	}

	[[gnu::noreturn]]
	bool OnBufferedWrite() override {
		/* should never be reached because we never schedule
		   writing */
		std::unreachable();
	}

	void OnBufferedError(std::exception_ptr e) noexcept override {
		PrintException(e);
		CloseClientSocket();
	}
};

class Client final : HttpResponseHandler, StringSinkHandler {
	EventLoop &event_loop;

	struct pool *pool;

	CancellablePointer cancel_ptr;

	std::exception_ptr response_error;
	std::string response_body;
	HttpStatus status{};

	bool break_done = false;

public:
	explicit Client(EventLoop &_event_loop) noexcept
		:event_loop(_event_loop) {}

	void SendRequest(Server &server,
			 HttpMethod method, const char *uri,
			 const StringMap &headers,
			 UnusedIstreamPtr body, bool expect_100=false) noexcept {
		pool = &server.GetPool();

		server.SendRequest(method, uri, headers,
				   std::move(body), expect_100,
				   *this, cancel_ptr);
	}

	void Cancel() noexcept {
		cancel_ptr.Cancel();
	}

	bool IsDone() const noexcept {
		return !cancel_ptr;
	}

	void WaitDone() {
		if (IsDone())
			return;

		break_done = true;
		event_loop.Run();
		break_done = false;

		ASSERT_TRUE(IsDone());
	}

	void RethrowResponseError() const {
		if (response_error)
			std::rethrow_exception(response_error);
	}

	void AssertResponse(HttpStatus expected_status,
			    std::string_view expected_body) {
		RethrowResponseError();

		EXPECT_EQ(status, expected_status);
		EXPECT_EQ(response_body, expected_body);
	}

	void ExpectResponse(HttpStatus expected_status,
			    std::string_view expected_body) {
		WaitDone();
		AssertResponse(expected_status, expected_body);
	}

private:
	/* virtual methods from class HttpResponseHandler */
	void OnHttpResponse(HttpStatus _status, StringMap &&headers,
			    UnusedIstreamPtr body) noexcept override {
		cancel_ptr = {};

		status = _status;

		(void)headers;

		if (body) {
			auto &sink = NewStringSink(*pool, std::move(body),
						   *this, cancel_ptr);

			/* the body may be empty, in which case nobody
			   else would ever read it */
			ReadStringSink(sink);
		} else {
			if (break_done)
				event_loop.Break();
		}
	}

	void OnHttpError(std::exception_ptr ep) noexcept override {
		response_error = std::move(ep);
	}

	/* virtual methods from class StringSink */

	void OnStringSinkSuccess(std::string &&value) noexcept override {
		cancel_ptr = {};
		response_body = std::move(value);

		if (break_done)
			event_loop.Break();
	}

	void OnStringSinkError(std::exception_ptr error) noexcept override {
		cancel_ptr = {};
		response_error = std::move(error);

		if (break_done)
			event_loop.Break();
	}
};

Server::Server(struct pool &_pool, EventLoop &event_loop,
	       SocketFilterFactory &factory)
	:PoolHolder(pool_new_libc(&_pool, "catch")),
	 client_fs(event_loop)
{
	auto [client_socket, server_socket] = CreateStreamSocketPair();

	auto filter = factory.CreateFilter();
	has_filter = !!filter;

	auto socket = UniquePoolPtr<FilteredSocket>::Make(pool,
							  event_loop,
							  std::move(server_socket),
							  FdType::FD_SOCKET,
							  std::move(filter));
	if (has_filter)
		/* when there's a filter, reading must always be
		   scheduled, but that is usually done by
		   FilteredSocketListener which we skip here */
		socket->ScheduleRead();

	connection = http_server_connection_new(pool,
						std::move(socket),
						nullptr, nullptr,
						true,
						request_slice_pool,
						*this, *this);

	client_fs.InitDummy(std::move(client_socket), FdType::FD_SOCKET);
}

void
Server::HandleHttpRequest(IncomingHttpRequest &request,
			  const StopwatchPtr &,
			  CancellablePointer &cancel_ptr) noexcept
{
	request_handler(request, cancel_ptr);
}

void
Server::HttpConnectionError(std::exception_ptr e) noexcept
{
	connection = nullptr;

	PrintException(e);

	if (break_closed)
		GetEventLoop().Break();
}

void
Server::HttpConnectionClosed() noexcept
{
	connection = nullptr;

	if (break_closed)
		GetEventLoop().Break();
}

template<typename F>
class HttpServerTest : public testing::Test {
	static constexpr F MakeFactory(EventLoop &event_loop) {
		if constexpr (requires{ F{event_loop}; })
			return F{event_loop};
		else
			return F{};
	}

protected:
	TestInstance instance_;
	F factory_ = MakeFactory(instance_.event_loop);

	Server MakeServer() {
		return {
			instance_.root_pool,
			instance_.event_loop,
			factory_,
		};
	}
};

using Factories = ::testing::Types<NullSocketFilterFactory, NopSocketFilterFactory, NopThreadSocketFilterFactory>;
TYPED_TEST_SUITE(HttpServerTest, Factories);

class CommonHandler : Cancellable {
	Server &server;

	IncomingHttpRequest *request_ptr;
	UnusedHoldIstreamPtr request_body;

	const bool buckets;

	bool canceled = false;

	bool break_request = false, break_canceled = false;

public:
	CommonHandler(Server &_server, bool _buckets) noexcept
		:server(_server), buckets(_buckets)
	{
		server.SetRequestHandler([this](IncomingHttpRequest &_request, CancellablePointer &_cancel_ptr) noexcept {
			HandleHttpRequest(_request, _cancel_ptr);
		});
	}

	bool IsCanceled() const noexcept {
		return canceled;
	}

	/**
	 * Run the #EventLoop until the request has been canceled by
	 * the HTTP server.
	 */
	void WaitCanceled() {
		if (!canceled) {
			break_canceled = true;
			server.GetEventLoop().Run();
			break_canceled = false;
		}

		ASSERT_TRUE(canceled);
	}

	void UseRequestBody(bool later) {
		if (!request_body) {
			/* wait until the request has arrived; this
			   may need several EventLoop iterations, and
			   with a #ThreadSocketFilter, it needs to
			   wait for a worker thread */
			break_request = true;
			server.GetEventLoop().Run();
			break_request = false;
		}

		ASSERT_TRUE(request_body);

		UnusedIstreamPtr istream = std::move(request_body);

		if (later)
			istream = NewLaterIstream(server.GetPool(), std::move(istream),
						  server.GetEventLoop());

		auto &null_sink = NewNullSink(server.GetPool(), std::move(istream),
					      BIND_THIS_METHOD(OnRequestBodyEnd));
		ReadNullSink(null_sink);
	}

	virtual void OnRequestBegin(const IncomingHttpRequest &request) noexcept = 0;
	virtual void OnRequestEnd(IncomingHttpRequest &request,
				  std::exception_ptr &&error) noexcept = 0;

private:
	void HandleHttpRequest(IncomingHttpRequest &request, CancellablePointer &cancel_ptr) noexcept {
		assert(!request_body);

		OnRequestBegin(request);

		if (!request.body) {
			OnRequestEnd(request, {});
			return;
		}

		UnusedIstreamPtr body = std::move(request.body);
		if (!buckets)
			body = NewIstreamPtr<NoBucketIstream>(request.pool, std::move(body));

		cancel_ptr = *this;
		request_ptr = &request;
		request_body = UnusedHoldIstreamPtr{request.pool, std::move(body)};

		if (break_request)
			server.GetEventLoop().Break();
	}

	void OnRequestBodyEnd(std::exception_ptr &&error) noexcept {
		OnRequestEnd(*request_ptr, std::move(error));
	}

	void Cancel() noexcept override {
		canceled = true;

		if (break_canceled)
			server.GetEventLoop().Break();
	}
};

static void
TestSimple(Server &server)
{
	server.SetRequestHandler([](IncomingHttpRequest &request, CancellablePointer &) noexcept {
		request.SendResponse(HttpStatus::OK, {},
				     istream_string_new(request.pool, "foo"));
	});

	Client client{server.GetEventLoop()};
	client.SendRequest(server,
			   HttpMethod::GET, "/", {},
			   nullptr);
	client.ExpectResponse(HttpStatus::OK, "foo"sv);
}

static void
TestMirror(Server &server)
{
	server.SetRequestHandler([](IncomingHttpRequest &request, CancellablePointer &) noexcept {
		request.SendResponse(HttpStatus::OK, {},
				     std::move(request.body));
	});

	Client client{server.GetEventLoop()};
	client.SendRequest(server,
			   HttpMethod::POST, "/", {},
			   istream_string_new(server.GetPool(), "foo"));
	client.ExpectResponse(HttpStatus::OK, "foo"sv);
}

class BufferedMirror final : GrowingBufferSinkHandler, Cancellable {
	IncomingHttpRequest &request;

	GrowingBufferSink sink;

public:
	BufferedMirror(IncomingHttpRequest &_request,
		       CancellablePointer &cancel_ptr) noexcept
		:request(_request),
		 sink(std::move(request.body), *this)
	{
		cancel_ptr = *this;
	}

private:
	void Destroy() noexcept {
		this->~BufferedMirror();
	}

	void Cancel() noexcept override {
		Destroy();
	}

	/* virtual methods from class GrowingBufferSinkHandler */
	void OnGrowingBufferSinkEof(GrowingBuffer buffer) noexcept override {
		request.SendResponse(HttpStatus::OK, {},
				     istream_gb_new(request.pool,
						    std::move(buffer)));
	}

	void OnGrowingBufferSinkError(std::exception_ptr error) noexcept override {
		const char *msg = p_strdup(request.pool,
					   GetFullMessage(error).c_str());

		request.SendResponse(HttpStatus::INTERNAL_SERVER_ERROR, {},
				     istream_string_new(request.pool, msg));
	}
};

static std::string_view
RandomString(AllocatorPtr alloc, std::size_t length) noexcept
{
	char *p = alloc.NewArray<char>(length), *q = p;
	for (std::size_t i = 0; i < length; ++i)
		*q++ = 'A' + (i % 26);
	return {p, length};
}

static void
TestBufferedMirror(Server &server)
{
	server.SetRequestHandler([](IncomingHttpRequest &request, CancellablePointer &cancel_ptr) noexcept {
		NewFromPool<BufferedMirror>(request.pool, request, cancel_ptr);
	});

	const std::string_view data = RandomString(server.GetPool(), 65536);

	Client client{server.GetEventLoop()};
	client.SendRequest(server,
			   HttpMethod::POST, "/buffered", {},
			   istream_string_new(server.GetPool(), data));
	client.ExpectResponse(HttpStatus::OK, data);
}

static UnusedIstreamPtr
MakeRequestBody(struct pool &pool, std::size_t size, bool chunked) noexcept
{
	auto istream = istream_string_new(pool, RandomString(pool, size));

	if (chunked)
		// wrap in NoLengthIstream to force chunking
		istream = NewIstreamPtr<NoLengthIstream>(pool, std::move(istream));

	return istream;
}

/**
 * Send a chunked request body; server sends a reply after receiving
 * the whole body.  This tests whether the ABANDONED_BODY state is
 * handled correctly.
 */
static void
TestRequest(Server &server,
	    std::size_t request_body_size,
	    bool send_100_continue,
	    bool chunked, bool buckets,
	    bool delay_request_body,
	    bool later_request_body)
{
	Client client{server.GetEventLoop()};

	struct Handler final : CommonHandler {
		const std::size_t request_body_size;
		const bool chunked, delay_request_body;

		Handler(Server &_server,
			std::size_t _request_body_size,
			bool _chunked, bool _buckets,
			bool _delay_request_body) noexcept
			:CommonHandler(_server, _buckets),
			 request_body_size(_request_body_size),
			 chunked(_chunked), delay_request_body(_delay_request_body) {}

		void OnRequestBegin([[maybe_unused]] const IncomingHttpRequest &request) noexcept override {
			assert(request.body);

			if (chunked || delay_request_body) {
				assert(!request.body.GetLength().exhaustive);
			} else {
				assert(request.body.GetLength().exhaustive);
				assert(request.body.GetLength().length == request_body_size);
			}
		}

		void OnRequestEnd(IncomingHttpRequest &request,
				  std::exception_ptr &&error) noexcept override {
                       if (error)
                               PrintException(std::move(error));

                       request.SendResponse(HttpStatus::NO_CONTENT, {}, {});
		}
	} handler{
		server,
		request_body_size,
		chunked,
		buckets,
		delay_request_body,
	};

	auto &pool = server.GetPool();

	auto real_request_body = MakeRequestBody(pool, request_body_size, chunked);

	UnusedIstreamPtr request_body;
	DelayedIstreamControl *delayed;

	if (delay_request_body) {
		auto _delayed = istream_delayed_new(pool, server.GetEventLoop());
		request_body = std::move(_delayed.first);
		delayed = &_delayed.second;
	} else
		request_body = std::move(real_request_body);

	client.SendRequest(server,
			   HttpMethod::POST, "/", {},
			   std::move(request_body),
			   send_100_continue);

	handler.UseRequestBody(later_request_body);

	if (delay_request_body)
		delayed->Set(std::move(real_request_body));

	client.WaitDone();
	client.AssertResponse(HttpStatus::NO_CONTENT, {});

	EXPECT_TRUE(!handler.IsCanceled());
}

static void
TestAbortedRequestBody(Server &server)
{
	bool request_received = false, break_request_received = false;
	server.SetRequestHandler([&](IncomingHttpRequest &request, CancellablePointer &cancel_ptr) noexcept {
		request_received = true;
		NewFromPool<BufferedMirror>(request.pool, request, cancel_ptr);

		if (break_request_received)
			server.GetEventLoop().Break();
	});

	const std::string_view data = RandomString(server.GetPool(), 65536);

	auto [inject_istream, inject_control] = istream_inject_new(server.GetPool(),
								   istream_block_new(server.GetPool()));

	Client client{server.GetEventLoop()};
	client.SendRequest(server,
			   HttpMethod::POST, "/AbortedRequestBody", {},
			   NewConcatIstream(server.GetPool(),
					    istream_string_new(server.GetPool(), data),
					    istream_head_new(server.GetPool(),
							     std::move(inject_istream),
							     32768, true)));

	if (!request_received) {
		break_request_received = true;
		server.GetEventLoop().Run();
		break_request_received = false;
		EXPECT_TRUE(request_received);
	}

	InjectFault(std::move(inject_control), std::make_exception_ptr(std::runtime_error("Inject")));
	server.WaitClosed();
}

static void
TestDiscardTinyRequestBody(Server &server)
{
	server.SetRequestHandler([](IncomingHttpRequest &request, CancellablePointer &) noexcept {
		request.body.Clear();
		request.SendResponse(HttpStatus::OK, {},
				     istream_string_new(request.pool, "foo"));
	});

	Client client{server.GetEventLoop()};
	client.SendRequest(server,
			   HttpMethod::POST, "/", {},
			   istream_string_new(server.GetPool(), "foo"));
	client.ExpectResponse(HttpStatus::OK, "foo"sv);
}

/**
 * Send a huge request body which will be discarded by the server; the
 * server then disables keepalive, sends the response and closes the
 * connection.
 */
static void
TestDiscardedHugeRequestBody(Server &server)
{
	class RespondLater {
		FineTimerEvent timer;

		IncomingHttpRequest *request;

		UnusedHoldIstreamPtr body;

	public:
		explicit RespondLater(EventLoop &event_loop) noexcept
			:timer(event_loop, BIND_THIS_METHOD(OnTimer)) {}

		void Schedule(IncomingHttpRequest &_request) noexcept {
			request = &_request;
			body = UnusedHoldIstreamPtr(request->pool, std::move(request->body));

			timer.Schedule(std::chrono::milliseconds(10));
		}

	private:
		void OnTimer() noexcept {
			body.Clear();
			request->SendResponse(HttpStatus::OK, {},
					      istream_string_new(request->pool, "foo"));
		}
	} respond_later(server.GetEventLoop());

	server.SetRequestHandler([&respond_later](IncomingHttpRequest &request, CancellablePointer &) noexcept {
		respond_later.Schedule(request);
	});

	Client client{server.GetEventLoop()};
	client.SendRequest(server,
			   HttpMethod::POST, "/", {},
			   istream_zero_new(server.GetPool()));
	client.ExpectResponse(HttpStatus::OK, "foo"sv);
}

/**
 * Send a chunked request body and cancel the request before the
 * server sends a response.
 */
static void
TestCancelAfterChunkedRequest(Server &server, bool buckets, bool delay_request_body)
{
	Client client{server.GetEventLoop()};

	struct Handler final : CommonHandler {
		Client &client;

		Handler(Server &_server, Client &_client, bool _buckets) noexcept
			:CommonHandler(_server, _buckets), client(_client) {}

		void OnRequestBegin([[maybe_unused]] const IncomingHttpRequest &request) noexcept override {
			assert(request.body);
			assert(!request.body.GetLength().exhaustive);
		}

		void OnRequestEnd([[maybe_unused]] IncomingHttpRequest &request,
				  std::exception_ptr &&error) noexcept override {
                       if (error)
                               PrintException(std::move(error));

			client.Cancel();
		}
	} handler{server, client, buckets};

	auto &pool = server.GetPool();

	// wrap in NoLengthIstream to force chunking
	auto real_request_body = NewIstreamPtr<NoLengthIstream>(pool, istream_string_new(server.GetPool(), "X"sv));

	UnusedIstreamPtr request_body;
	DelayedIstreamControl *delayed;

	if (delay_request_body) {
		auto _delayed = istream_delayed_new(pool, server.GetEventLoop());
		request_body = std::move(_delayed.first);
		delayed = &_delayed.second;
	} else
		request_body = std::move(real_request_body);

	client.SendRequest(server,
			   HttpMethod::POST, "/", {},
			   std::move(request_body));

	handler.UseRequestBody(false);

	if (delay_request_body)
		delayed->Set(std::move(real_request_body));

	handler.WaitCanceled();

	EXPECT_TRUE(client.IsDone());
	client.AssertResponse(HttpStatus{}, {});
}

/**
 * An informational status from the request handler must never be sent
 * as the final response; it would stop this connection's framing.
 */
static void
TestInterimStatus(Server &server)
{
	for (const HttpStatus status : {HttpStatus::SWITCHING_PROTOCOLS,
					HttpStatus::PROCESSING,
					HttpStatus::EARLY_HINTS}) {
		server.SetRequestHandler([status](IncomingHttpRequest &request,
						  CancellablePointer &) noexcept {
			request.SendResponse(status, {}, nullptr);
		});

		Client client{server.GetEventLoop()};
		client.SendRequest(server,
				   HttpMethod::GET, "/", {},
				   nullptr);
		client.ExpectResponse(HttpStatus::BAD_GATEWAY, {});
	}
}

TYPED_TEST(HttpServerTest, Misc)
{
	auto &instance = this->instance_;
	auto server = this->MakeServer();
	TestSimple(server);
	TestInterimStatus(server);
	TestMirror(server);
	TestBufferedMirror(server);

	for (bool chunked : {false, true})
		for (bool buckets : {false, true})
			for (bool delay_request_body : {false, true})
				for (bool later_request_body : {false, true})
					for (bool send_100_continue : {false, true})
						for (unsigned request_body_size : {1, 70000})
							TestRequest(server,
								    request_body_size,
								    send_100_continue,
								    chunked, buckets,
								    delay_request_body,
								    later_request_body);

	TestDiscardTinyRequestBody(server);
	TestDiscardedHugeRequestBody(server);

	server.CloseClientSocket();
	instance.event_loop.Run();
}

TYPED_TEST(HttpServerTest, AbortedRequestBody)
{
	auto &instance = this->instance_;
	auto server = this->MakeServer();
	TestAbortedRequestBody(server);

	server.CloseClientSocket();
	instance.event_loop.Run();
}

TYPED_TEST(HttpServerTest, CancelAfterChunkedRequest)
{
	auto &instance = this->instance_;
	for (bool buckets : {false, true}) {
		for (bool delay_request_body : {false, true}) {
			auto server = this->MakeServer();
			TestCancelAfterChunkedRequest(server, buckets, delay_request_body);
			server.CloseClientSocket();
			instance.event_loop.Run();
		}
	}
}

/**
 * Various tests with a "raw" client, i.e. sending raw HTTP requests
 * directly to the HTTP server.
 */
TYPED_TEST(HttpServerTest, Raw)
{
	auto &instance = this->instance_;
	auto server = this->MakeServer();
	server.SetRequestHandler([](IncomingHttpRequest &request, CancellablePointer &) noexcept {
		request.SendResponse(HttpStatus::OK, {},
				     std::move(request.body));
	});

	// simple GET

	{
		auto client = server.MakeRawClient();
		client->Write(AsBytes("GET / HTTP/1.1\r\n\r\n"sv));
		instance.event_loop.Run();

		const auto response_buffer = client->TakeResponse();
		std::string_view response = response_buffer;
		EXPECT_TRUE(SkipPrefix(response, "HTTP/1.1 200 OK\r\n"sv));
		EXPECT_TRUE(RemoveSuffix(response, "\n\r\n"sv));

		std::string_view content_length;

		for (std::string_view i : IterableSplitString(response, '\n')) {
			EXPECT_TRUE(RemoveSuffix(i, "\r"sv));

			if (SkipPrefix(i, "content-length: "sv))
				content_length = i;
		}

		EXPECT_EQ(content_length, "0"sv);

		client->ReleaseSocket(false, PutAction::REUSE);
	}

	// simple POST

	{
		auto client = server.MakeRawClient();
		client->Write(AsBytes("POST / HTTP/1.1\r\ncontent-length: 1\r\n\r\nA"sv));
		instance.event_loop.Run();

		const auto response_buffer = client->TakeResponse();
		std::string_view response = response_buffer;
		EXPECT_TRUE(SkipPrefix(response, "HTTP/1.1 200 OK\r\n"sv));
		EXPECT_TRUE(RemoveSuffix(response, "\n\r\nA"sv));

		std::string_view content_length;

		for (std::string_view i : IterableSplitString(response, '\n')) {
			EXPECT_TRUE(RemoveSuffix(i, "\r"sv));

			if (SkipPrefix(i, "content-length: "sv))
				content_length = i;
		}

		EXPECT_EQ(content_length, "1"sv);

		client->ReleaseSocket(false, PutAction::REUSE);
	}

	// expect:100-continue

	{
		auto client = server.MakeRawClient();
		client->Write(AsBytes("POST / HTTP/1.1\r\ncontent-length: 3\r\nexpect: 100-continue\r\n\r\n"sv));
		instance.event_loop.Run();

		EXPECT_TRUE(client->SkipResponse("HTTP/1.1 100 Continue\r\n\r\n"sv));

		if (client->GetResponse().empty())
			instance.event_loop.Run();

		const auto response_buffer = client->TakeResponse();
		std::string_view response = response_buffer;
		EXPECT_TRUE(SkipPrefix(response, "HTTP/1.1 200 OK\r\n"sv));
		EXPECT_TRUE(RemoveSuffix(response, "\n\r\n"sv));

		std::string_view content_length;

		for (std::string_view i : IterableSplitString(response, '\n')) {
			EXPECT_TRUE(RemoveSuffix(i, "\r"sv));

			if (SkipPrefix(i, "content-length: "sv))
				content_length = i;
		}

		EXPECT_EQ(content_length, "3"sv);

		client->Write(AsBytes("A"sv));
		instance.event_loop.Run();
		EXPECT_EQ(client->TakeResponse(), "A"sv);

		client->Write(AsBytes("BC"sv));
		instance.event_loop.Run();
		EXPECT_EQ(client->TakeResponse(), "BC"sv);

		client->ReleaseSocket(false, PutAction::REUSE);
	}

	// expect:100-continue but send the first byte right away (no "!00 Continue")

	{
		auto client = server.MakeRawClient();
		client->Write(AsBytes("POST / HTTP/1.1\r\ncontent-length: 3\r\nexpect: 100-continue\r\n\r\nA"sv));
		instance.event_loop.Run();

		const auto response_buffer = client->TakeResponse();
		std::string_view response = response_buffer;
		EXPECT_TRUE(SkipPrefix(response, "HTTP/1.1 200 OK\r\n"sv));
		EXPECT_TRUE(RemoveSuffix(response, "\n\r\nA"sv));

		std::string_view content_length;

		for (std::string_view i : IterableSplitString(response, '\n')) {
			EXPECT_TRUE(RemoveSuffix(i, "\r"sv));

			if (SkipPrefix(i, "content-length: "sv))
				content_length = i;
		}

		EXPECT_EQ(content_length, "3"sv);

		client->Write(AsBytes("BC"sv));
		instance.event_loop.Run();
		EXPECT_EQ(client->TakeResponse(), "BC"sv);

		client->ReleaseSocket(false, PutAction::REUSE);

	}

	// expect:100-continue; server delays the "100 Continue"

	IncomingHttpRequest *delayed_request = nullptr;

	server.SetRequestHandler([&delayed_request, &instance](IncomingHttpRequest &request, CancellablePointer &) noexcept {
		delayed_request = &request;

		/* stop the EventLoop so the test can check that no
		   "100 Continue" was sent yet */
		instance.event_loop.Break();
	});

	{
		auto client = server.MakeRawClient();
		client->Write(AsBytes("POST / HTTP/1.1\r\ncontent-length: 3\r\nexpect: 100-continue\r\n\r\n"sv));

		instance.event_loop.Run();
		EXPECT_EQ(client->GetResponse(), ""sv);

		ASSERT_TRUE(delayed_request != nullptr);

		delayed_request->SendResponse(HttpStatus::OK, {},
					      std::move(delayed_request->body));

		instance.event_loop.Run();

		EXPECT_TRUE(client->SkipResponse("HTTP/1.1 100 Continue\r\n\r\n"sv));

		if (client->GetResponse().empty())
			instance.event_loop.Run();

		const auto response_buffer = client->TakeResponse();
		std::string_view response = response_buffer;
		EXPECT_TRUE(SkipPrefix(response, "HTTP/1.1 200 OK\r\n"sv));
		EXPECT_TRUE(RemoveSuffix(response, "\n\r\n"sv));

		std::string_view content_length;

		for (std::string_view i : IterableSplitString(response, '\n')) {
			EXPECT_TRUE(RemoveSuffix(i, "\r"sv));

			if (SkipPrefix(i, "content-length: "sv))
				content_length = i;
		}

		EXPECT_EQ(content_length, "3"sv);

		client->Write(AsBytes("ABC"sv));
		instance.event_loop.Run();
		EXPECT_EQ(client->TakeResponse(), "ABC"sv);

		client->ReleaseSocket(false, PutAction::REUSE);
	}

	// expect:100-continue but server doesn't want the request body

	server.SetRequestHandler([](IncomingHttpRequest &request, CancellablePointer &) noexcept {
		request.body.Clear();
		request.SendResponse(HttpStatus::OK, {}, istream_string_new(request.pool, "foobar"sv));
	});

	{
		auto client = server.MakeRawClient();
		client->Write(AsBytes("POST / HTTP/1.1\r\ncontent-length: 3\r\nexpect: 100-continue\r\n\r\n"sv));
		instance.event_loop.Run();

		const auto response_buffer = client->TakeResponse();
		std::string_view response = response_buffer;
		EXPECT_TRUE(SkipPrefix(response, "HTTP/1.1 200 OK\r\n"sv));
		EXPECT_TRUE(RemoveSuffix(response, "\n\r\nfoobar"sv));

		std::string_view content_length;

		for (std::string_view i : IterableSplitString(response, '\n')) {
			EXPECT_TRUE(RemoveSuffix(i, "\r"sv));

			if (SkipPrefix(i, "content-length: "sv))
				content_length = i;
		}

		EXPECT_EQ(content_length, "6"sv);

		client->ReleaseSocket(false, PutAction::REUSE);
	}
}

/**
 * Requests with duplicate framing headers must be rejected, and the
 * rest of the input must not be parsed as another request.
 */
TYPED_TEST(HttpServerTest, DuplicateFramingHeaders)
{
	static constexpr std::string_view requests[] = {
		"POST / HTTP/1.1\r\ncontent-length: 1\r\ncontent-length: 27\r\n\r\n"
		"AGET /smuggled HTTP/1.1\r\n\r\n"sv,
		"POST / HTTP/1.1\r\ncontent-length: 27\r\ncontent-length: 1\r\n\r\n"
		"AGET /smuggled HTTP/1.1\r\n\r\n"sv,
		"POST / HTTP/1.1\r\ncontent-length: 1\r\ncontent-length: 1\r\n\r\n"
		"AGET /smuggled HTTP/1.1\r\n\r\n"sv,
		"POST / HTTP/1.1\r\ntransfer-encoding: chunked\r\ntransfer-encoding: identity\r\n\r\n"
		"1\r\nA\r\n0\r\n\r\nGET /smuggled HTTP/1.1\r\n\r\n"sv,
		"POST / HTTP/1.1\r\ntransfer-encoding: identity\r\ntransfer-encoding: chunked\r\n\r\n"
		"1\r\nA\r\n0\r\n\r\nGET /smuggled HTTP/1.1\r\n\r\n"sv,
		"POST / HTTP/1.1\r\ntransfer-encoding: chunked\r\ntransfer-encoding: chunked\r\n\r\n"
		"1\r\nA\r\n0\r\n\r\nGET /smuggled HTTP/1.1\r\n\r\n"sv,
		/* RFC 9112 6.1 */
		"POST / HTTP/1.1\r\ntransfer-encoding: chunked\r\ncontent-length: 1\r\n\r\n"
		"1\r\nA\r\n0\r\n\r\nGET /smuggled HTTP/1.1\r\n\r\n"sv,
		"POST / HTTP/1.1\r\ncontent-length: 1\r\ntransfer-encoding: chunked\r\n\r\n"
		"1\r\nA\r\n0\r\n\r\nGET /smuggled HTTP/1.1\r\n\r\n"sv,
		/* control characters in framing header values */
		"POST / HTTP/1.1\r\ncontent-length: 1\0\r\n\r\n"
		"AGET /smuggled HTTP/1.1\r\n\r\n"sv,
		"POST / HTTP/1.1\r\ncontent-length: 1\x0b\r\n\r\n"
		"AGET /smuggled HTTP/1.1\r\n\r\n"sv,
		"POST / HTTP/1.1\r\ncontent-length: 1\r\r\n\r\n"
		"AGET /smuggled HTTP/1.1\r\n\r\n"sv,
		"POST / HTTP/1.1\r\ncontent-length:\x01 1\r\n\r\n"
		"AGET /smuggled HTTP/1.1\r\n\r\n"sv,
		"POST / HTTP/1.1\r\ntransfer-encoding: chunked\x0c\r\n\r\n"
		"1\r\nA\r\n0\r\n\r\nGET /smuggled HTTP/1.1\r\n\r\n"sv,
		"POST / HTTP/1.1\r\ntransfer-encoding: chunked\0\r\n\r\n"
		"1\r\nA\r\n0\r\n\r\nGET /smuggled HTTP/1.1\r\n\r\n"sv,
	};

	for (const auto request : requests) {
		auto server = this->MakeServer();

		bool handled = false;
		server.SetRequestHandler([&handled](IncomingHttpRequest &r, CancellablePointer &) noexcept {
			handled = true;
			r.body.Clear();
			r.SendResponse(HttpStatus::OK, {}, nullptr);
		});

		auto client = server.MakeRawClient();
		client->Write(AsBytes(request));
		server.WaitClosed();

		EXPECT_FALSE(handled);
	}
}

/**
 * Optional whitespace (SP and HTAB) around a header value is allowed.
 */
TYPED_TEST(HttpServerTest, HeaderValueWhitespace)
{
	auto &instance = this->instance_;
	auto server = this->MakeServer();
	server.SetRequestHandler([](IncomingHttpRequest &request, CancellablePointer &) noexcept {
		request.SendResponse(HttpStatus::OK, {},
				     std::move(request.body));
	});

	auto client = server.MakeRawClient();
	client->Write(AsBytes("POST / HTTP/1.1\r\ncontent-length:\t1 \t\r\n\r\nA"sv));
	instance.event_loop.Run();

	const auto response_buffer = client->TakeResponse();
	std::string_view response = response_buffer;
	EXPECT_TRUE(SkipPrefix(response, "HTTP/1.1 200 OK\r\n"sv));
	EXPECT_TRUE(RemoveSuffix(response, "\n\r\nA"sv));

	client->ReleaseSocket(false, PutAction::REUSE);
}

/**
 * Only an empty line ends the header section; a line which contains
 * just whitespace must not be mistaken for one, or else the rest of
 * the input is parsed as another request.
 */
TYPED_TEST(HttpServerTest, WhitespaceHeaderLine)
{
	static constexpr std::string_view requests[] = {
		"GET / HTTP/1.1\r\nhost: x\r\n \r\nGET /smuggled HTTP/1.1\r\n\r\n"sv,
		"GET / HTTP/1.1\r\nhost: x\r\n\t\r\nGET /smuggled HTTP/1.1\r\n\r\n"sv,
		"GET / HTTP/1.1\r\nhost: x\r\n\0\r\nGET /smuggled HTTP/1.1\r\n\r\n"sv,
		/* a "\r" of its own is not a line terminator */
		"GET / HTTP/1.1\r\nhost: x\r\n\r\r\nGET /smuggled HTTP/1.1\r\n\r\n"sv,
		/* obsolete line folding (RFC 9112 5.2) */
		"GET / HTTP/1.1\r\nhost: x\r\n y\r\n\r\nGET /smuggled HTTP/1.1\r\n\r\n"sv,
	};

	for (const auto request : requests) {
		auto server = this->MakeServer();

		bool handled = false;
		server.SetRequestHandler([&handled](IncomingHttpRequest &r, CancellablePointer &) noexcept {
			handled = true;
			r.body.Clear();
			r.SendResponse(HttpStatus::OK, {}, nullptr);
		});

		auto client = server.MakeRawClient();
		client->Write(AsBytes(request));
		server.WaitClosed();

		EXPECT_FALSE(handled);
	}
}

/**
 * Test with raw client; the server holds back the request body and we
 * approve it byte by byte.
 */
TYPED_TEST(HttpServerTest, RawPostHold)
{
	auto &instance = this->instance_;
	auto server = this->MakeServer();

	SharedPoolPtr<ApproveIstreamControl> approve;

	server.SetRequestHandler([&instance, &approve](IncomingHttpRequest &request, CancellablePointer &) noexcept {
		UnusedIstreamPtr body;
		std::tie(body, approve) = NewApproveIstream(request.pool, instance.event_loop, std::move(request.body));
		request.SendResponse(HttpStatus::OK, {}, std::move(body));
	});

	auto client = server.MakeRawClient();
	client->Write(AsBytes("POST / HTTP/1.1\r\ncontent-length: 3\r\n\r\nA"sv));
	instance.event_loop.Run();

	const auto response_buffer = client->TakeResponse();
	std::string_view response = response_buffer;
	EXPECT_TRUE(SkipPrefix(response, "HTTP/1.1 200 OK\r\n"sv));
	EXPECT_TRUE(RemoveSuffix(response, "\n\r\n"sv));

	std::string_view content_length;

	for (std::string_view i : IterableSplitString(response, '\n')) {
		EXPECT_TRUE(RemoveSuffix(i, "\r"sv));

		if (SkipPrefix(i, "content-length: "sv))
			content_length = i;
	}

	EXPECT_EQ(content_length, "3"sv);

	approve->Approve(1);
	instance.event_loop.Run();
	EXPECT_EQ(client->TakeResponse(), "A"sv);

	client->Write(AsBytes("BC"sv));
	approve->Approve(1);
	instance.event_loop.Run();
	EXPECT_EQ(client->TakeResponse(), "B"sv);

	approve->Approve(1);
	approve.reset();
	instance.event_loop.Run();
	EXPECT_EQ(client->TakeResponse(), "C"sv);

	client->ReleaseSocket(false, PutAction::REUSE);
}
