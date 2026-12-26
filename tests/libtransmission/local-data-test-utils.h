// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <libtransmission/local-data.h>

namespace tr::test
{

// On a tr::LocalData started threadless, flushes any staged ops, does
// the disk work waiting on the threads of `which`, then delivers its
// callbacks. What those enqueue waits for the next call.
inline void runThreadlessDiskIo(tr::LocalData& local_data, tr::detail::DiskThread const which = tr::detail::DiskThread::Any)
{
    tr::detail::deliver(local_data);
    while (tr::detail::step(local_data, which)) {
    }
    tr::detail::deliver(local_data);
}

} // namespace tr::test
