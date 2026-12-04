// SPDX-License-Identifier: MS-PL
#pragma once

#include <memory>
#include <thread>
#include <windows.h>
#include "lumaidd/protocol/pipe_protocol.h"

namespace lumaidd::driver {
class SharedTextureSlots;
// One listener per assigned chain, owned/joined by SwapChainProcessor. Stop is
// a borrowed manual-reset event signalled on both normal and worker error exits.
class FramePipe {
public:
    bool Start(std::shared_ptr<SharedTextureSlots> slots, HANDLE stop,
               const protocol::ipc::InstanceId& instance) noexcept;
private:
    std::jthread m_thread;
};
} // namespace lumaidd::driver
