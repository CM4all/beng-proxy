// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "SharedLeaseIstream.hxx"
#include "ForwardIstream.hxx"
#include "UnusedPtr.hxx"
#include "New.hxx"
#include "util/SharedLease.hxx"

/* SharedLease is the first base class so it is released after the
   input has been closed */
class SharedLeaseIstream final : SharedLease, public ForwardIstream {
public:
	SharedLeaseIstream(struct pool &p, UnusedIstreamPtr &&_input,
			   SharedLease &&_lease) noexcept
		:SharedLease(std::move(_lease)),
		 ForwardIstream(p, std::move(_input)) {}
};

UnusedIstreamPtr
NewSharedLeaseIstream(struct pool &pool, UnusedIstreamPtr &&input,
		      SharedLease &&lease) noexcept
{
	return NewIstreamPtr<SharedLeaseIstream>(pool, std::move(input),
						 std::move(lease));
}
