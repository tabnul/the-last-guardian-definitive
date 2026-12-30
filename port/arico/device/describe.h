// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>

#include "arico/device/device_interface.h"
#include "arico/device/native_device.h"

/// Hook side: the game's records of its graphics objects as the descriptions of the device interface.
namespace Core::Device {

[[nodiscard]] BufferDescription DescribeBuffer(const NativeDevice::Object& buffer);
[[nodiscard]] TextureDescription DescribeTexture(const NativeDevice::Object& texture);
[[nodiscard]] ViewDescription DescribeView(const NativeDevice::Object& view);

/// The game's state objects, by their address (not zero)
[[nodiscard]] SamplerDescription ReadSampler(u64 object);
[[nodiscard]] BlendDescription ReadBlendState(u64 object);
[[nodiscard]] RasterizerDescription ReadRasterizerState(u64 object);
[[nodiscard]] DepthStencilDescription ReadDepthStencilState(u64 object);
/// `elements` holds what the description's span points at
[[nodiscard]] VertexLayoutDescription ReadVertexLayout(u64 object, std::array<VertexElement, 32>& elements);

/// The game makes its state objects without a hook of ours: a draw or dispatch on the draw path announces what it uses, and only the first use of an object makes the call.
/// The answer is the object's name on the interface (zero for address zero: no object bound).
StateId AnnounceSampler(u64 object);
StateId AnnounceBlendState(u64 object);
StateId AnnounceRasterizerState(u64 object);
StateId AnnounceDepthStencilState(u64 object);
StateId AnnounceVertexLayout(u64 object);
/// The same for a shader; the caller has its description, `shader.id` is not zero
ShaderId AnnounceShader(const ShaderDescription& shader);
/// The game deletes the state object with this number: a later one is announced again
void ForgetAnnounced(u64 id);

} // namespace Core::Device
