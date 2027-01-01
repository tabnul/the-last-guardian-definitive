// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <nlohmann/json_fwd.hpp>

#include "arico/vk/vk_dispatch.h"

/// Compute work found and made into jobs on a thread of its own.
///
/// Nearly all dispatches of a picture come in runs with nothing between them. The drawing thread only puts a copy of each one's state aside and goes on. Before its next other job goes into
/// the command stream the run gets its place there, and this thread fills the place: the card gets the same work in the same order.
///
/// It pays where a picture waits for the drawing thread and costs a little where it does not, so it is on by itself while that thread is busy (TLG_VKB_COMPUTE_THREAD).
namespace Core::Device::DispatchThread {

/// True: the dispatch is put aside, there is nothing more to do. False: the caller records it now; what was put aside before it is on its way.
[[nodiscard]] bool Take(QueueId queue, const Dispatches::Program& program, const DispatchState& state, const DispatchArguments& arguments, const Dispatches::Turn& turn);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::Device::DispatchThread
