// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "HttpConnection.hxx"
#include "RLogger.hxx"
#include "Config.hxx"
#include "Check.hxx"
#include "Cluster.hxx"
#include "ClusterConfig.hxx"
#include "ListenerConfig.hxx"
#include "Goto.txx"
#include "ForwardHttpRequest.hxx"
#include "DelayForwardHttpRequest.hxx"
#include "Instance.hxx"
#include "Listener.hxx"
#include "http/CommonHeaders.hxx" // for host_header
#include "http/IncomingRequest.hxx"
#include "http/server/Public.hxx"
#include "http/server/Handler.hxx"
#include "http/server/Error.hxx"
#include "pool/pool.hxx"
#include "fs/FilteredSocket.hxx"
#include "ssl/AlpnCompare.hxx"
#include "ssl/Filter.hxx"
#include "uri/Verify.hxx"
#include "lib/fmt/SocketAddressFormatter.hxx"
#include "net/ParseBareInetAddress.hxx"
#include "net/SocketProtocolError.hxx"
#include "net/TimeoutError.hxx"
#include "system/Error.hxx"
#include "util/AlwaysFalse.hxx"
#include "util/Cancellable.hxx"
#include "util/Exception.hxx"
#include "HttpMessageResponse.hxx"
#include "AllocatorPtr.hxx"

#ifdef HAVE_NGHTTP2
#include "nghttp2/Server.hxx"
#endif

#include <assert.h>

using std::string_view_literals::operator""sv;

inline
LbHttpConnection::LbHttpConnection(PoolPtr &&_pool, LbInstance &_instance,
				   LbListener &_listener,
				   const LbGoto &_destination,
				   SocketAddress _client_address,
				   const SslFilter *_ssl_filter) noexcept
	:PoolHolder(std::move(_pool)), instance(_instance),
	 listener(_listener),
	 listener_config(listener.GetConfig()),
	 initial_destination(_destination),
	 client_address(_client_address),
	 ssl_filter(_ssl_filter),
	 logger(*this)
{
}

inline
LbHttpConnection::~LbHttpConnection() noexcept
{
	assert(!instance.http_connections.empty());

	if (tarpit)
		--listener.tarpit_connections;

	auto &connections = instance.http_connections;
	connections.erase(connections.iterator_to(*this));
}

inline SocketDescriptor
LbHttpConnection::GetSocket() const noexcept
{
#ifdef HAVE_NGHTTP2
	if (http2)
		return http2->GetSocket();
#endif

	assert(http != nullptr);
	return http_server_connection_get_socket(*http);
}

[[gnu::pure]]
static int
HttpServerLogLevel(std::exception_ptr e) noexcept
{
	try {
		FindRetrowNested<HttpServerSocketError>(e);
	} catch (const HttpServerSocketError &) {
		e = std::current_exception();

		/* some socket errors caused by our client are less
		   important */

		if (const auto *se = FindNested<std::system_error>(e);
		    se != nullptr && IsErrno(*se, ECONNRESET))
			return 4;

		if (FindNested<SocketProtocolError>(e) ||
		    FindNested<TimeoutError>(e))
			return 4;
	}

	return 2;
}

/*
 * public
 *
 */

LbHttpConnection *
NewLbHttpConnection(LbInstance &instance,
		    LbListener &listener,
		    const LbGoto &destination,
		    PoolPtr pool,
		    UniquePoolPtr<FilteredSocket> socket,
		    const SslFilter *ssl_filter,
		    SocketAddress address) noexcept
{
	assert(listener.GetProtocol() == LbProtocol::HTTP);

	/* determine the local socket address */
	StaticSocketAddress local_address = socket->GetSocket().GetLocalAddress();

	auto *connection = NewFromPool<LbHttpConnection>(std::move(pool), instance,
							 listener, destination,
							 address, ssl_filter);

	instance.http_connections.push_back(*connection);

#ifdef HAVE_NGHTTP2
	if (listener.GetConfig().force_http2 || IsAlpnHttp2(ssl_filter))
		connection->http2 = UniquePoolPtr<NgHttp2::ServerConnection>::Make(connection->GetPool(),
										   connection->GetPool(),
										   std::move(socket),
										   local_address.IsDefined()
										   ? (SocketAddress)local_address
										   : nullptr,
										   address,
										   instance.request_slice_pool,
										   *connection,
										   *connection);
	else
#endif
		connection->http = http_server_connection_new(connection->GetPool(),
							      std::move(socket),
							      local_address.IsDefined()
							      ? (SocketAddress)local_address
							      : nullptr,
							      address,
							      false,
							      instance.request_slice_pool,
							      *connection,
							      *connection);

	return connection;
}

void
LbHttpConnection::Destroy() noexcept
{
	this->~LbHttpConnection();
}

void
LbHttpConnection::CloseAndDestroy() noexcept
{
	assert(listener.GetProtocol() == LbProtocol::HTTP);
#ifdef HAVE_NGHTTP2
	assert(http != nullptr || http2);
#endif

	if (http != nullptr)
		http_server_connection_close(http);

	Destroy();
}

void
LbHttpConnection::SendError(IncomingHttpRequest &request, std::exception_ptr ep) noexcept
{
	if (const auto *r = FindNested<HttpMessageResponse>(ep)) {
		request.SendMessage(r->GetStatus(),
				    p_strdup(request.pool, r->what()));
		return;
	}

	const char *msg = listener_config.verbose_response
		? p_strdup(request.pool, GetFullMessage(ep))
		: "Bad gateway";

	request.SendMessage(HttpStatus::BAD_GATEWAY, msg);
}

void
LbHttpConnection::LogSendError(IncomingHttpRequest &request,
			       std::exception_ptr ep,
			       unsigned log_level) noexcept
{
	logger(log_level, ep);
	SendError(request, ep);
}

const char *
LbHttpConnection::GetPeerSubject() const noexcept
{
	return ssl_filter != nullptr
		? ssl_filter_get_peer_subject(*ssl_filter)
		: nullptr;
}

const char *
LbHttpConnection::GetPeerIssuerSubject() const noexcept
{
	return ssl_filter != nullptr
		? ssl_filter_get_peer_issuer_subject(*ssl_filter)
		: nullptr;
}

void
LbHttpConnection::RecordAbuse(double size) noexcept
{
	if (!IsHTTP2())
		return;

	abuse_tarpit.Record(instance.GetEventLoop().SteadyNow(), size);
}

/*
 * http connection handler
 *
 */

void
LbHttpConnection::OnInvalidFrameReceived() noexcept
{
	++instance.http_stats.n_invalid_frames;
	++listener.GetHttpStats().n_invalid_frames;

	RecordAbuse(5);
}

void
LbHttpConnection::OnStreamReset() noexcept
{
	RecordAbuse();
}

void
LbHttpConnection::RequestHeadersFinished(IncomingHttpRequest &request) noexcept
{
	request.logger = NewFromPool<LbRequestLogger>(request.pool,
						      instance,
						      listener.GetHttpStats(),
						      listener.GetAccessLogger(),
						      listener.GetConfig().access_logger_only_errors,
						      request);
}

void
LbHttpConnection::ResponseFinished() noexcept
{
	AccountedClientConnection::NoteResponseFinished();
}

/**
 * A dummy object that does nothing until it gets canceled.  This is
 * used to implement #BanAction::TARPIT.
 */
class LbHttpTarpit final : Cancellable {
public:
	LbHttpTarpit(CancellablePointer &cancel_ptr) noexcept {
		cancel_ptr = *this;
	}

private:
	void Cancel() noexcept override {
		this->~LbHttpTarpit();
	}
};

[[gnu::pure]]
static bool
IsClientBanWhitelisted(const LbListenerConfig &config,
		       const StringMap &request_headers) noexcept
{
	const char *host = request_headers.Get(host_header);
	if (host == nullptr)
		return false;

	return config.client_ban_host_whitelist.contains(host);
}

void
LbHttpConnection::HandleHttpRequest(IncomingHttpRequest &request,
				    const StopwatchPtr &parent_stopwatch,
				    CancellablePointer &cancel_ptr) noexcept
{
	/* send the HSTS header only on the first response on this
	   connection to save some overhead */
	if (!hsts_sent && listener_config.hsts) {
		request.generate_hsts_header = true;
		hsts_sent = true;
	}

	if (!uri_path_verify_quick(request.uri)) {
		request.body.Clear();
		request.SendMessage(HttpStatus::BAD_REQUEST, "Malformed URI"sv);
		return;
	}

	auto &rl = *(LbRequestLogger *)request.logger;
	if (rl.host == nullptr) {
		request.body.Clear();
		request.SendMessage(HttpStatus::BAD_REQUEST, "No Host header"sv);
		return;
	} else if (!VerifyUriHostPort(rl.host)) {
		request.body.Clear();
		request.SendMessage(HttpStatus::BAD_REQUEST, "Malformed Host header"sv);
		return;
	}

	if (listener_config.client_ban_list &&
	    !IsClientBanWhitelisted(listener_config, request.headers)) {
		BareInetAddress real_remote_address;
		if (const char *real_remote_host = rl.GetRealRemoteHost();
		    real_remote_host != nullptr &&
		    ParseBareInetAddress(real_remote_address, real_remote_host)) {
			switch (instance.ban_list.Get(real_remote_address)) {
			case BanAction::NONE:
				break;

			case BanAction::REJECT:
				++listener.GetHttpStats().n_rejected;
				request.body.Clear();
				request.SendMessage(HttpStatus::FORBIDDEN, "Banned"sv);
				return;

			case BanAction::TARPIT:
				/* do not log TARPIT requests (and do
				   not record metrics) */
				rl.skip = true;

				++listener.GetHttpStats().n_delayed;

				if (!tarpit) {
					tarpit = true;
					++listener.tarpit_connections;

					/* minimize kernel buffer
					   memory for this stalled
					   connection; the kernel
					   clamps these sizes to its
					   minimum; failure is
					   harmless */
					if (const auto s = GetSocket(); s.IsDefined())
						s.SetIntOption(SOL_SOCKET, SO_RCVBUF, 1);
				}

				request.body.Clear();
				NewFromPool<LbHttpTarpit>(request.pool, cancel_ptr);
				return;
			}
		}
	}

	if (instance.config.global_http_check &&
	    instance.config.global_http_check->Match(request.uri, rl.host) &&
	    instance.config.global_http_check->MatchClientAddress(request.remote_address)) {
		request.body.Clear();

		if (instance.config.global_http_check->Check())
			request.SendMessage(HttpStatus::OK,
					    instance.config.global_http_check->success_message);
		else
			request.SendSimpleResponse(HttpStatus::NOT_FOUND,
						   {}, {});

		return;
	}

	HandleHttpRequest(initial_destination, request, parent_stopwatch, cancel_ptr);
}

void
LbHttpConnection::HandleHttpRequest(const LbGoto &destination,
				    IncomingHttpRequest &request,
				    const StopwatchPtr &parent_stopwatch,
				    CancellablePointer &cancel_ptr) noexcept
{
	const auto &goto_ = destination.FindRequestLeaf(*this, request);

	std::visit([&](const auto &value){
                using T = std::decay_t<decltype(value)>;

                if constexpr (std::is_same_v<T, const LbSimpleHttpResponse *>) {
			request.body.Clear();
			SendResponse(request, *value);
#ifdef HAVE_LUA
		} else if constexpr (std::is_same_v<T, LbLuaHandler *>) {
			InvokeLua(*value, request, parent_stopwatch, cancel_ptr);
#endif
		} else if constexpr (std::is_same_v<T, LbTranslationHandler *>) {
			AskTranslationServer(*value, request, cancel_ptr);
		} else if constexpr (std::is_same_v<T, HttpServerRequestHandler *>) {
			value->HandleHttpRequest(request, parent_stopwatch, cancel_ptr);
		} else if constexpr (std::is_same_v<T, LbResolveConnect>) {
			ResolveConnect(value.host, request, cancel_ptr);
		} else if constexpr (std::is_same_v<T, LbCluster *>) {
			ForwardHttpRequest(*value, request, cancel_ptr);
		} else if constexpr (std::is_same_v<T, LbBranch *>) {
			std::terminate();
		} else if constexpr (!std::is_same_v<T, std::monostate>) {
			static_assert(always_false_v<T>);
		}
	}, goto_.destination);
}

void
LbHttpConnection::ForwardHttpRequest(LbCluster &cluster,
				     IncomingHttpRequest &request,
				     CancellablePointer &cancel_ptr) noexcept
{
	if (!hsts_sent && cluster.GetConfig().hsts) {
		request.generate_hsts_header = true;
		hsts_sent = true;
	}

	if (cluster.GetConfig().tarpit) {
		AccountedClientConnection::NoteRequest();

		if (auto delay = AccountedClientConnection::GetDelay();
		    delay.count() > 0) {
			DelayForwardHttpRequest(*this, request, cluster, delay,
						cancel_ptr);
			return;
		}
	}

	if (IsHTTP2()) {
		if (auto delay = abuse_tarpit.GetDelay(instance.GetEventLoop().SteadyNow());
		    delay.count() > 0) {
			DelayForwardHttpRequest(*this, request, cluster, delay,
						cancel_ptr);
			return;
		}
	}

	::ForwardHttpRequest(*this, request, cluster, cancel_ptr);
}

void
LbHttpConnection::HttpConnectionError(std::exception_ptr e) noexcept
{
	logger(HttpServerLogLevel(e), e);

#ifdef HAVE_NGHTTP2
	assert(http != nullptr || http2);
#endif
	http = nullptr;

	Destroy();
}

void
LbHttpConnection::HttpConnectionClosed() noexcept
{
#ifdef HAVE_NGHTTP2
	assert(http != nullptr || http2);
#endif
	http = nullptr;

	Destroy();
}

std::string
LbHttpConnection::MakeLoggerDomain() const noexcept
{
	return fmt::format("listener='{}' cluster='{}' client='{}'",
			   listener_config.name,
			   listener_config.destination.GetName(),
			   client_address);
}
