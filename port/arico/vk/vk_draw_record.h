// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>

#include <boost/container/small_vector.hpp>

#include "arico/tracker/native_vkb_stream.h"
#include "arico/vk/vk_common.h"
#include "arico/vk/vk_draw.h"
#include "arico/vk/vk_shader_inputs.h"

namespace VkbVulkan {
struct FixedState;
}

/// What the draws of the draw path share on the recording thread: the settings a pipeline leaves open, and what was last set in the command buffer.
namespace Core::Device::Draws {

/// The settings of a draw that are not in its pipeline. Both pointers stay the same for the same state, for the whole run.
struct Look {
    const Program* program{};
    const VkbVulkan::FixedState* fixed{};
    bool jittered{}; ///< the picture shift of the antialiasing, in pixels
    std::array<float, 2> jitter{};
    s8 smaa_left_out = -1; ///< a draw of the game's own antialiasing in a replayed frame: 1 it only clears, 0 it is drawn; -1: decided while recording
};

/// The command buffer being recorded: sets only what differs from the draw before
class Recorder {
public:
    using Pass = Vkb::Stream::Pass;
    struct Inputs {
        boost::container::small_vector<vk::VertexInputBindingDescription2EXT, 16> bindings;
        boost::container::small_vector<vk::VertexInputAttributeDescription2EXT, 16> attributes;
        boost::container::small_vector<vk::Buffer, 16> buffers;
        boost::container::small_vector<vk::DeviceSize, 16> offsets;
    };

    /// The recording thread's own, for this command buffer: it knows nothing yet when another recording began
    [[nodiscard]] static Recorder& For(vk::CommandBuffer cmd);

    void Pipeline(const Program& program);
    /// The global set, for programs that read through a row
    void GlobalSet(const Program& program);
    /// Another descriptor set was bound: the global one is not there any more
    void ForgetGlobalSet() { global_set = false; }
    /// `pass`: as the game asked for it, `drawn`: the open one (another size when the game's menus are drawn over a larger picture)
    void Settings(const Look& look, const Pass& pass, const Pass& drawn);
    void VertexInputs(const Inputs& inputs);
    void Index(vk::Buffer buffer, u64 offset, vk::IndexType type);
    void Push(const Look& look, ShaderInputs inputs);

private:
    void Forget();
    void SendSettings(const Look& look, const Pass& pass);

    vk::CommandBuffer cmd{};
    u64 generation{~0ull};
    bool global_set{};
    vk::Pipeline pipeline{};
    Look look{};
    u64 pass_kind{~0ull};
    Inputs vertex{};
    bool vertex_known{};
    vk::Buffer index{};
    u64 index_offset{~0ull};
    vk::IndexType index_type{};
};

} // namespace Core::Device::Draws
