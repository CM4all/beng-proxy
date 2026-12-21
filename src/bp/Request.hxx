// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#pragma once

#include "uri/Dissect.hxx"
#include "pool/LeakDetector.hxx"
#include "pool/SharedPtr.hxx"
#include "pool/UniquePtr.hxx"
#include "istream/UnusedHoldPtr.hxx"
#include "translation/Handler.hxx"
#include "translation/Request.hxx"
#include "translation/Response.hxx"
#include "translation/Transformation.hxx"
#include "translation/SuffixRegistry.hxx"
#include "strmap.hxx"
#include "session/Id.hxx"
#include "widget/View.hxx"
#include "http/ResponseHandler.hxx"
#include "io/Logger.hxx"
#include "io/FileDescriptor.hxx"
#include "co/InvokeTask.hxx"
#include "util/Cancellable.hxx"
#include "util/SharedLease.hxx"
#include "util/StringWithHash.hxx"
#include "stopwatch.hxx"

#include <cstdint>
#include <exception>
#include <string_view>

#include <sys/stat.h> // for struct statx

struct FileAt;
class Istream;
class HttpHeaders;
class GrowingBuffer;
struct BpInstance;
struct BpConfig;
struct BpConnection;
struct IncomingHttpRequest;
struct PendingResponse;
struct FilterTransformation;
struct WidgetContext;
struct WidgetRef;
struct ForwardRequest;
class Widget;
class SessionLease;
class RealmSessionLease;
class UringGlue;
namespace Co { template<typename T> class Task; }

/*
 * The BENG request struct.  This is only used by the handlers
 * (handler.c, file-handler.c etc.).
 */
class Request final : public HttpResponseHandler,
		      TranslateHandler,
		      SuffixRegistryHandler, Cancellable, PoolLeakDetector {

	/**
	 * Responses shorter than this will not be auto-compressed
	 * because it is not worth the overhead.
	 */
	static constexpr uint_least64_t AUTO_COMPRESS_MIN_SIZE = 1024;

public:
	struct pool &pool;

	BpInstance &instance;
	BpConnection &connection;

private:
	const LLogger logger;

public:
	[[no_unique_address]]
	StopwatchPtr stopwatch;

	IncomingHttpRequest &request;

	DissectedUri dissected_uri;

	StringMap args;

private:
	/**
	 * The name of the session cookie.  Initialized by
	 * DetermineSession() (and only valid after that call), even
	 * for "stateless" requests, because it is also used to filter
	 * our own cookie from the headers forwarded to and from the
	 * backend.
	 *
	 * @see #stateless
	 */
	const char *session_cookie;

	SessionId session_id;

	/**
	 * The realm name of the request.  This is valid only after the
	 * translation server has responded, because the translation
	 * server may override it.
	 *
	 * This is set by ApplyTranslateRealm().  We initialize it here to
	 * nullptr so ApplyTranslateRealm() can skip a second call when
	 * it's already set.
	 */
	const char *realm = nullptr;

	/**
	 * The authenticated user, announced by the translation server
	 * in the #TranslationCommand::USER packet.  This pointer is
	 * allocated from this object's pool, and is usually a copy
	 * from the session.
	 */
	const char *user = nullptr;

	struct Translate {
		TranslateRequest request;
		UniquePoolPtr<TranslateResponse> response;

		/**
		 * The response saved by a request handler that needed
		 * to do some asynchronous operation.
		 */
		UniquePoolPtr<TranslateResponse> pending_response;

		ResourceAddress address;

		/**
		 * The result of address.GetId().  This is remembered
                 * to be passed to the HTTP cache to avoid calling
                 * GetId() again.
		 */
		StringWithHash address_id{nullptr};

		/**
		 * The next transformation.
		 */
		IntrusiveForwardList<Transformation> transformations;

		/**
		 * The next transformation from the
		 * #TRANSLATE_CONTENT_TYPE_LOOKUP response.  These are applied
		 * before other transformations.
		 */
		IntrusiveForwardList<Transformation> suffix_transformations;

		std::span<const std::byte> chain = {};

		const char *chain_header = nullptr;

		/**
		 * The Content-Type returned by suffix_registry_lookup().
		 */
		const char *content_type = nullptr;

		const char *enotdir_uri = nullptr;
		const char *enotdir_path_info = nullptr;

		/**
		 * A pointer to the "previous" translate response, non-nullptr
		 * only if beng-proxy sends a second translate request with a
		 * CHECK packet.
		 */
		UniquePoolPtr<TranslateResponse> previous;

		/**
		 * This field holds a reference to the
		 * TranslateResponse::layout_items that
		 * request.layout_item points into.
		 */
		std::shared_ptr<std::vector<TranslationLayoutItem>> layout_items;

		/**
		 * Lease for the request.read_file pointer (refers to
		 * FileCache::Item).
		 */
		SharedLease read_file_lease;

		/**
		 * Number of LIKE_HOST packets followed so far.  This
		 * variable is used for loop detection.
		 */
		uint_least8_t n_like_host = 0;

		/**
		 * Number of CHECK packets followed so far.  This variable is
		 * used for loop detection.
		 */
		uint_least8_t n_checks = 0;

		uint_least8_t n_internal_redirects = 0;

		uint_least8_t n_read_file = 0;

		uint_least8_t n_path_exists = 0;

		/**
		 * Number of FILE_NOT_FOUND packets followed so far.  This
		 * variable is used for loop detection.
		 */
		uint_least8_t n_file_not_found = 0;

		/**
		 * Number of ENOTDIR packets followed so far.  This
		 * variable is used for loop detection.
		 */
		uint_least8_t n_enotdir = 0;

		/**
		 * Number of #TRANSLATE_DIRECTORY_INDEX packets followed so
		 * far.  This variable is used for loop detection.
		 */
		uint_least8_t n_directory_index = 0;

		uint_least8_t n_probe_path_suffixes = 0;

		/**
		 * Number of #TranslationCommand::SCRIPT_SUFFIX packets
		 * followed so far.  Used for loop detection.
		 */
		uint_least8_t n_script_suffix = 0;

		uint_least8_t n_chain = 0;

		/**
		 * Number of #TranslationCommand::LAYOUT packets
		 * followed so far.  Used for loop detection.
		 */
		uint_least8_t n_layout = 0;

		/**
		 * Did we see #TRANSLATE_WANT with #TRANSLATE_USER?  If so,
		 * and the user gets modified (see #user_modified), then we
		 * need to repeat the initial translation with the new user
		 * value.
		 */
		bool want_user = false;

		/**
		 * Did we receive #TRANSLATE_USER which modified the session's
		 * "user" attribute?  If so, then we need to repeat the
		 * initial translation with the new user value.
		 */
		bool user_modified = false;

		/**
		 * Has at least one INTERNAL_REDIRECT been seen?  This
		 * means that "request.uri" should not be used
		 * anymore.
		 */
		bool had_internal_redirect = false;

		bool auto_gzipped = false;

#ifdef HAVE_BROTLI
		bool auto_brotli_path = false, auto_brotli = false;
#endif

		// TODO make configurable (via translation protocol)
		const bool enable_metrics = true;

		bool HasAutoCompress() const noexcept {
#ifdef HAVE_BROTLI
			if (auto_brotli)
				return true;
#endif

			return response && response->HasAutoCompress();
		}

		/**
		 * Like HasAutoCompress(), but include additional
		 * checks whether auto-compression should be enabled
		 * for a specific file.
		 */
		[[gnu::pure]]
		bool HasFileAutoCompress(uint_least64_t size,
					 const char *effective_content_type) const noexcept;
	} translate;

	/**
	 * Area for handler-specific state variables.
	 */
	struct Handler {
		struct File {
			const FileAddress *address;

			/**
			 * The address that was opened in #fd or
			 * #error.
			 */
			const FileAddress *open_address = nullptr;

			SharedLease beneath_lease, base_lease, fd_lease;

			FileDescriptor base;

			/**
			 * The lease for #base; OpenBase() fills either
			 * #beneath_lease or #base_lease, never both.
			 */
			const SharedLease &GetBaseLease() const noexcept {
				return beneath_lease ? beneath_lease : base_lease;
			}

			/**
			 * If defined, then this is a O_RDONLY file
			 * descriptor for the file referred to by
			 * #base.
			 */
			FileDescriptor fd;

			/**
			 * If non-zero, then this is the error that
			 * occurred file trying to open the file.
			 */
			int error = 0;

			/**
			 * If #fd is defined, then this is a copy of
			 * its statx.
			 */
			struct statx stx;

			/**
			 * The absolute path of #base, remembered for
			 * StripBase().
			 */
			std::string_view base_path;

			/**
			 * The path of FileAddress::base relative to
			 * the #base FileDescriptor field.  This is
			 * non-empty if #base is actually a "BENEATH"
			 * directory.  This is inserted into relative
			 * paths passed to StripBase().
			 */
			std::string_view base_relative;

			struct Precompressed;
			UniquePoolPtr<Precompressed> precompressed;

			using OpenBaseCallback = void (Request:: *)(FileDescriptor fd, std::string_view strip_base) noexcept;
			OpenBaseCallback open_base_callback;

			using StatSuccessCallback = void (Request:: *)(const struct statx &st) noexcept;
			using StatErrorCallback = void (Request:: *)(int error) noexcept;

			StatSuccessCallback on_stat_success;
			StatErrorCallback on_stat_error;

			/**
			 * Clear #open_address, #fd, #error as if
			 * StatFileAddress() had never been called.
			 */
			void Close() noexcept;

			/**
			 * Release #base and the fields describing it
			 * as if OpenBase() had never been called.
			 */
			void CloseBase() noexcept;
		} file;
	} handler;

	/**
	 * A filter with TranslationCommand::FILTER_NO_BODY is
	 * running, and this response will be sent as soon as it
	 * finishes successfully.
	 */
	UniquePoolPtr<PendingResponse> pending_filter_response;

	/**
	 * This response is pending, waiting for the CHAIN translation
	 * request to be finished, so we know where to send it.
	 */
	UniquePoolPtr<PendingResponse> pending_chain_response;

	/**
	 * The response scheduled for submission by the a handler
	 * coroutine.  It will be submitted in the coroutine's
	 * completion handler.  This indirection is necessary because
	 * destroying this Request instance from inside a coroutine
	 * doesn't work, because it will also destruct the
	 * std::coroutine_handle inside the Co::InvokeTask.
	 */
	UniquePoolPtr<PendingResponse> co_response;

	/**
	 * The URI used for the cookie jar.  This is only used by
	 * proxy_handler().
	 */
	const char *cookie_uri;

	/**
	 * The product token (RFC 2616 3.8) being forwarded; nullptr if
	 * beng-proxy shall generate one.
	 */
	const char *product_token = nullptr;

	/**
	 * The "date" response header (RFC 2616 14.18) being forwarded;
	 * nullptr if beng-proxy shall generate one.
	 */
	const char *date = nullptr;

	/**
	 * An identifier for the source stream of the current
	 * transformation.  This is used by the filter cache to address
	 * resources.
	 */
	StringWithHash resource_tag{nullptr};

	/**
	 * The RECOVER_COOKIE value parsed from the session cookie.
	 * This value will be sent to the translation server in a
	 * TOKEN_AUTH request if there is no session.
	 *
	 * This field is set by LoadSession(), but only if a valid
	 * session was not found.
	 */
	const char *recover_session_from_cookie = nullptr;

	/**
	 * The RECOVER_COOKIE value to be included in the session
	 * cookie value.
	 *
	 * This field is initialized by ApplyTranslateSession().  It
	 * is only initialized if #send_session_cookie is true.
	 */
	const char *recover_session_to_cookie;

	SharedPoolPtr<WidgetContext> widget_context;

	/**
	 * A pointer to the request body, or nullptr if there is none.  Once
	 * the request body has been "used", this pointer gets cleared.
	 */
	UnusedHoldIstreamPtr request_body;

	/**
	 * This attribute remembers the previous status for
	 * ApplyFilterStatus().  Zero means the response was not generated
	 * by a filter.
	 */
	HttpStatus previous_status = {};

	/**
	 * The desired "SameSite" attribute for the session cookie.
	 * This gets initialized from
	 * BpConfig::session_cookie_same_site, but may be modified by
	 * translation responses.
	 */
	CookieSameSite session_cookie_same_site;

	/**
	 * Is this request "stateless", i.e. is session management
	 * disabled?  This is initialized by DetermineSession(), and
	 * may be disabled later by HandleTranslatedRequest().
	 */
	bool stateless = true;

	bool send_session_cookie = false;

	/**
	 * Shall the Set-Cookie2 header received from the next server be
	 * evaluated?
	 */
	bool collect_cookies = false;

	/**
	 * Flag used by HandleTokenAuth() /
	 * OnTokenAuthTranslateResponse() to decide whether a redirect
	 * is necessary.
	 */
	bool had_auth_token;

	/**
	 * Is the processor active, and is there a focused widget?
	 */
	bool processor_focus;

	/**
	 * Was the response already transformed?  The error document only
	 * applies to the original, untransformed response.
	 */
	bool transformed = false;

	/**
	 * Was a backend response not shareable with other clients
	 * (see IsSharedCacheable())?  If so, the #EncodingCache must
	 * not be used.
	 */
	bool not_shared_cacheable = false;

#ifndef NDEBUG
	bool response_sent = false;
#endif

	/**
	 * A handle to the Coroutine handling this request.
	 *
	 * If this is not set, then a "classic" handler runs using
	 * #cancel_ptr.
	 */
	Co::InvokeTask co_handler;

	CancellablePointer cancel_ptr;

public:
	Request(BpConnection &_connection,
		IncomingHttpRequest &_request,
		const StopwatchPtr &parent_stopwatch) noexcept;

	~Request() noexcept;

private:
	void Destroy() noexcept {
		this->~Request();
	}

	[[gnu::const]]
	TranslationService &GetTranslationService() const noexcept;

public:
	bool HasQueryString() const noexcept {
		return !dissected_uri.query.empty();
	}

	[[gnu::pure]]
	SocketAddress GetRemoteAdress() const noexcept;

	/**
	 * Determine the client address to be reported to the backend
	 * (e.g. as CGI REMOTE_ADDR).  This is the connection peer,
	 * unless a trusted proxy has sent "X-Forwarded-For".
	 */
	[[gnu::pure]]
	const char *GetRealRemoteHost() const noexcept;

	void HandleHttpRequest(CancellablePointer &caller_cancel_ptr) noexcept;

private:
	void ParseArgs() noexcept;

	void RepeatTranslation(UniquePoolPtr<TranslateResponse> response) noexcept;

	/**
	 * Submit the #TranslateResponse to the translation cache.
	 */
	void SubmitTranslateRequest() noexcept;

	bool ParseRequestUri() noexcept;

	void OnTranslateResponseAfterAuth(UniquePoolPtr<TranslateResponse> response) noexcept;
	void OnTranslateResponse2(UniquePoolPtr<TranslateResponse> &&response) noexcept;

	/**
	 * Enable the "stateless" flag, which disables session management
	 * permanently for this request.
	 */
	void MakeStateless() {
		session_id.Clear();
		stateless = true;
	}

public:
	[[gnu::pure]]
	bool HasValidCsrfToken() const noexcept;

	/**
	 * @return false if there is no valid token (an error response has
	 * already been sent then)
	 */
	bool CheckCsrfToken() noexcept;

private:
	void WriteCsrfToken(HttpHeaders &headers) noexcept;

	/**
	 * Apply and verify #TRANSLATE_REALM.
	 */
	void ApplyTranslateRealm(const TranslateResponse &response,
				 std::span<const std::byte> auth_base) noexcept;

	/**
	 * Copy the packets #TRANSLATE_SESSION, #TRANSLATE_USER,
	 * #TRANSLATE_LANGUAGE from the #TranslateResponse to the
	 * #session.
	 *
	 * @return the session
	 */
	RealmSessionLease ApplyTranslateSession(const TranslateResponse &response) noexcept;

	/**
	 * Apply session-specific data from the #TranslateResponse.  Returns
	 * the session object or nullptr.
	 */
	RealmSessionLease ApplyTranslateResponseSession(const TranslateResponse &response) noexcept;

	bool CheckHandleReadFile(const TranslateResponse &response) noexcept;
	bool CheckHandlePathExists(const TranslateResponse &response) noexcept;
	bool CheckHandleProbePathSuffixes(const TranslateResponse &response) noexcept;

	[[gnu::pure]]
	const char *CheckRedirectUri(const TranslateResponse &response) const noexcept;

	[[gnu::pure]]
	const char *CheckBounceUri(const TranslateResponse &response) const noexcept;

	UniquePoolPtr<PendingResponse> CheckRedirectBounceStatus(const TranslateResponse &response) noexcept;
	bool CheckHandleRedirectBounceStatus(const TranslateResponse &response) noexcept;

	/**
	 * Submit a redirect to the current request URI with a trailing slash.
	 */
	void RedirectWithTrailingSlash() noexcept;

	bool DoContentTypeLookup(const ResourceAddress &address) noexcept;

	/**
	 * Shall this file be executed?  If yes, repeat the
	 * translation with #TranslationCommand::SCRIPT_SUFFIX.
	 *
	 * @return true if the translation was repeated (or an error
	 * was dispatched)
	 */
	bool CheckHandleScriptSuffix(const ResourceAddress &address) noexcept;

	/**
	 * Forget the SCRIPT_SUFFIX verdict; it was about the file of
	 * one specific request URI which is about to be replaced.
	 */
	void ForgetScriptSuffix() noexcept {
		translate.request.script_suffix = nullptr;
		translate.n_script_suffix = 0;
	}

	/**
	 * The file was opened successfully; now apply the features
	 * which depend on its name suffix.
	 */
	void OnSuffixStat(const struct statx &st) noexcept;
	void OnSuffixStatError(int error) noexcept;

public:
	void OnAuthTranslateResponse(UniquePoolPtr<TranslateResponse> &&response) noexcept;
	void OnAuthTranslateError(std::exception_ptr ep) noexcept;

	void OnHttpAuthTranslateResponse(UniquePoolPtr<TranslateResponse> &&response) noexcept;
	void OnHttpAuthTranslateError(std::exception_ptr ep) noexcept;

	void OnTokenAuthTranslateResponse(UniquePoolPtr<TranslateResponse> &&response) noexcept;
	void OnTokenAuthTranslateError(std::exception_ptr ep) noexcept;

private:
	/**
	 * Handle #TRANSLATE_AUTH.
	 */
	void HandleAuth(UniquePoolPtr<TranslateResponse> response);

	/**
	 * Handle #TranslationCommand::TOKEN_AUTH.
	 */
	void HandleHttpAuth(UniquePoolPtr<TranslateResponse> response) noexcept;

	void HandleTokenAuth(UniquePoolPtr<TranslateResponse> response) noexcept;

	/**
	 * Do formal checks on a #FileAddress and send an error
	 * response if the address is not acceptable.
	 *
	 * @return true if the address is acceptable, false if an
	 * error response has been submitted (this #Request instance
	 * may be destroyed)
	 */
	[[nodiscard]]
	bool CheckFileAddress(const FileAddress &address) noexcept;

	[[nodiscard]]
	bool CheckFilePath(std::string_view path, bool relative) noexcept;

	[[nodiscard]]
	bool CheckDirectoryPath(std::string_view path) noexcept;

	bool EvaluateFileRequest(const struct statx &st,
				 struct file_request &file_request) noexcept;

	[[gnu::pure]]
	const char *GetFileContentType(const FileAddress &address) const noexcept;

	void DispatchFile(const char *path, FileDescriptor fd,
			  const struct statx &st, SharedLease &&lease,
			  const struct file_request &file_request) noexcept;

	bool DispatchCompressedFile(const char *path,
				    const struct statx &st,
				    std::string_view encoding,
				    UniqueFileDescriptor compressed_fd,
				    off_t compressed_size) noexcept;

	bool CheckCompressedFile(const char *path, std::string_view encoding) noexcept;

	bool CheckAutoCompressedFile(const char *path, std::string_view encoding,
				     std::string_view suffix) noexcept;

	bool EmulateModAuthEasy(const FileAddress &address,
				FileDescriptor fd,
				const struct statx &st,
				SharedLease &lease) noexcept;

	bool MaybeEmulateModAuthEasy(const FileAddress &address,
				     FileDescriptor fd,
				     const struct statx &st,
				     SharedLease &lease) noexcept;

	void HandleFileAddress(const FileAddress &address) noexcept;
	void HandleFileAddressAfterBase(FileDescriptor base, std::string_view strip_base) noexcept;
	void HandleFileAddress(const FileAddress &address,
			       FileDescriptor fd,
			       const struct statx &st,
			       SharedLease &&lease) noexcept;

	void OnStatOpenStatSuccess(FileDescriptor fd, const struct statx &st, SharedLease &&lease) noexcept;
	void OnStatOpenStatError(int error) noexcept;
	void StatFileAddressAfterBase(FileDescriptor base, std::string_view strip_base) noexcept;
	void StatFileAddress(const FileAddress &address,
			     Handler::File::StatSuccessCallback on_success,
			     Handler::File::StatErrorCallback on_error) noexcept;

	void HandlePathExists(const FileAddress &address) noexcept;
	void OnPathExistsStat(const struct statx &st) noexcept;
	void OnPathExistsStatError(int error) noexcept;

	/**
	 * Return a copy of the original request URI for forwarding to the
	 * next server.  This omits the beng-proxy request "arguments"
	 * (unless the translation server declared the "transparent"
	 * mode).
	 */
	[[gnu::pure]]
	const char *ForwardURI() const noexcept;

	/**
	 * Handle the request by forwarding it to the given address.
	 */
	void HandleProxyAddress() noexcept;

	/**
	 * Handle the request by forwarding it to the given address.
	 */
	void HandleAddress(const ResourceAddress &address);

	/**
	 * Complete #Translate::address with data which wasn't passed
	 * to the translation server (e.g. the query string) and
	 * calculate its id.
	 *
	 * @return false on error (a response has been dispatched)
	 */
	bool CompleteAddress(const TranslateResponse &response) noexcept;

	/**
	 * Called by HandleTranslatedRequest() with the #TranslateResponse
	 * copy.
	 */
	void HandleTranslatedRequest2(const TranslateResponse &response) noexcept;

	void HandleTranslatedRequest(UniquePoolPtr<TranslateResponse> response) noexcept;

	void HandleChainResponse(UniquePoolPtr<TranslateResponse> response) noexcept;

	bool IsTransformationEnabled() const noexcept {
		return !translate.response->views.empty() &&
			!translate.response->views.front().transformations.empty();
	}

	/**
	 * Returns true if the first transformation (if any) is the
	 * processor.
	 */
	bool IsProcessorFirst() const noexcept {
		return IsTransformationEnabled() &&
			translate.response->views.front().transformations.front().type == Transformation::Type::PROCESS;
	}

	bool IsProcessorEnabled() const noexcept;

	bool HasTransformations() const noexcept {
		return !translate.transformations.empty() ||
			!translate.suffix_transformations.empty();
	}

public:
	void CancelTransformations() noexcept {
		translate.transformations.clear();
		translate.suffix_transformations.clear();
	}

private:
	void CancelChainAndTransformations() noexcept {
		CancelTransformations();
		translate.chain = {};
	}

	bool IsDirect(uint_least64_t size, const char *content_type) const noexcept {
		return !HasTransformations() &&
			translate.chain.data() == nullptr &&
			!translate.HasFileAutoCompress(size, content_type);
	}

	const Transformation *PopTransformation() noexcept {
		if (!translate.suffix_transformations.empty()) {
			const auto &result = translate.suffix_transformations.front();
			translate.suffix_transformations.pop_front();
			return &result;
		} else if (!translate.transformations.empty()) {
			const auto &result = translate.transformations.front();
			translate.transformations.pop_front();
			return &result;
		} else
			return nullptr;
	}

	/**
	 * Discard the request body if it was not used yet.  Call this
	 * before sending the response to the HTTP server library.
	 */
	void DiscardRequestBody() noexcept {
		request_body.Clear();
	}

	[[gnu::pure]]
	std::string_view GetCookieSessionId() noexcept;

	SessionLease LoadSession(std::string_view _session_id) noexcept;

	void DetermineSession() noexcept;

	SessionLease GetSession() const noexcept;

public:
	RealmSessionLease GetRealmSession() const noexcept;

private:
	SessionLease MakeSession() noexcept;
	RealmSessionLease MakeRealmSession() noexcept;

	void IgnoreSession() noexcept;
	void DiscardSession() noexcept;
	void DiscardRealmSession() noexcept;

	/**
	 * Is the HTTP connection from the browser encrypted with
	 * HTTPS/SSL/TLS?
	 *
	 * Note: this ignores the deprecated "SCHEME" translation
	 * response packet.
	 */
	[[gnu::pure]]
	bool IsHttps() const noexcept;

	/**
	 * Determine the URI scheme to build absolute external URIs to
	 * this server, e.g. "https" or "http".
	 */
	[[gnu::pure]]
	const char *GetExternalUriScheme(const TranslateResponse &tr) const noexcept;

	/**
	 * Determine the URI host (and port) to build absolute
	 * external URIs to this server, e.g. "www.example.com:80".
	 */
	[[gnu::pure]]
	const char *GetExternalUriHost(const TranslateResponse &tr) const noexcept;

	const char *GetCookieURI() const noexcept {
		return cookie_uri;
	}

	const char *GetCookieHost() const noexcept;
	void CollectCookies(const StringMap &headers) noexcept;

	StringMap ForwardRequestHeaders(const StringMap &src,
					bool exclude_host,
					bool with_body,
					bool forward_charset,
					bool forward_encoding,
					bool forward_range,
					const HeaderForwardSettings &settings,
					const char *host_and_port,
					const char *uri) noexcept;

public:
	StringMap ForwardResponseHeaders(HttpStatus status,
					 const StringMap &src,
					 const char *(*relocate)(const char *uri,
								 void *ctx) noexcept,
					 void *relocate_ctx,
					 const HeaderForwardSettings &settings) noexcept;

	void DispatchResponseDirect(HttpStatus status, HttpHeaders headers,
				    UnusedIstreamPtr body) noexcept;

	void DispatchResponse(HttpStatus status, HttpHeaders &&headers,
			      UnusedIstreamPtr body) noexcept;

	void DispatchResponse(PendingResponse &&response) noexcept;
	void DispatchResponse(UniquePoolPtr<PendingResponse> response) noexcept;

	/**
	 * Dispatch an error generated by beng-proxy internally.  This
	 * may skip things like filters.
	 */
	void DispatchError(HttpStatus status, HttpHeaders &&headers,
			   UnusedIstreamPtr body) noexcept;

	void DispatchError(HttpStatus status, HttpHeaders &&headers,
			   std::nullptr_t) noexcept {
		DispatchError(status, std::move(headers), UnusedIstreamPtr());
	}

	void DispatchError(HttpStatus status, std::string_view msg) noexcept;

	void DispatchError(HttpStatus status) noexcept;

	void DispatchError(HttpStatus status, HttpHeaders &&headers,
			   std::string_view msg) noexcept;

	void DispatchRedirect(HttpStatus status, std::string_view location,
			      std::string_view msg) noexcept;

	void DispatchMethodNotAllowed(const char *allow) noexcept;

private:
	::ForwardRequest ForwardRequest(const HeaderForwardSettings &header_forward,
					bool exclude_host) noexcept;

	SharedPoolPtr<WidgetContext> MakeWidgetContext() noexcept;

	void ApplyAutoCompress(HttpHeaders &response_headers,
			       UnusedIstreamPtr &response_body) noexcept;
	UnusedIstreamPtr AutoDeflate(HttpStatus status,
				     HttpHeaders &response_headers,
				     UnusedIstreamPtr response_body) noexcept;

	SharedPoolPtr<WidgetContext> NewWidgetContext() const noexcept;

	void InvokeXmlProcessor(HttpStatus status,
				StringMap &response_headers,
				UnusedIstreamPtr response_body,
				const Transformation &transformation) noexcept;

	void HandleProxyWidget(UnusedIstreamPtr body,
			       Widget &widget, const WidgetRef *proxy_ref,
			       SharedPoolPtr<WidgetContext> ctx,
			       unsigned options) noexcept;

	void InvokeCssProcessor(HttpStatus status,
				StringMap &response_headers,
				UnusedIstreamPtr response_body,
				const Transformation &transformation) noexcept;

	void InvokeTextProcessor(HttpStatus status,
				 StringMap &response_headers,
				 UnusedIstreamPtr response_body) noexcept;

	void ApplyFilter(HttpStatus status, StringMap &&headers2,
			 UnusedIstreamPtr body,
			 const FilterTransformation &filter) noexcept;

	void ApplyTransformation(HttpStatus status, StringMap &&headers,
				 UnusedIstreamPtr response_body,
				 const Transformation &transformation) noexcept;

	/**
	 * Callback for forward_response_headers().
	 */
	static const char *RelocateCallback(const char *const uri,
					    void *ctx) noexcept;

	/**
	 * Generate additional response headers as needed.
	 */
	void MoreResponseHeaders(HttpHeaders &headers) const noexcept;

	/**
	 * Generate the Set-Cookie response header for the given request.
	 */
	void GenerateSetCookie(GrowingBuffer &headers) noexcept;

	/**
	 * @return true if the given exception is a
	 * #HttpMessageResponse and the response has been dispatched
	 * (and this #Request instance has been destroyed), false if
	 * not (a response still needs to be dispatched)
	 */
	bool DispatchHttpMessageResponse(std::exception_ptr e) noexcept;

public:
	void LogDispatchError(HttpStatus status, std::string_view log_msg,
			      unsigned log_level=2) noexcept;

	void LogDispatchError(HttpStatus status, std::string_view msg,
			      std::string_view log_msg,
			      unsigned log_level=2) noexcept;

	void LogDispatchError(std::exception_ptr ep) noexcept;

	void LogDispatchError(HttpStatus status, std::string_view msg,
			      std::exception_ptr ep,
			      unsigned log_level=2) noexcept;

	void LogDispatchErrno(int error, std::string_view msg) noexcept;

private:
	/**
	 * Coroutine glue method used by CoStart().
	 */
	Co::InvokeTask CoRun(Co::Task<PendingResponse> task);

	/**
	 * Let the given coroutine handle the request.  The returned
	 * #PendingResponse will be passed to DispatchResponse().
	 */
	void CoStart(Co::Task<PendingResponse> task) noexcept;

	/**
	 * Overload with a custom completion handler.
	 */
	void CoStart(Co::Task<PendingResponse> task,
		     BoundMethod<void(std::exception_ptr &&) noexcept> on_completion) noexcept;

	/**
	 * Default completion handler for CoStart() which calls
	 * DispatchResponse() or DispatchError().
	 */
	void OnCoCompletion(std::exception_ptr &&error) noexcept;

	/**
	 * Asks the translation server for an error document, and submits it
	 * to InvokeResponse().  If there is no error document, or the
	 * error document resource fails, it resubmits the original response.
	 *
	 * @param error_document the payload of the #TRANSLATE_ERROR_DOCUMENT
	 * translate response packet
	 */
	Co::Task<PendingResponse> DispatchErrdocResponse(std::span<const std::byte> error_document);

	void OnErrdocCompletion(std::exception_ptr &&e) noexcept;

	/* FILE_DIRECTORY_INDEX handler */

	/**
	 * The #TranslateResponse contains #TRANSLATE_DIRECTORY_INDEX.
	 * Check if the file is a directory, and if it is,
	 * retranslate.
	 */
	void CheckDirectoryIndex(UniquePoolPtr<TranslateResponse> response) noexcept;
	void CheckDirectoryIndex(UniquePoolPtr<TranslateResponse> _response, FileDescriptor base) noexcept;
	void CheckDirectoryIndex(UniquePoolPtr<TranslateResponse> response, FileAt file) noexcept;
	void OnDirectoryIndexBaseOpen(FileDescriptor fd, std::string_view strip_base) noexcept;
	void OnDirectoryIndexStat(const struct statx &st) noexcept;
	void OnDirectoryIndexStatError(int error) noexcept;
	void SubmitDirectoryIndex(const TranslateResponse &response) noexcept;

	/* FILE_NOT_FOUND handler */

	void CheckFileNotFound(UniquePoolPtr<TranslateResponse> response) noexcept;
	void CheckFileNotFound(UniquePoolPtr<TranslateResponse> response, FileDescriptor base) noexcept;
	void CheckFileNotFound(UniquePoolPtr<TranslateResponse> response, FileAt file) noexcept;
	void OnFileNotFoundBaseOpen(FileDescriptor fd, std::string_view strip_base) noexcept;
	void OnFileNotFoundStat(const struct statx &st) noexcept;
	void OnFileNotFoundStatError(int error) noexcept;
	void SubmitFileNotFound(const TranslateResponse &response) noexcept;

	/* FILE_ENOTDIR handler */

	bool SubmitEnotdir(const TranslateResponse &response) noexcept;

	void OnEnotdirStat(const struct statx &st) noexcept;
	void OnEnotdirStatError(int error) noexcept;

	void OnEnotdirBaseOpen(FileDescriptor fd, std::string_view strip_base) noexcept;

	/**
	 * The #TranslateResponse contains #TRANSLATE_ENOTDIR.  Check this
	 * condition and retranslate.
	 */
	void CheckFileEnotdir(UniquePoolPtr<TranslateResponse> response) noexcept;
	void CheckFileEnotdir(UniquePoolPtr<TranslateResponse> _response, FileAt file) noexcept;

	void OnTranslateResponseAfterEnotdir(UniquePoolPtr<TranslateResponse> response) noexcept;
	void OnTranslateResponseAfterFileNotFound(UniquePoolPtr<TranslateResponse> response) noexcept;
	void OnTranslateResponseAfterDirectoryIndex(UniquePoolPtr<TranslateResponse> _response) noexcept;

	/**
	 * Append the ENOTDIR PATH_INFO to the resource address.
	 */
	void ApplyFileEnotdir() noexcept;

	void OnBaseOpen(FileDescriptor fd, const struct statx &stx, SharedLease &&_lease) noexcept;
	void OnBaseOpenError(int error) noexcept {
		LogDispatchErrno(error, "Failed to open file");
	}

	void OnBeneathOpen(FileDescriptor fd, const struct statx &stx, SharedLease &&_lease) noexcept;

	void OpenBeneath(const FileAddress &address,
			 Handler::File::OpenBaseCallback callback) noexcept;

	void OpenBase(std::string_view path,
		      Handler::File::OpenBaseCallback callback) noexcept;

	void OpenBase(const FileAddress &address,
		      Handler::File::OpenBaseCallback callback) noexcept;

	void OpenBase(const ResourceAddress &address,
		      Handler::File::OpenBaseCallback callback) noexcept;

	void OpenBase(const TranslateResponse &response,
		      Handler::File::OpenBaseCallback callback) noexcept;

	/**
	 * Try to convert the specified absolute path to a path
	 * relative to the current base (or "beneath") path.  This is
	 * needed because RESOLVE_BENEATH disallows absolute paths
	 * completely.
	 */
	[[gnu::pure]]
	const char *StripBase(const char *path) const noexcept;

	void ProbePrecompressed(FileDescriptor fd, const struct statx &st, SharedLease &&lease) noexcept;
	void ProbeNextPrecompressed() noexcept;
	void OnPrecompressedOpenStat(UniqueFileDescriptor fd,
				     struct statx &st) noexcept;
	void OnPrecompressedOpenStatError(int error) noexcept;

	/* virtual methods from class Cancellable */
	void Cancel() noexcept override {
		DiscardRequestBody();

		if (co_handler)
			/* stop the coroutine */
			co_handler = {};
		else
			/* forward the abort to the http_server library */
			cancel_ptr.Cancel();

		Destroy();
	}

	/* virtual methods from TranslateHandler */
	void OnTranslateResponse(UniquePoolPtr<TranslateResponse> response) noexcept override;
	void OnTranslateError(std::exception_ptr error) noexcept override;

	/* virtual methods from class HttpResponseHandler */
	void OnHttpResponse(HttpStatus status, StringMap &&headers,
			    UnusedIstreamPtr body) noexcept override;
	void OnHttpError(std::exception_ptr ep) noexcept override;

	/* handler methods for UringOpenStat() */
	void OnOpenStat(FileDescriptor fd, const struct statx &stx, SharedLease &&_lease) noexcept;
	void OnOpenStatError(int error) noexcept;

	/* virtual methods from class SuffixRegistryHandler */
	void OnSuffixRegistrySuccess(SuffixRegistryResult &&result) noexcept override;
	void OnSuffixRegistryError(std::exception_ptr ep) noexcept override;
};
