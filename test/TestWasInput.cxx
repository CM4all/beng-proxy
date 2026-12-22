// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "TestInstance.hxx"
#include "was/Input.hxx"
#include "event/DeferEvent.hxx"
#include "istream/Bucket.hxx"
#include "istream/Sink.hxx"
#include "istream/UnusedPtr.hxx"
#include "io/Pipe.hxx"
#include "io/SpliceSupport.hxx"
#include "io/UniqueFileDescriptor.hxx"
#include "util/SpanCast.hxx"

#include <gtest/gtest.h>

#include <algorithm> // for std::min()
#include <stdexcept>
#include <utility>

using std::string_view_literals::operator""sv;

namespace {

static constexpr auto payload = "hello"sv;

class MySink final : public IstreamSink {
public:
	std::exception_ptr error;
	bool eof = false;

	explicit MySink(UnusedIstreamPtr &&_input) noexcept
		:IstreamSink(std::move(_input)) {}

	using IstreamSink::HasInput;

	void FillBucketList(IstreamBucketList &list) {
		input.FillBucketList(list);
	}

private:
	/* virtual methods from class IstreamHandler */
	std::size_t OnData(std::span<const std::byte>) noexcept override {
		return 0;
	}

	void OnEof() noexcept override {
		ClearInput();
		eof = true;
	}

	void OnError(std::exception_ptr &&_error) noexcept override {
		ClearInput();
		error = std::move(_error);
	}
};

/**
 * Emulates the #WasClient: WasInputRelease() fails, and destroys the
 * #WasInput before returning false (which is what
 * WasClient::AbortControlError() ends up doing when the PREMATURE
 * packet cannot be sent).
 */
class FailingReleaseHandler final : public WasInputHandler {
public:
	WasInput *input = nullptr;

	unsigned n_close = 0, n_release = 0, n_eof = 0, n_error = 0;

	/* virtual methods from class WasInputHandler */
	void WasInputClose(uint64_t) noexcept override {
		++n_close;
	}

	bool WasInputRelease() noexcept override {
		++n_release;

		was_input_free(std::exchange(input, nullptr),
			       std::make_exception_ptr(std::runtime_error{"control error"}));
		return false;
	}

	void WasInputEof() noexcept override {
		++n_eof;
	}

	void WasInputError() noexcept override {
		++n_error;
	}
};

/**
 * Like #FailingReleaseHandler, but WasInputRelease() succeeds.
 */
class SucceedingReleaseHandler final : public WasInputHandler {
public:
	WasInput *input = nullptr;

	unsigned n_close = 0, n_release = 0, n_eof = 0, n_error = 0;

	/* virtual methods from class WasInputHandler */
	void WasInputClose(uint64_t) noexcept override {
		++n_close;
	}

	bool WasInputRelease() noexcept override {
		++n_release;
		return true;
	}

	void WasInputEof() noexcept override {
		++n_eof;
	}

	void WasInputError() noexcept override {
		++n_error;
	}
};

/**
 * Emulates HttpServerConnection::OnDirect(): splice the response body
 * and close it from inside the callback.  At that moment, the
 * #WasInput has received everything it announced, but has not yet
 * released the pipe - the only state in which _Close() can observe
 * CanRelease() && HasPipe().
 */
class DirectCloseSink final : public IstreamSink {
public:
	std::size_t n_direct = 0;

	explicit DirectCloseSink(UnusedIstreamPtr &&_input) noexcept
		:IstreamSink(std::move(_input))
	{
		input.SetDirect(ISTREAM_TO_TCP);
	}

	using IstreamSink::HasInput;

	void Read() noexcept {
		input.Read();
	}

private:
	/* virtual methods from class IstreamHandler */
	std::size_t OnData(std::span<const std::byte>) noexcept override {
		return 0;
	}

	IstreamDirectResult OnDirect(FdType, FileDescriptor fd, off_t,
				     std::size_t max_length,
				     bool then_eof) noexcept override {
		std::byte buffer[64];
		const auto nbytes =
			fd.Read(std::span{buffer}.first(std::min(max_length,
								 sizeof(buffer))));
		if (nbytes <= 0)
			return IstreamDirectResult::ERRNO;

		input.ConsumeDirect(nbytes);
		n_direct += nbytes;

		if (then_eof && static_cast<std::size_t>(nbytes) == max_length) {
			CloseInput();
			return IstreamDirectResult::CLOSED;
		}

		return IstreamDirectResult::OK;
	}

	void OnEof() noexcept override {
		ClearInput();
	}

	void OnError(std::exception_ptr &&) noexcept override {
		ClearInput();
	}
};

/**
 * Accepts only up to #limit bytes; reads with splice() after
 * SetDirect().
 */
class LimitedSink final : public IstreamSink {
	EventLoop &event_loop;

public:
	std::size_t limit = 0, received = 0;
	unsigned n_data = 0;
	bool eof = false;

	LimitedSink(EventLoop &_event_loop, UnusedIstreamPtr &&_input) noexcept
		:IstreamSink(std::move(_input)), event_loop(_event_loop) {}

	void SetDirect() noexcept {
		input.SetDirect(ISTREAM_TO_PIPE);
	}

	void Read() noexcept {
		input.Read();
	}

	std::size_t ConsumeBuckets(std::size_t max) {
		IstreamBucketList list;
		input.FillBucketList(list);
		const std::size_t n = std::min(list.GetTotalBufferSize(), max);
		received += n;
		return input.ConsumeBucketList(n).consumed;
	}

private:
	/* virtual methods from class IstreamHandler */
	std::size_t OnData(std::span<const std::byte> src) noexcept override {
		++n_data;
		const std::size_t n = std::min(src.size(), limit - received);
		received += n;
		return n;
	}

	IstreamDirectResult OnDirect(FdType, FileDescriptor fd, off_t,
				     std::size_t max_length,
				     bool) noexcept override {
		std::byte buffer[4096];
		const std::size_t n = std::min({max_length, sizeof(buffer),
						limit - received});
		if (n == 0)
			return IstreamDirectResult::BLOCKING;

		const auto nbytes = fd.Read(std::span{buffer}.first(n));
		if (nbytes <= 0)
			return nbytes < 0
				? IstreamDirectResult::ERRNO
				: IstreamDirectResult::END;

		input.ConsumeDirect(nbytes);
		received += nbytes;
		return IstreamDirectResult::OK;
	}

	void OnEof() noexcept override {
		ClearInput();
		eof = true;
		event_loop.Break();
	}

	void OnError(std::exception_ptr &&) noexcept override {
		ClearInput();
		event_loop.Break();
	}
};

/**
 * Runs the #EventLoop for a fixed number of iterations.
 */
class IterationRunner {
	EventLoop &event_loop;
	DeferEvent defer;
	unsigned n;

public:
	explicit IterationRunner(EventLoop &_event_loop) noexcept
		:event_loop(_event_loop),
		 defer(event_loop, BIND_THIS_METHOD(OnDefer)) {}

	void Run(unsigned _n) noexcept {
		n = _n;
		defer.ScheduleNext();
		event_loop.Run();
	}

private:
	void OnDefer() noexcept {
		if (--n == 0)
			event_loop.Break();
		else
			defer.ScheduleNext();
	}
};

} // anonymous namespace

/**
 * WasInputHandler::WasInputRelease() returning false means the
 * #WasInput has been destroyed and its handler has been notified
 * already; _FillBucketList() must not touch either of them again.
 */
TEST(WasInput, FillBucketListReleaseFails)
{
	TestInstance instance;

	auto [r, w] = CreatePipe();
	w.Write(AsBytes(payload));
	w.Close();

	FailingReleaseHandler handler;
	handler.input = was_input_new(instance.root_pool, instance.event_loop,
				      r, handler, true);

	/* announce the exact length, so that reading the payload
	   makes CanRelease() true */
	ASSERT_TRUE(was_input_set_length(handler.input, payload.size()));

	MySink sink{was_input_enable(*handler.input)};

	IstreamBucketList list;

	try {
		sink.FillBucketList(list);
		FAIL() << "FillBucketList() did not throw";
	} catch (const std::runtime_error &e) {
		/* the error which WasInputRelease() has reported must
		   be the one which gets thrown, and must not be
		   replaced by a generic message */
		EXPECT_STREQ(e.what(), "control error");
	}

	EXPECT_EQ(handler.n_release, 1u);

	/* WasInputRelease() reported the error already; calling
	   WasInputError() afterwards would run into the destroyed
	   WasClient */
	EXPECT_EQ(handler.n_error, 0u);

	/* throwing from FillBucketList() already means "this Istream
	   is gone" (see IstreamPointer::FillBucketList()); invoking
	   OnError() as well would make every consumer in the chain
	   destroy itself twice - once from OnError() and once while
	   the exception unwinds through its FillBucketList() frame */
	EXPECT_FALSE(sink.error);
	EXPECT_FALSE(sink.eof);

	/* ... and the caller's IstreamPointer was cleared by the
	   exception */
	EXPECT_FALSE(sink.HasInput());
}

/**
 * When WasInputHandler::WasInputRelease() succeeds, the #WasInput
 * survives, and a later failure is reported to the #IstreamHandler
 * again.
 */
TEST(WasInput, FillBucketListReleaseSucceeds)
{
	TestInstance instance;

	auto [r, w] = CreatePipe();
	w.Write(AsBytes(payload));
	w.Close();

	SucceedingReleaseHandler handler;
	handler.input = was_input_new(instance.root_pool, instance.event_loop,
				      r, handler, true);

	ASSERT_TRUE(was_input_set_length(handler.input, payload.size()));

	MySink sink{was_input_enable(*handler.input)};

	IstreamBucketList list;
	sink.FillBucketList(list);

	EXPECT_EQ(handler.n_release, 1u);
	EXPECT_EQ(list.GetTotalBufferSize(), payload.size());
	EXPECT_FALSE(sink.error);

	/* this failure is not inside FillBucketList(), so it goes to
	   the IstreamHandler as usual */
	was_input_free(std::exchange(handler.input, nullptr),
		       std::make_exception_ptr(std::runtime_error{"later error"}));

	EXPECT_TRUE(sink.error);
	EXPECT_FALSE(sink.HasInput());
}

/**
 * _Close() must destroy the #WasInput even when
 * WasInputHandler::WasInputRelease() fails: the handler cannot do it,
 * because was_input_free() does nothing on an already-closed
 * #WasInput.  Without the destruction, Istream::InvokeDirect()
 * asserts that a handler which returned CLOSED really did destroy the
 * #Istream, and the #PoolLeakDetector would report the leaked object
 * when the root pool is destroyed.
 */
TEST(WasInput, CloseWhileReleasingPipe)
{
	TestInstance instance;

	auto [r, w] = CreatePipe();
	w.Write(AsBytes(payload));
	w.Close();

	FailingReleaseHandler handler;
	handler.input = was_input_new(instance.root_pool, instance.event_loop,
				      r, handler, true);

	/* announce the exact length; the pipe is released only after
	   the last chunk was submitted to the #IstreamHandler */
	ASSERT_TRUE(was_input_set_length(handler.input, payload.size()));

	DirectCloseSink sink{was_input_enable(*handler.input)};
	sink.Read();

	EXPECT_EQ(sink.n_direct, payload.size());
	EXPECT_EQ(handler.n_release, 1u);
	EXPECT_FALSE(sink.HasInput());

	/* WasInputRelease() failed, so the end of the body was never
	   reported */
	EXPECT_EQ(handler.n_eof, 0u);
	EXPECT_EQ(handler.n_close, 0u);
}

/**
 * Switching to splice mode while the input buffer still contains
 * data, with a blocking handler: the readable pipe must not wake up
 * the #EventLoop over and over.
 */
TEST(WasInput, SpliceWithBufferedData)
{
	TestInstance instance;

	/* larger than the input buffer, but fits into the pipe */
	static constexpr std::size_t size = 48 * 1024;
	static constexpr std::byte data[size]{};

	auto [r, w] = CreatePipe();
	r.SetNonBlocking();
	ASSERT_EQ(w.Write(std::span{data}), (ssize_t)size);

	SucceedingReleaseHandler handler;
	handler.input = was_input_new(instance.root_pool, instance.event_loop,
				      r, handler, false);
	ASSERT_TRUE(was_input_set_length(handler.input, size));

	LimitedSink sink{instance.event_loop, was_input_enable(*handler.input)};

	/* fill the buffer, consume only a part of it */
	sink.limit = 1000;
	sink.Read();
	ASSERT_EQ(sink.received, sink.limit);

	sink.SetDirect();

	/* a bucket consumer takes another part, then blocks */
	sink.limit = 2000;
	ASSERT_EQ(sink.ConsumeBuckets(1000), 1000u);

	IterationRunner{instance.event_loop}.Run(100);
	EXPECT_LT(sink.n_data, 10u);

	/* unblock; the stream must finish */
	sink.limit = SIZE_MAX;
	sink.Read();
	if (!sink.eof)
		instance.event_loop.Run();

	EXPECT_TRUE(sink.eof);
	EXPECT_EQ(sink.received, size);
	EXPECT_EQ(handler.n_release, 1u);
	EXPECT_EQ(handler.n_eof, 1u);
}
