// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "StartBengProxy.hxx"
#include "TranslationServerThread.hxx"
#include "translation/Protocol.hxx"
#include "translation/server/Connection.hxx"
#include "translation/server/Handler.hxx"
#include "translation/server/Request.hxx"
#include "translation/server/Response.hxx"
#include "uri/Unescape.hxx"
#include "lib/curl/Easy.hxx"
#include "lib/curl/StringGlue.hxx"
#include "net/UniqueSocketDescriptor.hxx"
#include "util/SpanCast.hxx"
#include "util/StringAPI.hxx"
#include "util/StringStrip.hxx"

#include <fmt/format.h>
#include <gtest/gtest.h>

#include <stdlib.h> // for exit()
#include <unistd.h>

using std::string_view_literals::operator""sv;

namespace {

class TestTranslationHandler final : public Translation::Server::Handler {
	static constexpr std::string_view PL_REGEX = ".+\\.pl$"sv;

	const std::string document_root = fmt::format("{}/htdocs"sv, getenv("srcdir"));

public:
	bool OnTranslationRequest(Translation::Server::Connection &connection,
				  const Translation::Server::Request &request,
				  CancellablePointer &cancel_ptr) noexcept override;

private:
	void HandleRootLayoutBase(std::string_view base,
				  const Translation::Server::Request &request,
				  Translation::Server::Response &response) const noexcept;

	void HandleEnotdirLayout(std::string_view base,
				 const Translation::Server::Request &request,
				 Translation::Server::Response &response) const noexcept;

	void OnTranslationRequest(const Translation::Server::Request &request,
				  Translation::Server::Response &response) const noexcept;
};

inline void
TestTranslationHandler::HandleRootLayoutBase(const std::string_view base,
					     const Translation::Server::Request &request,
					     Translation::Server::Response &response) const noexcept
{
	if (base == "/simple/"sv) {
		response.Base(base).EasyBase().Path(document_root, "/"sv).DocumentRoot(document_root);
	} else if (base == "/index/"sv) {
		if (request.directory_index.data() != nullptr) {
			if (request.probe_path_suffixes.data() == nullptr) {
				response.Base(base).EasyBase().TestPath(document_root, "/"sv).ProbePathSuffixes(nullptr, {"index.txt"sv});
			} else if (request.probe_suffix != nullptr) {
				response.Base(base).EasyBase().Path(document_root, "/"sv).DocumentRoot(document_root).AppendPath(request.probe_suffix);
			} else {
				response.Base(base).Status(HttpStatus::NOT_FOUND);
			}

			return;
		}

		response.Base(base).EasyBase().Path(document_root, "/"sv).DocumentRoot(document_root).DirectoryIndex("dummy"sv).DirectoryIndexSlash();
	} else if (base == "/ctl/"sv) {
		response.Base(base).EasyBase()
			.Path(document_root, "/"sv).DocumentRoot(document_root)
			.ContentTypeLookup("ctl"sv);
	} else if (base == "/script/"sv) {
		if (request.script_suffix != nullptr) {
			/* execute the file with this program, the way
			   php-cgi executes "*.php" files */
			const std::string_view uri{request.uri};
			char path_buffer[1024];
			char *const path_end =
				UriUnescape(path_buffer,
					    uri.substr(base.size() - 1));
			assert(path_end != nullptr);

			response.CGI(document_root,
				     std::string_view{path_buffer, path_end})
				.Action(document_root, "/action.pl"sv)
				.ScriptName(uri)
				.DocumentRoot(document_root);
		} else
			response.Base(base).EasyBase()
				.Path(document_root, "/"sv).DocumentRoot(document_root)
				.ScriptSuffix({"pl"sv})
				/* let beng-proxy split off the
				   PATH_INFO */
				.Enotdir("dummy"sv);
	} else if (base == "/stale/"sv) {
		/* like "/script/", but the ENOTDIR check happens
		   after the SCRIPT_SUFFIX check, not before */
		const std::string_view uri{request.uri};
		const std::string_view tail = uri.substr(base.size() - 1);

		if (request.enotdir.data() != nullptr) {
			/* this is the shortened URI; its file was
			   never checked by GetScriptSuffix() */
			if (request.script_suffix != nullptr)
				response.Status(HttpStatus::I_M_A_TEAPOT).Message("stale"sv);
			else
				response.Status(HttpStatus::NOT_FOUND).Message("fresh"sv);
		} else if (request.script_suffix != nullptr) {
			response.CGI(document_root, tail)
				.Action(document_root, "/action.pl"sv)
				.ScriptName(uri)
				.DocumentRoot(document_root);

			/* the Response class has no Enotdir() for
			   executing addresses */
			response.Packet(TranslationCommand::ENOTDIR_,
					"dummy"sv);
		} else
			/* the script is the first path segment */
			response.Path(document_root,
				      tail.substr(0, tail.find('/', 1)))
				.DocumentRoot(document_root)
				.ScriptSuffix({"pl"sv});
	} else if (base == "/fnf/"sv) {
		if (request.file_not_found.data() != nullptr) {
			response.Status(HttpStatus::NOT_FOUND).Message("fnf"sv);
		} else {
			response.Base(base).EasyBase()
				.Path(document_root, "/"sv).DocumentRoot(document_root);
			response.FileNotFound("dummy"sv);
		}
	} else if (base == "/beneath/"sv) {
		if (request.file_not_found.data() != nullptr) {
			response.Status(HttpStatus::NOT_FOUND).Message("gone"sv);
		} else if (request.script_suffix != nullptr) {
			/* this program does not exist; FILE_NOT_FOUND
			   must be triggered */
			response.CGI(document_root, "/missing.pl"sv)
				.DocumentRoot(document_root);
			response.FileNotFound("dummy"sv);
		} else
			response.Base(base).EasyBase()
				.Path(document_root, "/"sv).DocumentRoot(document_root)
				.Beneath(document_root)
				.ScriptSuffix({"pl"sv});
	} else if (base == "/redirect/"sv) {
		response.Base(base).Redirect("http://other/target"sv);
	} else if (base == "/bounce/"sv) {
		response.Base(base).Bounce("http://auth/login?uri="sv);
	} else if (base == "/exists/"sv) {
		if (request.path_exists) {
			if (request.status != HttpStatus::OK)
				/* beng-proxy has translated the errno
				   to a HTTP status */
				response.Status(request.status).Message("missing"sv);
			else
				response.Base(base).EasyBase()
					.Path(document_root, "/"sv).DocumentRoot(document_root);

			return;
		}

		response.Base(base).EasyBase()
			.Path(document_root, "/"sv).DocumentRoot(document_root);
		response.PathExists();
	} else if (base == "/readfile/"sv) {
		if (request.read_file.data() == nullptr) {
			const std::string_view uri{request.uri};
			response.ReadFile(document_root, "/"sv,
					  uri.substr(base.size()));
		} else if (request.read_file.empty())
			/* beng-proxy sends an empty packet if the
			   file does not exist */
			response.Status(HttpStatus::NOT_FOUND).Message("empty"sv);
		else
			response.Status(HttpStatus::I_M_A_TEAPOT)
				.Message(ToStringView(request.read_file));
	} else if (base == "/dqs/"sv) {
		response.DiscardQueryString()
			.CGI(document_root, "/dump.pl"sv)
			.DocumentRoot(document_root);
	} else if (base == "/errdoc/"sv) {
		if (request.error_document.data() != nullptr) {
			if (StringIsEqual(request.uri, "/errdoc/none"))
				/* there is no error document for this
				   resource */
				response.Status(HttpStatus::NOT_FOUND).Message("no errdoc"sv);
			else if (StringIsEqual(request.uri, "/errdoc/throw"))
				/* FILE_NOT_FOUND without resource
				   address makes the parser throw, so
				   the coroutine ends with an
				   exception */
				response.FileNotFound("dummy"sv);
			else
				response.Path(document_root, "/index.txt"sv)
					.DocumentRoot(document_root);

			return;
		}

		response.Base(base).EasyBase()
			.Path(document_root, "/"sv).DocumentRoot(document_root);
		response.Packet(TranslationCommand::ERROR_DOCUMENT, "dummy"sv);
	} else if (base == "/gzip/"sv) {
		response.Base(base).EasyBase().AutoGzip()
			.Path(document_root, "/"sv).DocumentRoot(document_root);
	} else if (base == "/header/"sv) {
		response.Base(base).EasyBase()
			.Header("x-test"sv, "yes"sv)
			.Path(document_root, "/"sv).DocumentRoot(document_root);
	} else if (base == "/wfu/"sv) {
		response.Base(base)
			.Layout("wfu"sv)
			.Regex(PL_REGEX);
	} else if (base == "/enotdir/"sv) {
		response.Base(base)
			.Layout("enotdir"sv)
			.Regex(PL_REGEX);
	} else if (base == "/tail/"sv) {
		/* a nested LAYOUT whose items are matched against the
		   URI tail after BASE */
		response.Base(base)
			.Layout("tail"sv).RegexTail()
			.Regex("^with_index/"sv);
	} else if (base == "/huge/"sv) {
		/* a child process option which does not fit into the
		   fixed-size buffer used by CgiAddress::GetId() */
		response.CGI(document_root, "/dump.pl"sv)
			.DocumentRoot(document_root)
			.SetEnv(std::string(32768, 'A'), "1"sv);
	} else
		std::terminate();
}

inline void
TestTranslationHandler::HandleEnotdirLayout(std::string_view base,
					    const Translation::Server::Request &request,
					    Translation::Server::Response &response) const noexcept
{
	if (request.regex != nullptr && PL_REGEX == request.regex) {
		response.Base(base).EasyBase().Regex(PL_REGEX).RegexTail()
			.CGI("/:"sv).ExpandPath(document_root, "/\\0"sv)
			.ExpandScriptName(base, "\\0"sv)
			.DocumentRoot(document_root);
	} else {
		response.Base(base).EasyBase()
			.Path(document_root, "/"sv)
			.DocumentRoot(document_root)
			.Enotdir("dummy"sv);
	}
}

inline void
TestTranslationHandler::OnTranslationRequest(const Translation::Server::Request &request,
					     Translation::Server::Response &response) const noexcept
{
	if (request.content_type_lookup.data() != nullptr) {
		if (StringIsEqual(request.suffix, "inc"))
			/* refuse to serve "*.inc" files */
			response.Status(HttpStatus::FORBIDDEN).Message("Forbidden file type"sv);
		else
			response.ContentType("application/x-ctl"sv);

		return;
	}

	if (request.host == nullptr || request.uri == nullptr) {
		response.Status(HttpStatus::BAD_REQUEST);
		return;
	}

	if (const auto layout = ToStringView(request.layout);
	    layout.data() == nullptr) {
		response.Layout("root"sv)
			.Base("/huge/"sv)
			.Base("/simple/"sv)
			.Base("/index/"sv)
			.Base("/ctl/"sv)
			.Base("/script/"sv)
			.Base("/stale/"sv)
			.Base("/fnf/"sv)
			.Base("/redirect/"sv)
			.Base("/bounce/"sv)
			.Base("/exists/"sv)
			.Base("/readfile/"sv)
			.Base("/dqs/"sv)
			.Base("/errdoc/"sv)
			.Base("/gzip/"sv)
			.Base("/header/"sv)
			.Base("/beneath/"sv)
			.Base("/wfu/"sv)
			.Base("/tail/"sv)
			.Base("/enotdir/"sv);
		return;
	} else if (layout == "root"sv) {
		if (request.base != nullptr) {
			HandleRootLayoutBase(request.base, request, response);
			return;
		}
	} else if (layout == "tail"sv) {
		if (request.regex != nullptr)
			/* this item protects the "with_index"
			   directory */
			response.Status(HttpStatus::FORBIDDEN).Message("restricted"sv);
		else
			response.Base("/tail/"sv).EasyBase()
				.Path(document_root, "/"sv)
				.DocumentRoot(document_root);

		return;
	} else if (layout == "enotdir"sv) {
		HandleEnotdirLayout("/enotdir/"sv, request, response);
		return;
	} else if (layout == "wfu"sv) {
		if (request.want_full_uri.data() == nullptr) {
			response.WantFullUri("dummy"sv);
			return;
		}

		HandleEnotdirLayout("/wfu/"sv, request, response);
		return;
	}

	response.Base("/"sv).Status(HttpStatus::I_M_A_TEAPOT);
}

bool
TestTranslationHandler::OnTranslationRequest(Translation::Server::Connection &connection,
					     const Translation::Server::Request &request,
					     [[maybe_unused]] CancellablePointer &cancel_ptr) noexcept
{
	Translation::Server::Response response;
	OnTranslationRequest(request, response);
	return connection.SendResponse(std::move(response));
}

static std::string
ToString(const Curl::StringResponse &response) noexcept
{
	std::string s = fmt::format("{}"sv, std::to_underlying(response.status));

	if (auto i = response.headers.find("location"sv); i != response.headers.end()) {
		s.append(" location="sv);
		s.append(i->second);
	}

	if (auto i = response.headers.find("x-test"sv); i != response.headers.end()) {
		s.append(" x-test="sv);
		s.append(i->second);
	}

	if (!response.body.empty()) {
		s.push_back(' ');
		s.append(StripRight(response.body));
	}

	return s;
}

class BengProxyTest : public ::testing::Test {
	BengProxyProcess bp = StartBengProxy(fmt::format("{}/beng-proxy.conf"sv, getenv("srcdir")).c_str(),
					     "foo");

	TestTranslationHandler translation_handler;
	TranslationServerThread translation_server{
		std::move(bp.translation_listener_socket),
		translation_handler,
	};

protected:
	std::string StringRequest(const char *url) {
		return ToString(Curl::StringRequest(bp.CreateCurl(url)));
	}

	/**
	 * Send "Accept-Encoding: gzip" (CURL decodes the response
	 * body transparently) and an optional "Range" header.
	 */
	std::string GzipRequest(const char *url, const char *range=nullptr) {
		auto easy = bp.CreateCurl(url);
		easy.SetOption(CURLOPT_ACCEPT_ENCODING, "gzip");

		if (range != nullptr)
			easy.SetOption(CURLOPT_RANGE, range);

		return ToString(Curl::StringRequest(std::move(easy)));
	}
};

} // anonymous namespace

TEST_F(BengProxyTest, All)
{
	// simple static files
	EXPECT_EQ(StringRequest("http://dummy/simple/"), "404 Not a regular file"sv);
	EXPECT_EQ(StringRequest("http://dummy/simple/index.txt"), "200 hello"sv);
	EXPECT_EQ(StringRequest("http://dummy/simple/../meson.build"), "400 Malformed URI"sv);

	/* a trailing slash is not a valid file name */
	EXPECT_EQ(StringRequest("http://dummy/simple/with_index/"), "404 404 Not Found"sv);

	// can't escape from the LAYOUT constraints
	EXPECT_EQ(StringRequest("http://dummy/../simple/"), "400 Malformed URI"sv);
	EXPECT_EQ(StringRequest("http://dummy/./simple/"), "400 Ambiguous URI"sv);
	EXPECT_EQ(StringRequest("http://dummy//simple/"), "400 Ambiguous URI"sv);
	// TODO EXPECT_EQ(StringRequest("http://dummy/simpl%65/"), "400 Ambiguous URI"sv);

	/* ... but normalizing is not ambiguous as long as it selects
	   the same LAYOUT item */
	EXPECT_EQ(StringRequest("http://dummy/simple//index.txt"), "200 hello"sv);
	EXPECT_EQ(StringRequest("http://dummy/simple/./index.txt"), "200 hello"sv);
	EXPECT_EQ(StringRequest("http://dummy/index//index.txt"), "200 hello"sv);

	/* a LAYOUT with REGEX_TAIL matches its items against the tail
	   after BASE; that tail must be canonical, or else the item
	   which protects "with_index" can be evaded */
	EXPECT_EQ(StringRequest("http://dummy/tail/index.txt"), "200 hello"sv);
	EXPECT_EQ(StringRequest("http://dummy/tail/with_index/index.txt"), "403 restricted"sv);
	EXPECT_EQ(StringRequest("http://dummy/tail//with_index/index.txt"), "400 Non-canonical URI"sv);
	EXPECT_EQ(StringRequest("http://dummy/tail/./with_index/index.txt"), "400 Non-canonical URI"sv);

	// static files with static index file
	EXPECT_EQ(StringRequest("http://dummy/index/index.txt"), "200 hello"sv);
	EXPECT_EQ(StringRequest("http://dummy/index/with_index/"), "200 hello2"sv);
	EXPECT_EQ(StringRequest("http://dummy/index/with_index"), "303 location=/index/with_index/ redirection"sv);
	EXPECT_EQ(StringRequest("http://dummy/index/with_index/../index.txt"), "400 Malformed URI"sv);
	EXPECT_EQ(StringRequest("http://dummy/index/"), "200 hello"sv);

	// CGI with PATH_INFO
	EXPECT_EQ(StringRequest("http://dummy/enotdir/index.txt"), "200 hello"sv);
	EXPECT_EQ(StringRequest("http://dummy/enotdir/dump.pl/foo?q"), "200 REQUEST_URI=/enotdir/dump.pl/foo?q SCRIPT_NAME=/enotdir/dump.pl PATH_INFO=/foo QUERY_STRING=q"sv);
	EXPECT_EQ(StringRequest("http://dummy/enotdir/dump.pl/x/y/z?q"), "200 REQUEST_URI=/enotdir/dump.pl/x/y/z?q SCRIPT_NAME=/enotdir/dump.pl PATH_INFO=/x/y/z QUERY_STRING=q"sv);
	EXPECT_EQ(StringRequest("http://dummy/enotdir/dump.pl?q"), "200 REQUEST_URI=/enotdir/dump.pl?q SCRIPT_NAME=/enotdir/dump.pl PATH_INFO= QUERY_STRING=q"sv);

	// not allowed without UNSAFE_BASE
	EXPECT_EQ(StringRequest("http://dummy/enotdir/dump.pl/./foo?q"), "400 Malformed URI"sv);
	EXPECT_EQ(StringRequest("http://dummy/enotdir/dump.pl/../foo?q"), "400 Malformed URI"sv);

	// CONTENT_TYPE_LOOKUP
	EXPECT_EQ(StringRequest("http://dummy/ctl/index.txt"), "200 hello"sv);
	EXPECT_EQ(StringRequest("http://dummy/ctl/hidden.inc"), "403 Forbidden file type"sv);

	/* no CONTENT_TYPE_LOOKUP for files which cannot be
	   delivered */
	EXPECT_EQ(StringRequest("http://dummy/ctl/missing.txt"), "404 No such file or directory"sv);
	EXPECT_EQ(StringRequest("http://dummy/ctl/with_index"), "404 Not a regular file"sv);

	// SCRIPT_SUFFIX
	EXPECT_EQ(StringRequest("http://dummy/script/index.txt"), "200 hello"sv);
	EXPECT_EQ(StringRequest("http://dummy/script/dump.pl?q"), "200 SCRIPT_FILENAME=dump.pl REQUEST_URI=/script/dump.pl?q SCRIPT_NAME=/script/dump.pl PATH_INFO= QUERY_STRING=q"sv);
	EXPECT_EQ(StringRequest("http://dummy/script/dump.pl/x/y/z?q"), "200 SCRIPT_FILENAME=dump.pl REQUEST_URI=/script/dump.pl/x/y/z?q SCRIPT_NAME=/script/dump.pl PATH_INFO=/x/y/z QUERY_STRING=q"sv);

	/* a non-existent script is not executed */
	EXPECT_EQ(StringRequest("http://dummy/script/missing.pl"), "404 No such file or directory"sv);

	/* a directory is not executed */
	EXPECT_EQ(StringRequest("http://dummy/script/dir.pl"), "404 Not a regular file"sv);

	/* the suffix is matched on the unescaped path, or else this
	   would deliver the source code */
	EXPECT_EQ(StringRequest("http://dummy/script/dump%2Epl?q"), "200 SCRIPT_FILENAME=dump.pl REQUEST_URI=/script/dump%2Epl?q SCRIPT_NAME=/script/dump%2Epl PATH_INFO= QUERY_STRING=q"sv);

	/* the suffix is matched ignoring case, or else this would
	   deliver the source code */
	EXPECT_EQ(StringRequest("http://dummy/script/case.PL"), "200 SCRIPT_FILENAME=case.PL REQUEST_URI=/script/case.PL SCRIPT_NAME=/script/case.PL PATH_INFO= QUERY_STRING="sv);

	/* the SCRIPT_SUFFIX verdict must not survive the ENOTDIR
	   URI shortening */
	EXPECT_EQ(StringRequest("http://dummy/stale/dump.pl/x"), "404 fresh"sv);

	// FILE_NOT_FOUND
	EXPECT_EQ(StringRequest("http://dummy/fnf/index.txt"), "200 hello"sv);
	EXPECT_EQ(StringRequest("http://dummy/fnf/missing.txt"), "404 fnf"sv);
	EXPECT_EQ(StringRequest("http://dummy/fnf/index.txt/x"), "404 fnf"sv);

	// BENEATH
	EXPECT_EQ(StringRequest("http://dummy/beneath/dump.pl"), "404 gone"sv);

	// WANT_FULL_URI
	EXPECT_EQ(StringRequest("http://dummy/wfu/index.txt"), "200 hello"sv);
	EXPECT_EQ(StringRequest("http://dummy/wfu/semi;colon.txt"), "200 semicolon"sv);
	EXPECT_EQ(StringRequest("http://dummy/wfu/dump.pl/foo?q"), "200 REQUEST_URI=/wfu/dump.pl/foo?q SCRIPT_NAME=/wfu/dump.pl PATH_INFO=/foo QUERY_STRING=q"sv);
	EXPECT_EQ(StringRequest("http://dummy/wfu/dump.pl/foo;bar?q"), "200 REQUEST_URI=/wfu/dump.pl/foo;bar?q SCRIPT_NAME=/wfu/dump.pl PATH_INFO=/foo;bar QUERY_STRING=q"sv);
	EXPECT_EQ(StringRequest("http://dummy/wfu/dump.pl/x;y/z?q"), "200 REQUEST_URI=/wfu/dump.pl/x;y/z?q SCRIPT_NAME=/wfu/dump.pl PATH_INFO=/x;y/z QUERY_STRING=q"sv);
	EXPECT_EQ(StringRequest("http://dummy/wfu/dump.pl?q"), "200 REQUEST_URI=/wfu/dump.pl?q SCRIPT_NAME=/wfu/dump.pl PATH_INFO= QUERY_STRING=q"sv);

	// REDIRECT
	EXPECT_EQ(StringRequest("http://dummy/redirect/foo?q"), "303 location=http://other/target redirection"sv);

	// BOUNCE
	EXPECT_EQ(StringRequest("http://dummy/bounce/foo?q"), "303 location=http://auth/login?uri=http%3a%2f%2fdummy%2fbounce%2ffoo%3fq redirection"sv);

	// PATH_EXISTS
	EXPECT_EQ(StringRequest("http://dummy/exists/index.txt"), "200 hello"sv);
	EXPECT_EQ(StringRequest("http://dummy/exists/missing.txt"), "404 missing"sv);

	// READ_FILE
	EXPECT_EQ(StringRequest("http://dummy/readfile/index.txt"), "418 hello"sv);
	EXPECT_EQ(StringRequest("http://dummy/readfile/missing.txt"), "404 empty"sv);

	// DISCARD_QUERY_STRING
	EXPECT_EQ(StringRequest("http://dummy/dqs/foo?q"), "200 REQUEST_URI=/dqs/foo SCRIPT_NAME= PATH_INFO= QUERY_STRING="sv);

	// HEADER
	EXPECT_EQ(StringRequest("http://dummy/header/index.txt"), "200 x-test=yes hello"sv);

	// ERROR_DOCUMENT
	EXPECT_EQ(StringRequest("http://dummy/errdoc/missing.txt"), "404 hello"sv);
	EXPECT_EQ(StringRequest("http://dummy/errdoc/none"), "404 No such file or directory"sv);
	EXPECT_EQ(StringRequest("http://dummy/errdoc/throw"), "404 No such file or directory"sv);

	// not mapped
	EXPECT_EQ(StringRequest("http://dummy/unknown"), "418"sv);
}

/**
 * A "Range" request must not put its partial body into the
 * EncodingCache, where it would be served to everybody else as the
 * complete resource.
 */
TEST_F(BengProxyTest, EncodingCacheRange)
{
	std::string body;
	while (body.size() < 4224)
		body += "0123456789abcdefghijklmnopqrstuv\n"sv;

	/* the range must be long enough for auto-compression */
	EXPECT_EQ(GzipRequest("http://dummy/gzip/big.txt", "0-2047"),
		  "206 " + body.substr(0, 2048));

	body.pop_back();
	EXPECT_EQ(GzipRequest("http://dummy/gzip/big.txt"), "200 " + body);
}

/**
 * The child process options are too long for the fixed-size buffer
 * used by CgiAddress::GetId(); this must fail cleanly instead of
 * overflowing that buffer.
 */
TEST_F(BengProxyTest, HugeChildOptions)
{
	EXPECT_EQ(StringRequest("http://dummy/huge/dump.pl"), "500 Bad address"sv);

	// the server is still alive and dispatched only one response
	EXPECT_EQ(StringRequest("http://dummy/simple/index.txt"), "200 hello"sv);
}
