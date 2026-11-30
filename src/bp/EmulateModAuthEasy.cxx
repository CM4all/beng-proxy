// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "Request.hxx"
#include "Instance.hxx"
#include "AprMd5.hxx"
#include "FileHeaders.hxx"
#include "file/Address.hxx"
#include "lib/sodium/Base64.hxx"
#include "http/CommonHeaders.hxx"
#include "http/Headers.hxx"
#include "http/IncomingRequest.hxx"
#include "translation/Vary.hxx"
#include "istream/FileIstream.hxx"
#include "io/BufferedReader.hxx"
#include "io/FdReader.hxx"
#include "io/FileAt.hxx"
#include "io/FileDescriptor.hxx"
#include "io/SizeLimitReader.hxx"
#include "io/UniqueFileDescriptor.hxx"
#include "util/ByteSizes.hxx"
#include "util/StringAPI.hxx"
#include "util/StringCompare.hxx"
#include "util/StringSplit.hxx"
#include "util/StringStrip.hxx"
#include "util/StringVerify.hxx"
#include "util/CharUtil.hxx"

#include <sodium.h>

#include <algorithm> // for std::find_if
#include <string_view>

#include <assert.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>

using std::string_view_literals::operator""sv;

static void
DispatchUnauthorized(Request &request2) noexcept
{
	HttpHeaders headers;
	headers.Write("www-authenticate",
		      "Basic realm=\"Geschuetzter Bereich\"");
	request2.DispatchError(HttpStatus::UNAUTHORIZED, std::move(headers),
			       "Unauthorized");
}

/**
 * Control characters have no place in credentials; a NUL byte in
 * particular would make the comparison below match a shorter line.
 */
static constexpr bool
IsValidCredentialChar(char ch) noexcept
{
	return !IsNonPrintableASCII(ch) && ch != 0x7f;
}

/**
 * If the given line is "user:hash", return the hash.
 *
 * @return the password hash or a nullptr #string_view
 */
static std::string_view
CheckUsername(std::string_view line, std::string_view user) noexcept
{
	auto hash = StringAfterPrefixIgnoreCase(line, user);
	if (!SkipPrefix(hash, ":"sv))
		return {};

	return hash;
}

static std::string_view
FindUserPassword(std::string_view s, std::string_view user) noexcept
{
	while (true) {
		s = StripLeft(s);
		if (s.empty() || s.starts_with("#~"sv))
			return {};

		const auto i = std::find_if(s.begin(), s.end(), IsWhitespaceFast);
		if (i == s.end())
			return {};

		const std::string_view token = s.substr(0, std::distance(s.begin(), i));

		if (const auto password_hash = CheckUsername(token, user);
		    password_hash.data() != nullptr)
			return password_hash;

		s = s.substr(token.size() + 1);
	}
}

static std::pair<std::string, std::string>
ParseBasicAuth(const char *authorization) noexcept
{
	const char *s = StringAfterPrefixIgnoreCase(authorization, "basic ");
	if (s == nullptr)
		return {};

	s = StripLeft(s);

	char buffer[1024];
	size_t length;
	const char *end;

	if (sodium_base642bin(std::as_writable_bytes(std::span{buffer}),
			      s,
			      nullptr, &length, &end,
			      sodium_base64_VARIANT_ORIGINAL) != 0)
		return {};

	s = StripLeft(end);
	if (*s != 0)
		return {};

	const auto [name, password] = Split({buffer, length}, ':');
	if (password.data() == nullptr ||
	    !CheckChars(name, IsValidCredentialChar) ||
	    !CheckChars(password, IsValidCredentialChar))
		return {};

	return std::make_pair(std::string{name}, std::string{password});
}

static char *
ReadFirstLine(FileDescriptor fd, char *buffer, size_t size) noexcept
{
	ssize_t nbytes = fd.ReadAt(0, std::as_writable_bytes(std::span{buffer, size - 1}));
	if (nbytes <= 0)
		return nullptr;

	char *end = std::find(buffer, buffer + nbytes, '\n');
	*end = 0;

	return buffer;
}

static bool
VerifyPassword(const char *crypted_password,
	       const char *given_password) noexcept
{
	if (IsAprMd5(crypted_password)) {
		const auto result = AprMd5(given_password, crypted_password);
		return StringIsEqual(crypted_password, result.c_str());
	}

	char *p = crypt(given_password, crypted_password);
	if (p == nullptr)
		return false;

	return StringIsEqual(p, crypted_password);
}

static UniqueFileDescriptor
OpenSiblingFile(FileDescriptor directory, std::string_view base_relative,
		const char *path,
		const char *sibling_name)
{
	char buffer[4096];

	const char *slash = strrchr(path, '/');
	if (slash != nullptr || !base_relative.empty()) {
		const std::string_view parent = slash != nullptr
			? std::string_view{path, slash + 1}
			: std::string_view{};
		const std::string_view sibling_name_v{sibling_name};

		if (base_relative.size() + parent.size() + sibling_name_v.size() >= sizeof(buffer))
			return {};

		char *i = buffer;
		if (*path != '/')
			i = std::copy(base_relative.begin(), base_relative.end(), i);
		i = std::copy(parent.begin(), parent.end(), i);
		i = std::copy(sibling_name_v.begin(), sibling_name_v.end(), i);
		*i = 0;

		sibling_name = buffer;
	}

	UniqueFileDescriptor fd;
	if (!fd.Open({directory, sibling_name}, O_RDONLY|O_NOFOLLOW))
		return {};

	return fd;
}

/**
 * The maximum size of a ".access" file.  It is read synchronously on
 * the event loop for every request, and its owner is the hosting
 * customer, so a large one would stall the whole process.
 */
static constexpr std::size_t MAX_ACCESS_FILE_SIZE = 64_KiB;

static bool
CheckAccessFileFor(FileDescriptor directory, std::string_view base_relative,
		   const StringMap &request_headers, const char *html_path)
{
	const auto fd = OpenSiblingFile(directory, base_relative,
					html_path, ".access");
	if (!fd.IsDefined())
		return true;

	const char *authorization = request_headers.Get(authorization_header);
	if (authorization == nullptr)
		return false;

	const auto basic_auth = ParseBasicAuth(authorization);
	if (basic_auth.first.empty())
		return false;

	const std::string_view username = basic_auth.first;
	const auto given_password = basic_auth.second.c_str();

	try {
		FdReader fd_reader{fd};
		SizeLimitReader size_limit_reader{fd_reader, MAX_ACCESS_FILE_SIZE};
		BufferedReader buffered_reader{size_limit_reader};

		while (true) {
			const std::string_view line = buffered_reader.ReadLineView();
			if (line.data() == nullptr)
				break;

			if (const auto crypted_password = CheckUsername(Strip(line), username);
			    crypted_password.data() != nullptr)
				/* crypt() needs a null-terminated string */
				return VerifyPassword(std::string{crypted_password}.c_str(),
						      given_password);
		}
	} catch (...) {
	}

	return false;
}

bool
Request::EmulateModAuthEasy(const FileAddress &address,
			    FileDescriptor fd,
			    const struct statx &st,
			    SharedLease &lease) noexcept
{
	if (const char *slash = strrchr(address.path, '/');
	    StringIsEqual(slash != nullptr ? slash + 1 : address.path, ".access")) {
		/* never hand out the credential file itself */
		DispatchError(HttpStatus::FORBIDDEN);
		return true;
	}

	if (!CheckAccessFileFor(handler.file.base, handler.file.base_relative,
				request.headers,
				address.path)) {
		DispatchUnauthorized(*this);
		return true;
	}

	if (!StringEndsWith(address.path, ".html"))
		return false;

	char buffer[4096];
	char *line = ReadFirstLine(fd, buffer, sizeof(buffer));
	if (line == nullptr)
		return false;

	char *s = StripLeft(line);
	s = const_cast<char *>(StringAfterPrefix(s, "<!--"));
	if (s == nullptr)
		return false;

	s = StripLeft(s);
	s = const_cast<char *>(StringAfterPrefix(s, "~#"));
	if (s == nullptr)
		return false;

	if (!IsWhitespaceNotNull(*s))
		return false;

	const char *authorization = request.headers.Get(authorization_header);
	if (authorization == nullptr) {
		DispatchUnauthorized(*this);
		return true;
	}

	const auto basic_auth = ParseBasicAuth(authorization);
	if (basic_auth.first.empty()) {
		DispatchUnauthorized(*this);
		return true;
	}

	const auto password = FindUserPassword(s, basic_auth.first);
	if (password.data() == nullptr ||
	    !VerifyPassword(std::string{password}.c_str(),
			    basic_auth.second.c_str())) {
		DispatchUnauthorized(*this);
		return true;
	}

	const TranslateResponse &tr = *translate.response;

	HttpHeaders headers;
	GrowingBuffer &headers2 = headers.GetBuffer();
	file_response_headers(headers2,
			      instance.event_loop.GetSystemClockCache(),
			      GetFileContentType(address),
			      st,
			      tr.GetExpiresRelative(HasQueryString()),
			      IsProcessorFirst());
	write_translation_vary_header(headers2, tr);

	auto status = tr.status == HttpStatus{} ? HttpStatus::OK : tr.status;

	DispatchResponse(status, std::move(headers),
			 istream_file_fd_new(instance.event_loop, pool,
					     address.path,
					     fd, std::move(lease),
					     0, st.stx_size));

	return true;
}
