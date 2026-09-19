// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#pragma once

#include "AlpnClient.hxx"
#include "fs/Params.hxx"
#include "fs/Factory.hxx"

#include <string>

class EventLoop;
class StringBuilder;
class SslClientFactory;

class SslSocketFilterFactory final : public SocketFilterFactory {
	EventLoop &event_loop;
	SslClientFactory &ssl_client_factory;
	const std::string host;
	const std::string certificate;
	const bool verify;
	const SslClientAlpn alpn;

public:
	SslSocketFilterFactory(EventLoop &_event_loop,
			      SslClientFactory &_ssl_client_factory,
			      const char *_host, const char *_certificate,
			      bool _verify,
			      SslClientAlpn _alpn=SslClientAlpn::NONE) noexcept
		:event_loop(_event_loop),
		 ssl_client_factory(_ssl_client_factory),
		 host(_host != nullptr ?  _host : ""),
		 certificate(_certificate != nullptr ? _certificate : ""),
		 verify(_verify),
		 alpn(_alpn) {}

	SocketFilterPtr CreateFilter() override;
};

class SslSocketFilterParams final : public SocketFilterParams {
	EventLoop &event_loop;
	SslClientFactory &ssl_client_factory;
	const char *const host;
	const char *const certificate;
	const bool verify;
	const SslClientAlpn alpn;

public:
	SslSocketFilterParams(EventLoop &_event_loop,
			       SslClientFactory &_ssl_client_factory,
			       const char *_host, const char *_certificate,
			       bool _verify,
			       SslClientAlpn _alpn=SslClientAlpn::NONE) noexcept
		:event_loop(_event_loop),
		 ssl_client_factory(_ssl_client_factory),
		 host(_host),
		 certificate(_certificate), verify(_verify), alpn(_alpn) {}

	void AppendFilterId(StringBuilder &b) const override;

	SocketFilterFactoryPtr CreateFactory() const noexcept override;
};
