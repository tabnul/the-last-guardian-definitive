// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/pass_listener.h"

#include "arico/vk/plug_in_list.h"

namespace Core::Vk {

namespace {
PlugInList<PassListener> listeners;
}
namespace Detail {
bool any_pass_listener = false;
}

bool Register(PassListener& listener) {
    const bool added = listeners.Add(listener);
    Detail::any_pass_listener = !listeners.Empty();
    return added;
}

void Unregister(PassListener& listener) {
    listeners.Remove(listener);
    Detail::any_pass_listener = !listeners.Empty();
}

bool WantsDraw(u64 vs_hash, u64 ps_hash) {
    bool wanted = false;
    for (PassListener* listener : listeners) {
        wanted |= listener->WantsDraw(vs_hash, ps_hash);
    }
    return wanted;
}

bool SeesDraw(u64 vs_hash, u64 ps_hash) {
    bool seen = false;
    for (PassListener* listener : listeners) {
        seen |= listener->SeesDraw(vs_hash, ps_hash);
    }
    return seen;
}

bool BeforeDraw(const PassContext& context) {
    bool left_out = false;
    for (PassListener* listener : listeners) {
        left_out |= listener->OnBeforeDraw(context);
    }
    return left_out;
}

bool DrawInPass(const PassContext& context) {
    bool left_out = false;
    for (PassListener* listener : listeners) {
        left_out |= listener->OnDrawInPass(context);
    }
    return left_out;
}

void AfterDraw(const PassContext& context) {
    for (PassListener* listener : listeners) {
        listener->OnAfterDraw(context);
    }
}

void QueueDispatch(u64 cs_hash, DispatchNotes& notes) {
    for (PassListener* listener : listeners) {
        listener->OnQueueDispatch(cs_hash, notes);
    }
}

void BeforeDispatch(vk::CommandBuffer cmd, u64 cs_hash, const DispatchNotes& notes) {
    for (PassListener* listener : listeners) {
        listener->OnBeforeDispatch(cmd, cs_hash, notes);
    }
}

} // namespace Core::Vk
