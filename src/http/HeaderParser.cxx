// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "HeaderParser.hxx"
#include "pool/pool.hxx"
#include "strmap.hxx"
#include "memory/GrowingBuffer.hxx"
#include "http/HeaderName.hxx"
#include "http/HeaderValue.hxx"
#include "util/IterableSplitString.hxx"
#include "util/StaticFifoBuffer.hxx"
#include "util/StringCompare.hxx"
#include "util/StringSplit.hxx"
#include "util/StringStrip.hxx"
#include "AllocatorPtr.hxx"

#include <algorithm>

#include <string.h>

bool
header_parse_line(AllocatorPtr alloc, StringMap &headers,
		  std::string_view line) noexcept
{
	auto [name, value] = Split(line, ':');

	if (value.data() == nullptr ||
	    !http_header_name_valid(name) ||
	    !IsValidHttpHeaderValue(value)) [[unlikely]]
		return false;

	value = StripLeft(value);
	while (value.ends_with(' ') || value.ends_with('\t'))
		value.remove_suffix(1);

	headers.Add(alloc, alloc.DupToLower(name), alloc.DupZ(value));
	return true;
}

void
header_parse_buffer(AllocatorPtr alloc, StringMap &headers,
		    GrowingBuffer &&_gb) noexcept
{
	GrowingBufferReader reader(std::move(_gb));
	bool drained = false;

	StaticFifoBuffer<char, 4096> buffer;

	while (true) {
		/* copy gb to buffer */

		bool buffer_full = false;

		if (!drained) {
			auto w = buffer.Write();
			if (w.empty()) {
				buffer_full = true;
			} else {
				auto src = reader.Read();
				if (!src.empty()) {
					size_t nbytes = std::min(src.size(),
								 w.size());
					memcpy(w.data(), src.data(), nbytes);
					buffer.Append(nbytes);
					reader.Consume(nbytes);
				} else
					drained = true;
			}
		}

		/* parse lines from the buffer */

		auto r = buffer.Read();
		if (r.empty() && drained)
			break;

		const char *const src = (const char *)r.data();
		const char *const end = src + r.size();
		const char *p = src;

		while (true) {
			p = StripLeft(p, end);

			const char *eol = std::find(p, end, '\n');
			const bool found_newline = eol != end;

			const char *next;

			if (found_newline)
				next = eol + 1;
			else if (drained)
				/* unterminated last line */
				next = eol;
			else
				/* wait for more data */
				break;

			while (eol > p && eol[-1] == '\r')
				--eol;

			header_parse_line(alloc, headers, {p, eol});

			p = next;

			if (!found_newline)
				/* unterminated last line */
				break;
		}

		if (p > src)
			buffer.Consume(p - src);
		else if (buffer_full)
			/* the buffer is full, but it contains no
			   newline: this header line is too long to be
			   parsed; give up instead of spinning
			   forever */
			break;
	}
}

[[gnu::pure]]
static std::string_view
IsHeaderLineNamed(std::string_view line, std::string_view name) noexcept
{
	if (!SkipPrefix(line, name))
		return {};

	line = StripLeft(line);
	if (line.empty() || line.front() != ':')
		return {};

	std::string_view value = StripLeft(line.substr(1));

	if (value.ends_with('\r'))
		value.remove_suffix(1);

	return value;
}

std::string_view
header_parse_find(std::string_view haystack, std::string_view name) noexcept
{
	for (const std::string_view line : IterableSplitString(haystack, '\n')) {
		if (auto value = IsHeaderLineNamed(line, name); value.data() != nullptr)
			return value;
	}

	return {};
}
