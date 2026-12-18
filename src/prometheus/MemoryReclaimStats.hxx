// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#pragma once

class GrowingBuffer;
struct MemoryReclaimStats;

namespace Prometheus {

void
Write(GrowingBuffer &buffer, const MemoryReclaimStats &stats) noexcept;

} // namespace Prometheus
