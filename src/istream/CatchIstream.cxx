// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "CatchIstream.hxx"
#include "ForwardIstream.hxx"
#include "UnusedPtr.hxx"
#include "Bucket.hxx"
#include "New.hxx"

#include <array>
#include <memory>

#include <assert.h>

class CatchIstream final : public ForwardIstream {
	/**
	 * This much data was announced by our input, either by
	 * GetAvailable(), OnData() or OnDirect().
	 */
	uint_least64_t available = 0;

	/**
	 * The amount of data passed to OnData(), minus the number of
	 * bytes consumed by it.  The next call must be at least this big.
	 */
	std::size_t chunk = 0;

	const BoundMethod<std::exception_ptr(std::exception_ptr ep) noexcept> callback;

public:
	CatchIstream(struct pool &_pool, UnusedIstreamPtr _input,
		     BoundMethod<std::exception_ptr(std::exception_ptr ep) noexcept> _callback) noexcept
		:ForwardIstream(_pool, std::move(_input)),
		 callback(_callback) {}

	void SendSpace() noexcept;

	/* virtual methods from class Istream */

	IstreamLength _GetLength() noexcept override;
	void _Read() noexcept override;
	void _FillBucketList(IstreamBucketList &list) override;
	ConsumeBucketResult _ConsumeBucketList(std::size_t nbytes) noexcept override;
	void _ConsumeDirect(std::size_t nbytes) noexcept override;

	/* virtual methods from class IstreamHandler */

	std::size_t OnData(std::span<const std::byte> src) noexcept override;
	void OnError(std::exception_ptr &&ep) noexcept override;
};

static constexpr auto
MakeSpaceArray() noexcept
{
	std::array<std::byte, 1024> result;
	result.fill(static_cast<std::byte>(' '));
	return result;
}

static constexpr auto space = MakeSpaceArray();

void
CatchIstream::SendSpace() noexcept
{
	assert(!HasInput());
	assert(available > 0);
	assert(std::cmp_less_equal(chunk, available));

	if (chunk > space.size()) {
		/* never offer more than was announced */
		const std::size_t size = std::cmp_less(chunk, available)
			? chunk
			: static_cast<std::size_t>(available);

		std::unique_ptr<char[]> buffer(new char[size]);
		std::fill_n(buffer.get(), size, ' ');
		std::size_t nbytes = ForwardIstream::OnData(std::as_bytes(std::span{buffer.get(), size}));
		if (nbytes == 0)
			return;

		chunk -= nbytes;
		available -= nbytes;

		if (available == 0) {
			DestroyEof();
			return;
		}

		if (chunk > 0)
			return;
	}

	do {
		std::size_t length;
		if (available >= space.size())
			length = space.size();
		else
			length = (std::size_t)available;

		std::size_t nbytes = ForwardIstream::OnData(std::span{space}.first(length));
		if (nbytes == 0)
			return;

		available -= nbytes;

		if (nbytes < chunk)
			chunk -= nbytes;
		else
			chunk = 0;

		if (nbytes < length)
			return;
	} while (available > 0);

	DestroyEof();
}

void
CatchIstream::_ConsumeDirect(std::size_t nbytes) noexcept
{
	ForwardIstream::_ConsumeDirect(nbytes);

	if (std::cmp_less(nbytes, available))
		available -= nbytes;
	else
		available = 0;

	if (nbytes < chunk)
		chunk -= nbytes;
	else
		chunk = 0;
}

/*
 * istream handler
 *
 */

std::size_t
CatchIstream::OnData(std::span<const std::byte> src) noexcept
{
	if (std::cmp_greater(src.size(), available))
		available = src.size();

	if (src.size() > chunk)
		chunk = src.size();

	std::size_t nbytes = ForwardIstream::OnData(src);
	if (nbytes > 0) {
		if (std::cmp_less(nbytes, available))
			available -= nbytes;
		else
			available = 0;

		chunk -= nbytes;
	}

	return nbytes;
}

void
CatchIstream::OnError(std::exception_ptr &&ep) noexcept
{
	ep = callback(std::move(ep));
	if (ep) {
		/* forward error to our handler */
		ForwardIstream::OnError(std::move(ep));
		return;
	}

	/* the error has been handled by the callback, and he has disposed
	   it */

	ClearInput();

	if (available > 0)
		/* according to a previous call to method "available", there
		   is more data which we must provide - fill that with space
		   characters */
		SendSpace();
	else
		DestroyEof();
}

/*
 * istream implementation
 *
 */

IstreamLength
CatchIstream::_GetLength() noexcept
{
	if (HasInput()) {
		const auto result = ForwardIstream::_GetLength();
		if (result.length > available)
			available = result.length;

		return result;
	} else
		return {.length = available, .exhaustive = true};
}

void
CatchIstream::_Read() noexcept
{
	if (HasInput())
		ForwardIstream::_Read();
	else if (available == 0)
		DestroyEof();
	else
		SendSpace();
}

static void
PushSpaceBuckets(IstreamBucketList &list, uint_least64_t remaining) noexcept
{
	if (remaining == 0)
		return;

	while (!list.IsFull()) {
		if (remaining <= space.size()) {
			list.Push(std::span{space}.first(remaining));
			return;
		}

		list.Push(std::span{space});
		remaining -= space.size();
	}

	list.SetTruncated();
}

void
CatchIstream::_FillBucketList(IstreamBucketList &list)
{
	if (!HasInput()) {
		PushSpaceBuckets(list, available);
		return;
	}

	try {
		IstreamBucketList sub;
		input.FillBucketList(sub);

		if (const auto buffer_size = sub.GetTotalBufferSize();
		    std::cmp_greater(buffer_size, available))
			available = buffer_size;

		list.SpliceFrom(std::move(sub));
	} catch (...) {
		if (auto error = callback(std::current_exception())) {
			Destroy();
			std::rethrow_exception(std::move(error));
		}

		PushSpaceBuckets(list, available);
	}
}

Istream::ConsumeBucketResult
CatchIstream::_ConsumeBucketList(std::size_t nbytes) noexcept
{
	if (!HasInput()) {
		const std::size_t consumed = std::cmp_less(nbytes, available)
			? nbytes
			: static_cast<std::size_t>(available);

		available -= consumed;

		/* #chunk must never exceed #available; SendSpace()
		   relies on that */
		if (consumed < chunk)
			chunk -= consumed;
		else
			chunk = 0;

		Consumed(consumed);
		return {.consumed = consumed, .eof = available == 0};
	}

	auto result = ForwardIstream::_ConsumeBucketList(nbytes);

	if (std::cmp_less(result.consumed, available))
		available -= result.consumed;
	else
		available = 0;

	if (result.consumed < chunk)
		chunk -= result.consumed;
	else
		chunk = 0;

	return result;
}

/*
 * constructor
 *
 */

UnusedIstreamPtr
NewCatchIstream(struct pool *pool, UnusedIstreamPtr input,
		BoundMethod<std::exception_ptr(std::exception_ptr ep) noexcept> callback) noexcept
{
	assert(callback);

	return NewIstreamPtr<CatchIstream>(*pool, std::move(input), callback);
}
