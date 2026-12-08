// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "Request.hxx"
#include "Instance.hxx"
#include "translation/Response.hxx"
#include "file/Address.hxx"
#include "cgi/Address.hxx"
#include "http/local/Address.hxx"
#include "http/IncomingRequest.hxx"
#include "pool/pool.hxx"
#include "io/FileAt.hxx"
#include "uri/Verify.hxx"
#include "util/StringSplit.hxx"
#include "AllocatorPtr.hxx"

#include <assert.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <errno.h>

[[gnu::pure]]
static const char *
get_file_path(const TranslateResponse &response)
{
	if (response.test_path != nullptr)
		return response.test_path;

	return response.address.GetFileOrExecutablePath();
}

inline bool
Request::SubmitEnotdir(const TranslateResponse &response) noexcept
{
	if (++translate.n_enotdir > 20) {
		LogDispatchError(HttpStatus::BAD_GATEWAY,
				 "Got too many consecutive ENOTDIR packets",
				 1);
		return false;
	}

	translate.request.enotdir = response.enotdir;

	if (translate.enotdir_uri == nullptr) {
		translate.request.uri = translate.enotdir_uri =
			p_strdup(&pool, translate.request.uri);
		translate.enotdir_path_info = translate.enotdir_uri +
			strlen(translate.enotdir_uri);
	}

	const char *const uri = translate.enotdir_uri;

	const char *slash = (const char *)
		memrchr(uri, '/', translate.enotdir_path_info - uri);
	if (slash == nullptr || slash == uri)
		return true;

	const AllocatorPtr alloc{pool};

	if (!response.unsafe_base &&
	    !uri_path_verify_paranoid(std::string_view{slash})) {
		LogDispatchError(HttpStatus::BAD_REQUEST,
				 "Malformed URI", 1);
		return false;
	}

	translate.request.uri = alloc.DupZ({uri, slash});
	translate.enotdir_path_info = slash;

	ForgetScriptSuffix();

	/* since the request URI was modified, we need to restart the
	   LAYOUT translation */
	translate.request.layout = {};
	translate.request.layout_item = nullptr;
	/* also clear the n_layout counter because we're about to
	   start a new LAYOUT lookup */
	translate.n_layout = 0;

	SubmitTranslateRequest();
	return false;
}

inline void
Request::OnEnotdirStat(const struct statx &st) noexcept
{
	assert(translate.pending_response);

	if (!S_ISDIR(st.stx_mode) &&
	    translate.pending_response->address.type == ResourceAddress::Type::LOCAL) {
		const auto &response = *translate.pending_response;
		const auto &address = response.address.GetFile();
		const std::string_view path{address.path};
		assert(!path.empty());

		if (path.back() == '/') {
			/* this trailing slash was stripped by
			  StatFileAddressAfterBase(), but since this
			  turns out to not be a directory, we handle
			  this as if it were ENOTDIR */

			if (!SubmitEnotdir(response))
				return;
		}
	}

	OnTranslateResponseAfterEnotdir(std::move(translate.pending_response));
}

inline void
Request::OnEnotdirStatError(int error) noexcept
{
	assert(translate.pending_response);

	switch (error) {
	case ENOTDIR:
		if (!SubmitEnotdir(*translate.pending_response))
			return;

		break;

	case ENOENT:
		/* the file does not exist; the file handler will
		   generate the error response */
		break;

	default:
		/* we don't know whether this is a directory */
		LogDispatchErrno(error, "Failed to check file");
		return;
	}

	OnTranslateResponseAfterEnotdir(std::move(translate.pending_response));
}

inline void
Request::CheckFileEnotdir(UniquePoolPtr<TranslateResponse> _response, FileAt file) noexcept
{
	assert(_response);

	translate.pending_response = std::move(_response);

	instance.uring.Stat(file, AT_STATX_DONT_SYNC, STATX_TYPE,
			    BIND_THIS_METHOD(OnEnotdirStat),
			    BIND_THIS_METHOD(OnEnotdirStatError),
			    cancel_ptr);
}

void
Request::OnEnotdirBaseOpen(FileDescriptor fd, [[maybe_unused]] std::string_view strip_base) noexcept
{
	assert(translate.pending_response);

	const auto &response = *translate.pending_response;

	const char *path = get_file_path(response);
	if (path == nullptr) {
		LogDispatchError(HttpStatus::BAD_GATEWAY,
				 "Resource address not compatible with ENOTDIR",
				 1);
		return;
	}

	CheckFileEnotdir(std::move(translate.pending_response),
			 {fd, StripBase(path)});
}

void
Request::CheckFileEnotdir(UniquePoolPtr<TranslateResponse> _response) noexcept
{
	assert(_response);

	const auto &response = *_response;

	assert(response.enotdir.data() != nullptr);

	translate.pending_response = std::move(_response);

	if (response.test_path != nullptr ||
	    response.address.type != ResourceAddress::Type::LOCAL)
		OpenBase(response, &Request::OnEnotdirBaseOpen);
	else
		StatFileAddress(response.address.GetFile(),
				&Request::OnEnotdirStat,
				&Request::OnEnotdirStatError);
}

void
Request::ApplyFileEnotdir() noexcept
{
	if (translate.enotdir_path_info != nullptr) {
		/* append the path_info to the resource address */

		auto address =
			translate.address.Apply(pool, translate.enotdir_path_info);
		if (address.IsDefined()) {
			translate.address = std::move(address);

			/* recalculate the address_id after editing
			   the ResourceAddress */
			translate.address_id = StringWithHash{nullptr};
			resource_tag = translate.address.GetId(pool);
		}
	}
}
