// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "Input.hxx"
#include "DiscardInput.hxx"
#include "event/PipeEvent.hxx"
#include "event/DeferEvent.hxx"
#include "http/BodyLimits.hxx"
#include "istream/istream.hxx"
#include "istream/Handler.hxx"
#include "istream/UnusedPtr.hxx"
#include "istream/Result.hxx"
#include "istream/Bucket.hxx"
#include "pool/pool.hxx"
#include "memory/fb_pool.hxx"
#include "memory/SliceFifoBuffer.hxx"
#include "net/SocketProtocolError.hxx"
#include "io/Buffered.hxx"
#include "io/SpliceSupport.hxx"
#include "system/Error.hxx"
#include "util/ScopeExit.hxx"
#include "util/Exception.hxx"

#include <utility> // for std::unreachable()

#include <errno.h>
#include <string.h>
#include <unistd.h>

class WasInput final : Istream {
	PipeEvent event;
	DeferEvent defer_read;

	WasInputHandler &handler;

	SliceFifoBuffer buffer;

	uint64_t received = 0, length;

	/**
	 * Read past the announced length to detect a surplus?
	 */
	const bool check_excess;

	bool direct = false;

	bool enabled = false;

	bool closed = false, known_length = false;

	/**
	 * If not nullptr, then we are inside _FillBucketList().  Our
	 * #IstreamHandler is the caller of that method and must not be
	 * destroyed from within it; therefore a failure is stored here
	 * instead of being passed to DestroyError(), and
	 * _FillBucketList() throws it.
	 */
	std::exception_ptr *fill_bucket_list_error = nullptr;

public:
	WasInput(struct pool &p, EventLoop &event_loop, FileDescriptor fd,
		 WasInputHandler &_handler, bool _check_excess) noexcept
		:Istream(p),
		 event(event_loop, BIND_THIS_METHOD(EventCallback), fd),
		 defer_read(event_loop, BIND_THIS_METHOD(OnDeferredRead)),
		 handler(_handler), check_excess(_check_excess) {
	}

	void Free(std::exception_ptr ep) noexcept;

	using Istream::Destroy;

	void DestroyUnused() noexcept {
		assert(!HasHandler());
		assert(!closed);
		assert(!buffer.IsDefined());

		Destroy();
	}

	UnusedIstreamPtr Enable() noexcept {
		assert(!enabled);
		enabled = true;
		defer_read.Schedule();
		return UnusedIstreamPtr(this);
	}

	void Disable() noexcept {
		event.Cancel();
		defer_read.Cancel();
	}

	/**
	 * Throws on error.
	 *
	 * @return false if this object has been destroyed
	 */
	bool SetLengthThrow(uint64_t _length);

	bool SetLength(uint64_t _length) noexcept;
	void PrematureThrow(uint64_t _length);
	void Premature(uint64_t _length) noexcept;

private:
	bool HasPipe() const noexcept {
		return event.IsDefined();
	}

	FileDescriptor GetPipe() noexcept {
		return event.GetFileDescriptor();
	}

	bool CanRelease() const {
		return known_length && received == length;
	}

	/**
	 * @return false if the #WasInput has been destroyed
	 */
	bool ReleasePipe() noexcept {
		assert(HasPipe());

		defer_read.Cancel();
		event.Cancel();
		event.ReleaseFileDescriptor();

		return handler.WasInputRelease();
	}

	/**
	 * @return false if the #WasInput has been destroyed
	 */
	bool CheckReleasePipe() noexcept {
		return !CanRelease() || ReleasePipe();
	}

	void ScheduleRead() noexcept {
		assert(HasPipe());
		assert(!buffer.IsDefined() || !buffer.IsFull());

		event.ScheduleRead();
	}

	void CancelRead() noexcept {
		defer_read.Cancel();
		event.CancelRead();
	}

	void AbortError(std::exception_ptr &&ep) noexcept {
		buffer.FreeIfDefined();
		event.Cancel();

		/* protect against recursive Free() call within the istream
		   handler */
		closed = true;

		handler.WasInputError();
		DestroyError(std::move(ep));
	}

	void AbortError(const char *msg) noexcept {
		AbortError(std::make_exception_ptr(SocketProtocolError{msg}));
	}

	void Eof() noexcept {
		assert(known_length);
		assert(received == length);
		assert(!buffer.IsDefined());

		event.Cancel();

		handler.WasInputEof();
		DestroyEof();
	}

	bool CheckEof() noexcept {
		if (CanRelease() && buffer.empty()) {
			Eof();
			return true;
		} else
			return false;
	}

	/**
	 * Consume data from the input buffer.
	 *
	 * @return false if the handler blocks or if this object has been
	 * destroyed
	 */
	bool SubmitBuffer(bool invoke_ready) noexcept;

	/*
	 * socket i/o
	 *
	 */

	/**
	 * Throws on error.
	 */
	void ReadToBuffer();

	bool TryBuffered(bool invoke_ready) noexcept;
	bool TryDirect() noexcept;

	void TryRead(bool invoke_ready) noexcept {
		if (direct) {
			if (!buffer.empty())
				/* don't poll the pipe until the buffer
				   has been consumed */
				CancelRead();

			if (SubmitBuffer(invoke_ready) && buffer.empty())
				TryDirect();
		} else {
			TryBuffered(invoke_ready);
		}
	}

	void EventCallback(unsigned events) noexcept;
	void OnDeferredRead() noexcept;

	/* virtual methods from class Istream */

	void _SetDirect(FdTypeMask mask) noexcept override {
		direct = (mask & ISTREAM_TO_PIPE) != 0;
	}

	IstreamLength _GetLength() noexcept override {
		if (known_length)
			return {
				.length = length - received + buffer.GetAvailable(),
				.exhaustive = true,
			};
		else
			return {
				.length = buffer.GetAvailable(),
				.exhaustive = false,
			};
	}

	void _Read() noexcept override {
		if (SubmitBuffer(false))
			TryRead(false);
	}

	void _FillBucketList(IstreamBucketList &list) override;
	ConsumeBucketResult _ConsumeBucketList(std::size_t nbytes) noexcept override;
	void _ConsumeDirect(std::size_t nbytes) noexcept override;

	void _Close() noexcept override;
};

bool
WasInput::SubmitBuffer(bool invoke_ready) noexcept
{
	auto r = buffer.Read();
	if (invoke_ready && !r.empty()) {
		switch (InvokeReady()) {
		case IstreamReadyResult::OK:
			return !buffer.IsDefinedAndFull();

		case IstreamReadyResult::FALLBACK:
			break;

		case IstreamReadyResult::CLOSED:
			return false;
		}
	}

	if (!r.empty()) {
		std::size_t nbytes = InvokeData(r);
		if (nbytes == 0)
			return false;

		buffer.Consume(nbytes);
		buffer.FreeIfEmpty();
	}

	if (CheckEof())
		return false;

	return true;
}

void
WasInput::ReadToBuffer()
{
	/* since we're going to read manually now (upon caller's
	   request), the pending EPOLLIN has been handled already in
	   this EventLoop iteration; clear this flag for now and skip
	   the pending read */
	event.ClearReadyFlags(PipeEvent::READ);

	std::size_t max_length = FB_SIZE;
	if (known_length) {
		const uint64_t rest = length - received;
		if (rest == 0)
			/* all the data we need is already in the buffer */
			return;

		if (!check_excess && rest < max_length)
			/* a surplus may be the beginning of the next
			   message on this pipe, so leave it there */
			max_length = rest;
	}

	buffer.AllocateIfNull(fb_pool_get());

	ssize_t nbytes = ::ReadToBuffer(GetPipe(), buffer, max_length);
	assert(nbytes != -2);

	if (nbytes == 0)
		throw SocketClosedPrematurelyError{"server closed the data connection"};

	if (nbytes < 0) {
		const int e = errno;

		if (e == EAGAIN) {
			buffer.FreeIfEmpty();
			ScheduleRead();
			return;
		}

		throw MakeErrno(e, "read error on WAS data connection");
	}

	received += nbytes;

	if (known_length && received > length)
		/* only reachable with check_excess, and there the
		   surplus cannot belong to the next message */
		throw SocketProtocolError{"Too much data from WAS peer"};

	if (buffer.IsFull())
		CancelRead();
}

inline bool
WasInput::TryBuffered(bool invoke_ready) noexcept
{
	if (HasPipe()) {
		try {
			ReadToBuffer();
		} catch (...) {
			AbortError(std::current_exception());
			return false;
		}

		if (!CheckReleasePipe())
			return false;
	}

	if (SubmitBuffer(invoke_ready)) {
		assert(!buffer.IsDefinedAndFull());

		if (HasPipe())
			ScheduleRead();
	}

	return true;
}

inline bool
WasInput::TryDirect() noexcept
{
	assert(buffer.empty());
	assert(!buffer.IsDefined());

	/* since we're going to read manually now (upon caller's
	   request), the pending EPOLLIN has been handled already in
	   this EventLoop iteration; clear this flag for now and skip
	   the pending read */
	event.ClearReadyFlags(PipeEvent::READ);

	std::size_t max_length = 0x1000000;
	bool then_eof = false;
	if (known_length) {
		uint64_t rest = length - received;
		if (rest < (uint64_t)max_length) {
			max_length = rest;
			then_eof = true;
		}
	}

	switch (InvokeDirect(FdType::FD_PIPE, GetPipe(),
			     IstreamHandler::NO_OFFSET,
			     max_length, then_eof)) {
	case IstreamDirectResult::BLOCKING:
		CancelRead();
		return false;

	case IstreamDirectResult::END:
		/* the pipe is at end of file, but we are still
		   expecting data; fail just like TryBuffered() does */
		AbortError(std::make_exception_ptr(SocketClosedPrematurelyError{"server closed the data connection"}));
		return false;

	case IstreamDirectResult::CLOSED:
		return false;

	case IstreamDirectResult::ERRNO:
		if (const int e = errno; e == EAGAIN)
			ScheduleRead();
		else
			AbortError(std::make_exception_ptr(MakeErrno(e,
								     "read error on WAS data connection")));
		return false;

	case IstreamDirectResult::OK:
		if (!CheckReleasePipe())
			return false;

		if (CheckEof())
			return false;

		ScheduleRead();
		return true;

	case IstreamDirectResult::ASYNC:
		CancelRead();
		return true;
	}

	std::unreachable();
}

/*
 * libevent callback
 *
 */

inline void
WasInput::EventCallback(unsigned) noexcept
{
	assert(HasPipe());

	TryRead(true);
}

inline void
WasInput::OnDeferredRead() noexcept
{
	assert(HasPipe());

	/* this method gets called after Enable(); maybe there's
	   already data in the buffer, so submit that; then schedule
	   reading more, but do not fill the buffer in here (if the
	   pipe was readable, then EventCallback() would have done
	   that already */

	if (SubmitBuffer(true)) {
		assert(!buffer.IsDefinedAndFull());

		if (direct)
			TryDirect();
		else
			ScheduleRead();
	}
}

/*
 * constructor
 *
 */

WasInput *
was_input_new(struct pool &pool, EventLoop &event_loop, FileDescriptor fd,
	      WasInputHandler &handler, bool check_excess) noexcept
{
	assert(fd.IsDefined());

	return NewFromPool<WasInput>(pool, pool, event_loop, fd,
				     handler, check_excess);
}

inline void
WasInput::Free(std::exception_ptr ep) noexcept
{
	assert(ep || closed || !enabled);

	buffer.FreeIfDefined();

	defer_read.Cancel();
	event.Cancel();

	if (!closed && enabled) {
		if (fill_bucket_list_error != nullptr) {
			/* we are inside _FillBucketList(); notifying
			   the IstreamHandler here would destroy our
			   caller, and the exception which
			   _FillBucketList() throws would then unwind
			   through destructed frames */
			assert(ep);

			*fill_bucket_list_error = std::move(ep);
			Destroy();
		} else
			DestroyError(std::move(ep));
	}
}

void
was_input_free(WasInput *input, std::exception_ptr ep) noexcept
{
	input->Free(ep);
}

void
was_input_free_unused(WasInput *input) noexcept
{
	input->DestroyUnused();
}

UnusedIstreamPtr
was_input_enable(WasInput &input) noexcept
{
	return input.Enable();
}

void
was_input_disable(WasInput &input) noexcept
{
	input.Disable();
}

inline bool
WasInput::SetLengthThrow(uint64_t _length)
{
	if (known_length) {
		if (_length == length)
			return true;

		throw SocketProtocolError{"wrong input length announced"};
	}

	if (_length < received)
		/* this length must be bogus, because we already received more than that from the socket */
		throw SocketProtocolError{"announced length is too small"};

	if (_length > MAX_HTTP_BODY_SIZE)
		/* no real body is that large */
		throw SocketProtocolError{"announced length is too large"};

	length = _length;
	known_length = true;

	if (!CheckReleasePipe())
		return false;

	if (enabled && CheckEof())
		return false;

	return true;
}

inline bool
WasInput::SetLength(uint64_t _length) noexcept
{
	try {
		return SetLengthThrow(_length);
	} catch (...) {
		AbortError(std::current_exception());
		return false;
	}
}

bool
was_input_set_length(WasInput *input, uint64_t length) noexcept
{
	return input->SetLength(length);
}

bool
was_input_set_length_throw(WasInput *input, uint64_t length)
{
	try {
		return input->SetLengthThrow(length);
	} catch (...) {
		input->DestroyUnused();
		throw;
	}
}

void
WasInput::PrematureThrow(uint64_t _length)
{
	buffer.FreeIfDefined();
	defer_read.Cancel();
	event.Cancel();

	if (known_length && _length > length)
		throw SocketProtocolError{"announced premature length is too large"};

	if (_length < received)
		throw SocketProtocolError{"announced premature length is too small"};

	DiscardInput(GetPipe(), _length - received);
}

inline void
WasInput::Premature(uint64_t _length) noexcept
{
	try {
		PrematureThrow(_length);
	} catch (...) {
		/* protocol error - notify our WasInputHandler */
		handler.WasInputError();
		DestroyError(std::current_exception());
		return;
	}

	/* recovery was successful */

	/* first, release the pipe (which cannot be released
	   already) */
	if (!ReleasePipe())
		/* WasInputHandler::WasInputRelease() has failed and
		   everything has been cleaned up already */
		return;

	/* pretend this is end-of-file, which will cause the
	   WasInputHandler to allow reusing the connection */
	handler.WasInputEof();

	/* finall let our IstreamHandler know that the stream was
	   closed prematurely */
	DestroyError(std::make_exception_ptr(SocketProtocolError{"premature end of WAS response"}));
}

void
was_input_premature(WasInput *input, uint64_t length) noexcept
{
	input->Premature(length);
}

void
was_input_premature_throw(WasInput *input, uint64_t length)
{
	AtScopeExit(input) { input->Destroy(); };
	input->PrematureThrow(length);
	throw SocketProtocolError{"premature end of WAS response"};
}

void
WasInput::_FillBucketList(IstreamBucketList &list)
{
	auto r = buffer.Read();
	if (r.empty()) {
		if (!HasPipe())
			return;

		if (direct) {
			/* prefer splice() over buckets if possible */
			if (!known_length || received < length)
				list.EnableFallback();
			return;
		}

		try {
			ReadToBuffer();
		} catch (...) {
			handler.WasInputError();
			Destroy();
			throw;
		}

		std::exception_ptr error;
		fill_bucket_list_error = &error;

		if (!CheckReleasePipe()) {
			/* this object has been destroyed already; we
			   must not touch "this" or "handler" anymore,
			   but we still need to tell our caller that
			   this Istream is gone */
			assert(error);

			std::rethrow_exception(std::move(error));
		}

		fill_bucket_list_error = nullptr;

		r = buffer.Read();
		if (r.empty()) {
			list.SetPushMore();
			return;
		}
	}

	list.Push(r);

	if (!known_length || received < length)
		list.SetPushMore();
}

Istream::ConsumeBucketResult
WasInput::_ConsumeBucketList(std::size_t nbytes) noexcept
{
	std::size_t consumed = std::min(buffer.GetAvailable(), nbytes);

	buffer.Consume(consumed);
	buffer.FreeIfEmpty();

	if (nbytes > 0 && HasPipe() && (!direct || buffer.empty()))
		ScheduleRead();

	return {Consumed(consumed), buffer.empty() && CanRelease()};
}

void
WasInput::_ConsumeDirect(std::size_t nbytes) noexcept
{
	received += nbytes;
}

void
WasInput::_Close() noexcept
{
	buffer.FreeIfDefined();
	event.Cancel();

	/* protect against recursive Free() call within the istream
	   handler */
	closed = true;

	if (CanRelease()) {
		/* end-of-file was already reached, but was not yet
		   reported to the IstreamHandler; no need to send
		   STOP */

		if (!HasPipe() || ReleasePipe())
			handler.WasInputEof();
	} else
		handler.WasInputClose(received);

	Destroy();
}
