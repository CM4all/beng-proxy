// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#pragma once

#include "event/net/BufferedSocket.hxx"

struct nghttp2_session;
class FilteredSocket;

namespace NgHttp2 {

BufferedResult
ReceiveFromSocketBuffer(nghttp2_session *session, FilteredSocket &socket);

ssize_t
SendToBuffer(FilteredSocket &socket, std::span<const std::byte> src) noexcept;

bool
OnSocketWrite(nghttp2_session *session, FilteredSocket &socket);

/**
 * Has the library finished with this session, i.e. does it want
 * neither to read nor to write anything?  Then the connection is
 * dead and the caller shall close it.
 */
[[gnu::pure]]
bool
IsSessionDone(nghttp2_session *session) noexcept;

} // namespace NgHttp2
