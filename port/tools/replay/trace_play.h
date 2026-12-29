// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <functional>
#include <map>
#include <set>
#include <string>

#include "arico/diag/trace_calls.h"

/// Reads the calls and objects of a recorded frame and makes them again on a device. It knows no graphics card: what a texture's contents or a program is, main.cpp decides.
namespace Core::Trace {

class Player {
public:
    Player(Device::Interface& device_, Unpack::Place place_) : device{device_}, place{std::move(place_)} {}

    /// The bytes of a draw's fixed-function state -> the number it goes by in ProgramId::state. Unset: 0.
    std::function<u64(std::span<const u8>)> fixed_state;
    /// Whether a vertex can have this DXGI format here. Unset: any.
    std::function<bool(u32)> vertex_format;
    /// Only read, make nothing: `place` is told every range of game memory in the block
    bool only_read{};
    /// Of the calls that were made
    std::set<u8> queues;

    struct Made {
        Device::Call call{};
        Device::Result recorded{}, answer{};
        bool left_out{};                ///< a call the replay does not make: `Why` says why not
        Device::TextureId presented{};  ///< of a Present
    };
    /// False: the block cannot be read (`error`)
    bool PlayCall(std::span<const u8> block, Made& made, std::string& error);
    bool PlayObject(std::span<const u8> block, std::string& error);

    /// Why this call is not made again; null: it is
    [[nodiscard]] static const char* LeftOut(Device::Call call);

private:
    template <Device::Call call, class Do>
    Device::Result Read(Unpack& in, Do&& make);

    /// Notes a vertex format that is not known here in `refused`
    void Check(const Device::VertexLayoutDescription& layout);

    Device::Interface& device;
    Unpack::Place place;
    std::string refused;
    std::map<u64, u64> units; ///< the numbers of BeginLabelUnit: the game's -> ours
};

} // namespace Core::Trace
