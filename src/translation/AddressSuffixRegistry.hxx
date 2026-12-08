// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#pragma once

struct ResourceAddress;
class AllocatorPtr;
class TranslationService;
class SuffixRegistryHandler;
class StopwatchPtr;
class CancellablePointer;

/**
 * Does this address have a feature which depends on the file name
 * suffix?  Those require the file to be opened first.
 */
[[gnu::pure]]
bool
HasSuffixLookup(const ResourceAddress &address) noexcept;

/**
 * Does this address refer to a file whose name suffix is listed in
 * #FileAddress::script_suffixes?
 *
 * @return the suffix (without the dot) or nullptr
 */
[[gnu::pure]]
const char *
GetScriptSuffix(const ResourceAddress &address) noexcept;

/**
 * Interface for Content-Types managed by the translation server.
 */
bool
suffix_registry_lookup(AllocatorPtr alloc, TranslationService &service,
		       const ResourceAddress &address,
		       const StopwatchPtr &parent_stopwatch,
		       SuffixRegistryHandler &handler,
		       CancellablePointer &cancel_ptr) noexcept;
