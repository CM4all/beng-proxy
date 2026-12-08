// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#pragma once

#include "util/TagStructs.hxx"

#include <cstddef>
#include <span>
#include <string_view>

class AllocatorPtr;
class MatchData;

/**
 * The address of a local static file.
 */
struct FileAddress {
	const char *path;
	const char *append_path = nullptr;
	const char *gzipped = nullptr;

	/**
	 * Limit file access to files beneath this directory.
	 */
	const char *beneath = nullptr;

	/**
	 * Absolute path of a directory below which the other paths
	 * (#path, #gzipped) are located.
	 */
	const char *base = nullptr;

	const char *content_type = nullptr;

	std::span<const std::byte> content_type_lookup{};

	/**
	 * A null-separated list of file name suffixes (without the
	 * dot) which shall be executed instead of being delivered.
	 */
	std::string_view script_suffixes{};

	bool auto_gzipped = false;

	bool auto_brotli_path = false;

	/**
	 * The value of #TRANSLATE_EXPAND_PATH.  Only used by the
	 * translation cache.
	 */
	bool expand_path = false;

	/**
	 * @param _path the new path pointer (taken as-is, no deep copy)
	 */
	explicit constexpr FileAddress(const char *_path) noexcept
		:path(_path)
	{
	}

	FileAddress(ShallowCopy, const FileAddress &src) noexcept
		:FileAddress(src) {}

	/**
	 * Copy from an existing #FileAddress instance, but override the
	 * path.
	 *
	 * @param _path the new path pointer (taken as-is, no deep copy)
	 */
	FileAddress(AllocatorPtr alloc, const FileAddress &src,
		    const char *_path) noexcept;

	FileAddress(AllocatorPtr alloc, const FileAddress &src) noexcept;

private:
	constexpr FileAddress(const FileAddress &) noexcept = default;

public:
	FileAddress &operator=(const FileAddress &) = delete;

	[[gnu::pure]]
	bool HasQueryString() const noexcept {
		return false;
	}

	/**
	 * Throws std::runtime_error on error.
	 */
	void Check() const;

	[[gnu::pure]]
	bool IsValidBase() const noexcept;

	bool SplitBase(AllocatorPtr alloc, std::string_view suffix) noexcept;

	FileAddress *SaveBase(AllocatorPtr alloc,
			      std::string_view suffix) const noexcept;
	FileAddress *LoadBase(AllocatorPtr alloc,
			      std::string_view suffix) const noexcept;

	/**
	 * Does this address need to be expanded with Expand()?
	 */
	[[gnu::pure]]
	bool IsExpandable() const noexcept;

	/**
	 * Throws std::runtime_error on error.
	 */
	void Expand(AllocatorPtr alloc, const MatchData &match_data);

	/**
	 * Finalize pending edits to this object before it will be used.
	 */
	void Finalize(AllocatorPtr alloc) noexcept;
};
