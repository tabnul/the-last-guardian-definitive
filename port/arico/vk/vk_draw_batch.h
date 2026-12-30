// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <nlohmann/json_fwd.hpp>

#include "arico/vk/vk_draw_record.h"
#include "arico/vk/vk_draw_rows.h"

/// Draws into the same targets, one after the other on one thread, go into the frame's command stream as one job.
namespace Core::Device::Draws {

/// What a draw renders into
struct PassTargets {
    Vkb::Stream::Pass pass;
    boost::container::small_vector<Vkb::Stream::Use, 9> uses; ///< the colour targets, then the depth target
};
constexpr u64 IndirectBytes = sizeof(vk::DrawIndexedIndirectCommand);
/// The numbers of an indexed draw
struct Amounts {
    u32 count{}, first{}, instances{1};
    s32 first_vertex{};
    vk::Buffer arguments{}; ///< the numbers are there, and not known here
    u64 arguments_offset{};
    const u8* arguments_in_game{}; ///< they are in the game's memory: the card reads a copy
};
/// In a job, before the waits: what the draw reads from the game's memory gets its copy
inline void CopyFromGame(IndexPlace& index, Amounts& amounts) {
    if (index.in_game != nullptr) {
        Vkb::Stream::GameRead(index.in_game, index.bytes, index.buffer, index.offset);
    }
    if (amounts.arguments_in_game != nullptr) {
        Vkb::Stream::GameRead(amounts.arguments_in_game, IndirectBytes, amounts.arguments, amounts.arguments_offset);
    }
}
/// A draw that reads through its row, ready to record
struct RowDraw {
    Look look;
    ShaderInputs inputs;
    IndexPlace index;
    vk::IndexType index_type{};
    Amounts amounts;
};

/// The group of the thread's open batch when it renders into `pass`; zero when there is none
[[nodiscard]] u64 OpenGroup(const Vkb::Stream::Pass& pass);
/// Adds a draw whose `uses` were collected for `group`, and begins a batch when that is not the open one's group and pass
void AddToBatch(u64 group, const PassTargets& targets, const Uses& uses, const RowDraw& draw);
void FlushBatch();

void RecordIndexed(vk::CommandBuffer cmd, const Amounts& amounts);

[[nodiscard]] nlohmann::json ReportBatches();

} // namespace Core::Device::Draws
