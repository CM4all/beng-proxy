// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "AcmeKey.hxx"
#include "jwt/OsslJWS.hxx"
#include "lib/fmt/RuntimeError.hxx"
#include "lib/openssl/LoadFile.hxx"

#include <exception>

AcmeKey::AcmeKey(const char *path)
	:key(LoadKeyFile(path))
{
	try {
		/* this throws if we cannot sign JWS with this key type */
		JWS::GetAlg(*key);
	} catch (...) {
		std::throw_with_nested(FmtRuntimeError("Unusable key in file {:?}",
						       path));
	}
}
