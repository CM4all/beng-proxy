// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "IstreamFilterTest.hxx"
#include "istream/LengthIstream.hxx"
#include "istream/istream_string.hxx"
#include "istream/UnusedPtr.hxx"
#include "istream/Handler.hxx"
#include "istream/New.hxx"
#include "istream/ZeroIstream.hxx"
#include "istream/FourIstream.hxx"
#include "istream/HeadIstream.hxx"
#include "istream/BlockIstream.hxx"
#include "istream/Sink.hxx"
#include "istream/PipeLeaseIstream.hxx"
#include "pipe/Lease.hxx"
#include "pool/pool.hxx"
#include "util/SpanCast.hxx"

#include <exception>

using std::string_view_literals::operator""sv;

class IstreamLengthTestTraits {
public:
	static constexpr IstreamFilterTestOptions options{
		.expected_result = "foobar",
	};

	UnusedIstreamPtr CreateInput(struct pool &pool) const noexcept {
		return istream_string_new(pool, "foobar");
	}

	UnusedIstreamPtr CreateTest(EventLoop &, struct pool &pool,
				    UnusedIstreamPtr input) const noexcept {
		return NewIstreamPtr<LengthIstream>(pool, std::move(input), 6);
	}
};

INSTANTIATE_TYPED_TEST_SUITE_P(Length, IstreamFilterTest,
			       IstreamLengthTestTraits);

static auto
CreateZero(struct pool &pool, std::size_t size) noexcept
{
	return istream_head_new(pool, istream_four_new(&pool, istream_zero_new(pool)),
				size, false);
}

TEST(LengthIstream, TooLong_Buckets)
{
	Instance instance;

	auto pool = pool_new_linear(instance.root_pool, "test", 8192);

	auto istream = NewIstreamPtr<LengthIstream>(pool,
						    CreateZero(pool, 63),
						    62);

	Context ctx(instance, std::move(pool), {}, std::move(istream));

	try {
		ctx.ReadBucketsLoop(3);
		FAIL();
	} catch (...) {
	}
}

TEST(LengthIstream, TooShort_Buckets)
{
	Instance instance;

	auto pool = pool_new_linear(instance.root_pool, "test", 8192);

	auto istream = NewIstreamPtr<LengthIstream>(pool,
						    CreateZero(pool, 62),
						    63);

	Context ctx(instance, std::move(pool), {}, std::move(istream));

	try {
		ctx.ReadBucketsLoop(3);
		FAIL();
	} catch (...) {
	}
}

/**
 * An input that blocks after the right amount of data.
 * #LengthIstream is supposed to ignore this and report eOF.
 */
TEST(LengthIstream, Block_Buckets)
{
	Instance instance;

	auto pool = pool_new_linear(instance.root_pool, "test", 8192);

	auto istream = NewIstreamPtr<LengthIstream>(pool,
						    NewConcatIstream(pool,
								     CreateZero(pool, 64),
								     istream_block_new(pool)),
						    64);

	Context ctx(instance, std::move(pool), {}, std::move(istream));

	const auto result = ctx.ReadBucketsLoop(3);
	EXPECT_EQ(result, Context::BucketResult::DEPLETED);
}

namespace {

/**
 * A sink which consumes everything it is given and never uses the
 * bucket API, so that #LengthIstream takes the OnData()/OnEof() path.
 */
class PushSink final : public IstreamSink {
public:
	std::exception_ptr error;

	std::size_t consumed = 0;

	unsigned n_eof = 0, n_error = 0;

	explicit PushSink(UnusedIstreamPtr &&_input) noexcept
		:IstreamSink(std::move(_input)) {}

	using IstreamSink::HasInput;

	void Read() noexcept {
		input.Read();
	}

private:
	/* virtual methods from class IstreamHandler */
	std::size_t OnData(std::span<const std::byte> src) noexcept override {
		consumed += src.size();
		return src.size();
	}

	void OnEof() noexcept override {
		ClearInput();
		++n_eof;
	}

	void OnError(std::exception_ptr &&_error) noexcept override {
		ClearInput();
		++n_error;
		error = std::move(_error);
	}
};

} // anonymous namespace

/**
 * Control group for TooShort_Push: an input of exactly the declared
 * length reaches end-of-file.
 */
TEST(LengthIstream, Exact_Push)
{
	Instance instance;

	auto pool = pool_new_linear(instance.root_pool, "test", 8192);

	PushSink sink{NewIstreamPtr<LengthIstream>(pool,
						   istream_string_new(pool, "foo"sv),
						   3)};
	sink.Read();

	EXPECT_EQ(sink.consumed, 3u);
	EXPECT_EQ(sink.n_eof, 1u);
	EXPECT_EQ(sink.n_error, 0u);
	EXPECT_FALSE(sink.HasInput());
}

/**
 * The input ends before the declared length was reached.  It has
 * destroyed itself before invoking OnEof() (DestroyEof()), so
 * #LengthIstream must not close it again while failing.
 */
TEST(LengthIstream, TooShort_Push)
{
	Instance instance;

	auto pool = pool_new_linear(instance.root_pool, "test", 8192);

	PushSink sink{NewIstreamPtr<LengthIstream>(pool,
						   istream_string_new(pool, "foo"sv),
						   6)};
	sink.Read();

	EXPECT_EQ(sink.consumed, 3u);
	EXPECT_EQ(sink.n_eof, 0u);
	EXPECT_EQ(sink.n_error, 1u);
	EXPECT_TRUE(sink.error);
	EXPECT_FALSE(sink.HasInput());
}

namespace {

/**
 * A sink which reads through the "direct" (file descriptor) path and
 * records the largest #max_length it was ever offered.
 */
class DirectSink final : public IstreamSink {
public:
	std::size_t max_offered = 0, consumed = 0;

	unsigned n_eof = 0, n_error = 0;

	std::exception_ptr error;

	explicit DirectSink(UnusedIstreamPtr &&_input) noexcept
		:IstreamSink(std::move(_input))
	{
		input.SetDirect(FdTypeMask(FdType::FD_PIPE));
	}

	using IstreamSink::HasInput;

	void Read() noexcept {
		input.Read();
	}

private:
	/* virtual methods from class IstreamHandler */
	std::size_t OnData(std::span<const std::byte> src) noexcept override {
		consumed += src.size();
		return src.size();
	}

	IstreamDirectResult OnDirect(FdType, FileDescriptor fd, off_t,
				     std::size_t max_length,
				     bool) noexcept override {
		if (max_length > max_offered)
			max_offered = max_length;

		std::byte buffer[64];
		std::span<std::byte> w{buffer};
		if (w.size() > max_length)
			w = w.first(max_length);

		const auto nbytes = fd.Read(w);
		if (nbytes <= 0)
			return nbytes < 0
				? IstreamDirectResult::ERRNO
				: IstreamDirectResult::END;

		consumed += nbytes;
		input.ConsumeDirect(nbytes);
		return IstreamDirectResult::OK;
	}

	void OnEof() noexcept override {
		ClearInput();
		++n_eof;
	}

	void OnError(std::exception_ptr &&_error) noexcept override {
		ClearInput();
		++n_error;
		error = std::move(_error);
	}
};

} // anonymous namespace

/**
 * The input has more data in its pipe than the declared length.  That
 * surplus must never be offered to the handler.
 */
TEST(LengthIstream, TooLong_Direct)
{
	static constexpr auto data = "hello world"sv;

	Instance instance;

	auto pool = pool_new_linear(instance.root_pool, "test", 8192);

	PipeLease pl{nullptr};
	pl.Create();
	ASSERT_EQ(pl.GetWriteFd().Write(AsBytes(data)),
		  static_cast<ssize_t>(data.size()));

	auto input = NewIstreamPtr<PipeLeaseIstream>(pool, std::move(pl),
						     data.size());

	DirectSink sink{NewIstreamPtr<LengthIstream>(pool, std::move(input),
						     5)};

	for (unsigned i = 0; i < 8 && sink.HasInput(); ++i)
		sink.Read();

	/* the handler was never offered more than the declared
	   length ... */
	EXPECT_EQ(sink.max_offered, 5u);
	EXPECT_EQ(sink.consumed, 5u);

	/* ... and the surplus was reported as an error */
	EXPECT_EQ(sink.n_eof, 0u);
	EXPECT_EQ(sink.n_error, 1u);
	EXPECT_TRUE(sink.error);
}
