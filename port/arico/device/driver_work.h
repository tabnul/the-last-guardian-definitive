// SPDX-License-Identifier: GPL-2.0-or-later
// Work the game writes into its own command buffer through the graphics driver. Nobody reads those buffers, so each such draw or dispatch has to be done by one of our
// own calls. This keeps the account: a hook that lets one of the game's functions run promises to do its work, and says afterwards whether that happened.
#pragma once

#include <array>

#include "base/types.h"

namespace Core::Device::DriverWork {

struct Call {
    const char* kind{};
    u64 place{}; ///< where in the game's image the driver was called from
};

/// Calls seen under a promise that is not settled yet.
struct Held {
    static constexpr u32 Most = 4;
    std::array<Call, Most> calls{};
    u32 count{};
};

/// While it lives, the driver calls of this thread are held instead of counted as lost. Calls nobody takes are lost.
class Promise {
public:
    Promise();
    ~Promise();
    Promise(const Promise&) = delete;
    Promise& operator=(const Promise&) = delete;
    [[nodiscard]] Held Take();

private:
    friend void Note(const char*, u64);
    Held held{};
    Promise* outer{};
};

/// The driver was asked for a draw or a dispatch (`kind`: a text that stays).
void Note(const char* kind, u64 place);
/// The promise was kept (`done`) or not.
void Settle(const Held& held, bool done);

struct Counts {
    u64 calls{}, done_by_us{}, lost{};
    [[nodiscard]] u64 Waiting() const { return calls - done_by_us - lost; }
};
[[nodiscard]] Counts Total();

/// `calls`: how often this place had this outcome. Told at the first, the 10th, the 100th ... call, so that a loss in every frame does not look like a single one.
using Reporter = void (*)(const Call& call, bool lost, u64 calls);
void ReportTo(Reporter reporter);

} // namespace Core::Device::DriverWork
