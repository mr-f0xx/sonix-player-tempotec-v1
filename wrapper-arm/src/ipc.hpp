// Stdio IPC worker for the mipsel listener (amplocal). Same 20-byte WV2I
// framing as wrapper-v2's daemon; only the decrypt opcodes exist.

#pragma once

#include "apple/loader.hpp"
#include "apple/runtime.hpp"

namespace wrapper {

// auth_mode routes the FairPlay/decrypt opcodes to the 3.6.0 auth set
// (account.cpp's fairplay_* chain) instead of the 6.5.3 decrypt runtime.
int run_ipc_worker(apple::Runtime& rt, apple::Loader& loader, bool auth_mode = false);

}  // namespace wrapper
