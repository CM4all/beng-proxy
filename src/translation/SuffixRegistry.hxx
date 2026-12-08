// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#pragma once

#include "http/Status.hxx"
#include "util/IntrusiveForwardList.hxx"

#include <cstddef>
#include <exception>
#include <span>

class AllocatorPtr;
class TranslationService;
class StopwatchPtr;
class CancellablePointer;
struct Transformation;

/**
 * The translation server's answer about one file type.
 */
struct SuffixRegistryResult {
	const char *content_type;

	/**
	 * The optional error message body for #status.
	 */
	const char *message;

	/**
	 * An optional #Transformation chain for all files of this
	 * type.
	 */
	IntrusiveForwardList<Transformation> transformations;

	/**
	 * If this is not zero, then files of this type shall not be
	 * served; generate an error response instead.
	 */
	HttpStatus status;

	bool auto_gzipped, auto_brotli_path, auto_brotli;
};

class SuffixRegistryHandler {
public:
	virtual void OnSuffixRegistrySuccess(SuffixRegistryResult &&result) noexcept = 0;

	virtual void OnSuffixRegistryError(std::exception_ptr ep) noexcept = 0;
};

/**
 * Interface for Content-Types managed by the translation server.
 */
void
suffix_registry_lookup(AllocatorPtr alloc,
		       TranslationService &service,
		       std::span<const std::byte> payload,
		       const char *suffix,
		       const StopwatchPtr &parent_stopwatch,
		       SuffixRegistryHandler &handler,
		       CancellablePointer &cancel_ptr) noexcept;
