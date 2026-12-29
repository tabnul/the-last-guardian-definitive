// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/device/stage_program.h"

#include "arico/device/stage_descriptors.h"
#include "arico/diag/switch_reader.h"
#include "base/check.h"

namespace Core::Program {

bool IsBlock1D(const Ps4Layout::Image& image) {
    static const bool enabled = Core::Diag::On("TLG_BLOCK1D", false, Core::Diag::Off::NotOne);
    if (!enabled) {
        return false;
    }
    const auto type = image.GetType();
    return (type == Ps4Layout::ImageType::Color1D || type == Ps4Layout::ImageType::Color1DArray) &&
           Ps4Layout::IsBlockCoded(image.GetDataFmt());
}

Ps4Layout::ImageType HostViewType(const Ps4Layout::Image& image, bool is_array) {
    const auto type = image.GetViewType(is_array);
    if (!IsBlock1D(image)) {
        return type;
    }
    return type == Ps4Layout::ImageType::Color1DArray ? Ps4Layout::ImageType::Color2DArray
                                                      : Ps4Layout::ImageType::Color2D;
}

void StageInfo::ReadGame(VAddr address, void* out, size_t size) {
    const auto* place = reinterpret_cast<const void*>(address);
    if (guest_need_hook) [[unlikely]] {
        guest_need_hook(place, size);
    }
    std::memcpy(out, place, size);
    if (guest_read_hook) [[unlikely]] {
        guest_read_hook(place, out, size);
    }
}

void StageInfo::AddBindings(Bindings& next) const {
    next.buffer += static_cast<u32>(buffers.size());
    if (!indexed) {
        next.unified += static_cast<u32>(buffers.size() + images.size() + samplers.size());
        return;
    }
    for (const BufferResource& buffer : buffers) {
        if (!Indexed::IsIndexedBufferType(buffer.buffer_type)) {
            ++next.unified;
            continue;
        }
        // One slot, or for the flat user data the words themselves.
        next.indexed += buffer.buffer_type == BufferType::Flatbuf ? srt_info.flattened_bufsize_dw : 1;
        // The offset and the size behind the slot. The shader tool counts them where it declares
        // the buffers; without them here the next stage of a pipeline began its row too early and
        // took this stage's offsets for its slots, and the card was lost.
        if (constant_offsets && buffer.buffer_type == BufferType::Guest && !buffer.is_written) {
            next.indexed += 2;
        }
    }
    for (const ImageResource& image : images) {
        ++(Indexed::IsIndexedImage(image) ? next.indexed : next.unified);
    }
    next.indexed += static_cast<u32>(samplers.size());
}

void StageInfo::RefreshFlatBuf() {
    if (guest_flat_hook && !replay_flat) [[unlikely]] {
        guest_flat_hook(*this, flattened_ud_buf);
        return;
    }
    if (replay_flat) [[unlikely]] {
        flattened_ud_buf = *replay_flat;
    }
    flattened_ud_buf.resize(srt_info.flattened_bufsize_dw);
    if (replay_flat) [[unlikely]] {
        return;
    }
    ASSERT(user_data.size() <= NUM_USER_DATA_REGS);
    std::memcpy(flattened_ud_buf.data(), user_data.data(), user_data.size_bytes());
    if (srt_info.walker_func) {
        srt_info.walker_func(user_data.data(), flattened_ud_buf.data());
    }
}

void StageInfo::ReadTessConstantBuffer(TessellationDataConstantBuffer& out) const {
    ASSERT(tess_consts_dword_offset >= 0); // the shader tool found the descriptor
    const auto buffer = ReadUdReg<Ps4Layout::Buffer>(tess_consts_ptr_base,
                                                     static_cast<u32>(tess_consts_dword_offset));
    ReadGame(buffer.base_address, &out, sizeof(out));
}

} // namespace Core::Program
