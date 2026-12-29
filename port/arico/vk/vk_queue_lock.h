// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <mutex>

namespace Core::Vk {

/// Every submission to the graphics queue holds this (vkQueueSubmit and vkQueuePresentKHR need the queue externally synchronized): the draws', the uploads',
/// the presenter's and those of the libraries that submit on their own
inline std::mutex queue_mutex;

} // namespace Core::Vk
