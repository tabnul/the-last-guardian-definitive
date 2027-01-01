// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/job_queue.h"

namespace Core::Device {

namespace {
thread_local u8 t_queue = NoQueue;
thread_local u32 t_late_data = 0; ///< > 0 inside a LateDataScope
} // namespace

QueueScope::QueueScope(u32 queue) : saved(t_queue) {
    t_queue = queue <= 64 || queue == UnknownQueue ? static_cast<u8>(queue) : NoQueue;
}
QueueScope::~QueueScope() {
    t_queue = saved;
}
u8 CurrentQueue() {
    return t_queue;
}
LateDataScope::LateDataScope() {
    ++t_late_data;
}
LateDataScope::~LateDataScope() {
    --t_late_data;
}
bool LateDataNow() {
    return t_late_data != 0;
}

} // namespace Core::Device
