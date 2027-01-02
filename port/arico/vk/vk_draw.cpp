// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/vk_draw.h"

#include "arico/diag/trims.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>

#include <boost/container/small_vector.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "arico/diag/switch_reader.h"
#include "arico/diag/native_c_path.h"
#include "arico/diag/native_debug_server.h"
#include "arico/device/shader_inputs.h"
#include "arico/diag/native_framewalk.h"
#include "arico/diag/native_marker.h"
#include "arico/diag/ring_age.h"
#include "arico/tracker/native_vkb.h"
#include "arico/vk/native_vkb_graphics.h"
#include "arico/vk/native_vkb_objects.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/vk/native_vkb_util.h"
#include "arico/tracker/resource_table.h"
#include "arico/vk/pass_listener.h"
#include "arico/vk/scene_rules.h"
#include "arico/vk/vk_buffers.h"
#include "arico/vk/vk_card.h"
#include "arico/vk/vk_card_memory.h"
#include "arico/vk/vk_context.h"
#include "arico/vk/vk_convert.h"
#include "arico/vk/vk_decisions.h"
#include "arico/vk/vk_draw_batch.h"
#include "arico/vk/vk_draw_record.h"
#include "arico/vk/vk_draw_rows.h"
#include "arico/vk/vk_fixed_state.h"
#include "arico/vk/vk_images.h"
#include "arico/vk/vk_programs.h"
#include "arico/vk/vk_samplers.h"

namespace Core::Device::Draws {

namespace {

namespace Stream = Vkb::Stream;
using boost::container::small_vector;

constexpr u64 WholeBuffer = VK_WHOLE_SIZE;

enum class Refused : u32 { NoProgram, Color, Depth, NoTarget, Buffer, Image, Sampler, VertexInput, Index, Arguments, LateBuffer, DescriptorSet, Count };
std::atomic<u64> refused[static_cast<u32>(Refused::Count)];
Core::Trims::Tally recorded{0}, recorded_rows{0};
std::atomic<u64> rows_alone{0}, row_not_possible{0}, group_cut{0}, ended_views{0}, sets{0}, pools{0};

template <class C>
void Count(C& counter) { counter.fetch_add(1, std::memory_order_relaxed); }
Result Refuse(Refused why) {
    Count(refused[static_cast<u32>(why)]);
    return Result::Failed;
}

// ---------------------------------------------------------------- what a draw renders into

struct TargetsMemo {
    struct Key {
        u64 epoch{};
        std::array<ViewId, 8> colors{};
        std::array<vk::Format, 8> formats{};
        ViewId depth;
        u32 color_count{}, color_mask{};
        bool has_depth{}, has_stencil{};
        bool operator==(const Key&) const = default;
    } key;
    PassTargets targets;
    bool filled{};
};

/// Remembers the last one: a pass has many draws. Null: `why`
const PassTargets* TargetsOf(const Program& program, const DrawState& state, Refused& why) {
    thread_local TargetsMemo memo;
    const TargetsMemo::Key key{.epoch = Images::ViewEpoch(), .colors = state.targets, .formats = program.color_formats, .depth = state.depth_target,
                               .color_count = program.color_count, .color_mask = program.color_mask, .has_depth = program.depth, .has_stencil = program.stencil};
    if (memo.filled && memo.key == key) {
        return &memo.targets;
    }
    memo.filled = false;
    PassTargets& out = memo.targets = {};
    out.pass.color_count = program.color_count;
    out.pass.extent = vk::Extent2D{~0u, ~0u};
    const auto add = [&](const Images::Target& target) {
        out.uses.push_back(Stream::ImageUse(target.image, true));
        out.pass.extent.width = std::min(out.pass.extent.width, target.extent.width);
        out.pass.extent.height = std::min(out.pass.extent.height, target.extent.height);
    };
    for (u32 i = 0; i < program.color_count; ++i) {
        if ((program.color_mask >> i & 1) == 0 || program.color_formats[i] == vk::Format::eUndefined || !state.targets[i]) {
            continue;
        }
        Images::Target target;
        if (!Images::AsTarget(state.targets[i], program.color_formats[i], target)) {
            why = Refused::Color;
            return nullptr;
        }
        out.pass.colors[i] = target.view;
        add(target);
    }
    if (program.depth) {
        Images::Target target;
        if (!state.depth_target || !Images::AsTarget(state.depth_target, vk::Format::eUndefined, target)) {
            why = Refused::Depth;
            return nullptr;
        }
        out.pass.depth = target.view;
        out.pass.depth_has_stencil = target.stencil && program.stencil;
        add(target);
    }
    if (out.uses.empty()) {
        why = Refused::NoTarget;
        return nullptr;
    }
    memo.key = key;
    memo.filled = true;
    return &out;
}

// ---------------------------------------------------------------- antialiasing: the shift of the scene's picture

/// The texture a view looks at: the same depth texture is bound through different views
TextureId TextureOf(ViewId view) {
    struct Known {
        ViewId view;
        TextureId texture;
    };
    thread_local std::array<Known, 1024> memo;
    Known& known = memo[view.value & 1023];
    if (view && !(known.view == view)) {
        ViewDescription description;
        if (!Tracker::Resources().Get(view.value, description)) {
            return {};
        }
        known = {view, description.texture};
    }
    return view ? known.texture : TextureId{};
}

bool ReadsSceneDepth(const StageBindings& pixel) {
    return std::ranges::any_of(pixel.views, [](const ViewBinding& view) { return view.memory.bytes == 0 && Vk::Scene().IsSceneDepth(TextureOf(view.view).value); });
}

u64 IndexAddress(const BufferBinding& index) { return index.memory.address & ~1ull; }

/// Decided in the order of the game's calls. A mesh is its index data, whatever shader draws it: a second pass over a surface must get the shift of its first one.
bool Shift(const Program& program, const DrawState& state, const DrawArguments& arguments, bool depth_written, std::array<float, 2>& shift) {
    Vk::SceneRules& scene = Vk::Scene();
    const u64 depth = TextureOf(state.depth_target).value;
    scene.SeeDraw(program.pixel.hash, depth);
    const bool indirect = arguments.kind == DrawKind::IndexedIndirect;
    const u64 a = indirect ? arguments.indirect.buffer.value : arguments.count;
    const u64 b = indirect ? arguments.indirect.offset : arguments.first;
    const u64 c = arguments.kind == DrawKind::Indexed ? static_cast<u32>(arguments.vertex_offset) : 0;
    const bool geometry = indirect || a > 6 || arguments.instances > 1; // not one of the full-screen quads
    u64 mesh = 0;
    if (!scene.MeshByIndexData()) {
        mesh = Vkb::Util::Mix(Vkb::Util::Mix(Vkb::Util::Mix(a, b), c), program.vertex.hash);
    } else if (const u64 index = IndexAddress(state.index_buffer); arguments.kind != DrawKind::Auto && index != 0) {
        mesh = indirect ? Vkb::Util::Mix(Vkb::Util::Mix(index, a), b) : Vkb::Util::Mix(index + b * (state.index_32bit ? 4 : 2), a);
    }
    const bool samples_depth = scene.IsSceneDepth(depth) && ReadsSceneDepth(state.pixel);
    return scene.DrawShift(depth, depth_written, geometry, samples_depth, mesh, shift);
}

// ---------------------------------------------------------------- a draw with a job of its own

/// A descriptor set for programs with more bindings than fit in the command buffer. Its pool is used again when the card is done with it. Recording threads only.
vk::DescriptorSet NewDescriptorSet(vk::DescriptorSetLayout layout) {
    struct Pool {
        vk::DescriptorPool pool;
        u64 last_submission;
    };
    thread_local std::deque<Pool> full;
    thread_local vk::DescriptorPool current{};
    const vk::Device device = Vkb::Device::Instance().GetDevice();
    const auto next = [&]() -> vk::DescriptorPool {
        if (!full.empty() && Stream::CompletedValue() >= full.front().last_submission) {
            const vk::DescriptorPool pool = full.front().pool;
            full.pop_front();
            (void)device.resetDescriptorPool(pool);
            return pool;
        }
        static constexpr std::array<vk::DescriptorPoolSize, 4> sizes{{{vk::DescriptorType::eStorageBuffer, 8192},
                                                                       {vk::DescriptorType::eSampledImage, 8192},
                                                                       {vk::DescriptorType::eStorageImage, 2048},
                                                                       {vk::DescriptorType::eSampler, 2048}}};
        const auto [result, pool] = device.createDescriptorPool({.maxSets = 256, .poolSizeCount = static_cast<u32>(sizes.size()), .pPoolSizes = sizes.data()});
        Count(pools);
        return result == vk::Result::eSuccess ? pool : vk::DescriptorPool{};
    };
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!current && !(current = next())) {
            return {};
        }
        vk::DescriptorSet set{};
        const vk::DescriptorSetAllocateInfo info{.descriptorPool = current, .descriptorSetCount = 1, .pSetLayouts = &layout};
        if (device.allocateDescriptorSets(&info, &set) == vk::Result::eSuccess) {
            Count(sets);
            return set;
        }
        full.push_back({current, Stream::RecordingValue()});
        current = next();
    }
    return {};
}

struct DrawJob final : Stream::Job {
    static void* operator new(size_t) { return Stream::JobBlocks<sizeof(DrawJob)>::Get(); }
    static void operator delete(void* p) { Stream::JobBlocks<sizeof(DrawJob)>::Put(p); }

    /// A buffer that is found when the frame's command stream reaches the draw: until then it may get its copy on the card
    struct Late {
        enum class Place : u8 { Binding, Vertices, Indices, Arguments } place{};
        u32 at{};
        bool whole_range{}; ///< `buffer.memory` is the range itself, there is no game buffer to it
        Buffers::Object buffer;
        u64 offset{}, bytes{};
    };

    void Prepare() override {
        prepared = true;
        found = FindLate();
    }
    void Run(vk::CommandBuffer cmd) override;
    bool Says(std::vector<Stream::Use>& out) const override {
        if (enlarges) {
            return false;
        }
        out.insert(out.end(), uses.begin(), uses.end());
        out.insert(out.end(), targets.uses.begin(), targets.uses.end());
        return true;
    }

    /// The card binds only multiples of its own step; the shader adds the rest
    void SetBinding(u32 at, const Storage::Memory& memory, u64 bytes) {
        const u64 rest = memory.offset & (Vkb::Device::Instance().StorageMinAlignment() - 1);
        inputs.buffer_offsets[at] = static_cast<u8>(rest);
        buffers[at] = vk::DescriptorBufferInfo{memory.buffer, memory.offset - rest, bytes + rest};
        if (memory.own) {
            uses.push_back(Stream::BufferUse(memory.buffer, memory.offset, bytes, false));
        } else {
            in_game[at] = memory.game - rest;
        }
    }
    bool Set(const Late& late, const Storage::Memory& memory) {
        switch (late.place) {
        case Late::Place::Binding: SetBinding(late.at, memory, late.bytes); return true;
        case Late::Place::Vertices:
            vertices.buffers[late.at] = memory.buffer, vertices.offsets[late.at] = memory.offset;
            vertices_in_game[late.at] = {memory.own ? nullptr : memory.game, late.bytes};
            break;
        case Late::Place::Indices:
            if (memory.offset % (index_type == vk::IndexType::eUint32 ? 4 : 2) != 0) {
                return false;
            }
            index = {memory.buffer, memory.offset, memory.own ? nullptr : memory.game, late.bytes};
            break;
        case Late::Place::Arguments:
            if ((memory.offset & 3) != 0) {
                return false;
            }
            amounts.arguments = memory.buffer, amounts.arguments_offset = memory.offset, amounts.arguments_in_game = memory.own ? nullptr : memory.game;
            break;
        }
        if (memory.own) {
            uses.push_back(Stream::BufferUse(memory.buffer, memory.offset, late.bytes, false));
        }
        return true;
    }
    /// Now, when it is in the frame's own memory; any other buffer later
    bool SetNowOrLater(const Late& late) {
        if (Storage::Memory memory; CardMemory::InRing(late.buffer.memory.address + late.offset, late.bytes, memory)) {
            return Set(late, memory);
        }
        later.push_back(late);
        return true;
    }
    [[nodiscard]] vk::Image Attachment(size_t i) const { return vk::Image{reinterpret_cast<VkImage>(targets.uses[i].handle)}; }

    Look look;
    DrawKind kind{};
    bool rows{};
    bool enlarges{}; ///< an upscaler of ours may work in its place or in front of it, with images that are not in `uses`
    PassTargets targets;
    ShaderInputs inputs;
    Uses uses;
    small_vector<vk::DescriptorBufferInfo, 24> buffers; ///< the pixel shader's, then the vertex shader's, as all bindings
    small_vector<const u8*, 24> in_game;                ///< per buffer: where it is in the game's memory, when the shader reads a copy of that (else null)
    small_vector<vk::DescriptorImageInfo, 24> images;
    small_vector<vk::Image, 24> image_of; ///< per entry of `images`
    small_vector<vk::DescriptorImageInfo, 16> samplers;
    small_vector<Late, 24> later;
    Recorder::Inputs vertices;
    small_vector<std::pair<const u8*, u64>, 16> vertices_in_game; ///< the same per vertex buffer, with its size
    IndexPlace index;
    vk::IndexType index_type{};
    Amounts amounts;
    u64 debug_id{};
    bool capture{};
    bool prepared{}, found{};

private:
    bool FindLate() {
        for (const Late& late : later) {
            Storage::Memory memory;
            const bool ok = late.whole_range ? Buffers::Find(late.buffer.memory, memory) : Buffers::Find(late.buffer, late.offset, late.bytes, memory);
            if (!ok || !Set(late, memory)) {
                return false;
            }
        }
        return true;
    }
    void CopyGameMemory();
    void UseUpscaledPicture(vk::CommandBuffer cmd);
    Stream::Pass OpenPass(vk::CommandBuffer cmd);
    bool Bind(vk::CommandBuffer cmd, Recorder& recorder);
    void Amend(vk::CommandBuffer cmd);
    [[nodiscard]] bool OneColor() const { return targets.pass.color_count == 1 && !targets.uses.empty(); }
};

void DrawJob::CopyGameMemory() {
    for (u32 i = 0; i < buffers.size(); ++i) {
        if (in_game[i] != nullptr) {
            Stream::GameRead(in_game[i], buffers[i].range, buffers[i].buffer, buffers[i].offset);
        }
    }
    for (u32 i = 0; i < vertices.buffers.size(); ++i) {
        if (const auto [game, bytes] = vertices_in_game[i]; game != nullptr) {
            Stream::GameRead(game, bytes, vertices.buffers[i], vertices.offsets[i]);
        }
    }
    CopyFromGame(index, amounts);
}

/// With HDR the game enlarges in its output pass, which reads the picture: it gets the upscaled one
void DrawJob::UseUpscaledPicture(vk::CommandBuffer cmd) {
    small_vector<vk::Image, 8> reads;
    for (const vk::Image image : image_of) {
        if (std::ranges::find(reads, image) == reads.end()) {
            reads.push_back(image);
        }
    }
    vk::Image source{};
    vk::ImageView upscaled{};
    if (Vk::Hdr().OutputPass(cmd, {reads.data(), reads.size()}, source, upscaled)) {
        for (u32 i = 0; i < images.size(); ++i) {
            if (image_of[i] == source) {
                images[i].imageView = upscaled;
            }
        }
    }
}

/// With HDR the game draws its menus into the small picture: they go into a full-size one instead
Stream::Pass DrawJob::OpenPass(vk::CommandBuffer cmd) {
    Stream::Pass pass = targets.pass;
    Vk::HdrUiTargets large;
    if (look.program->color_formats[0] == vk::Format::eB10G11R11UfloatPack32 && OneColor() &&
        static_cast<float>(pass.extent.width) < look.fixed->viewports[0].width && Vk::Hdr().TakesInterfaceDraw(look.fixed->viewports[0].width, look.fixed->clip_disabled, true) &&
        Vk::Hdr().InterfaceTargets(cmd, Attachment(0), pass.depth && targets.uses.size() >= 2 ? Attachment(targets.uses.size() - 1) : vk::Image{}, large)) {
        pass.colors[0] = large.color;
        pass.depth = large.depth;
        pass.extent = large.extent;
        pass.layers = 1;
        small_vector<Stream::Use, 2> attachments{Stream::ImageUse(large.color_image, true)};
        if (large.depth) {
            attachments.push_back(Stream::ImageUse(large.depth_image, true));
        }
        (void)Stream::UsePass(cmd, pass, {attachments.data(), attachments.size()});
    } else {
        (void)Stream::UsePass(cmd, pass, {targets.uses.data(), targets.uses.size()});
    }
    return pass;
}

bool DrawJob::Bind(vk::CommandBuffer cmd, Recorder& recorder) {
    const auto& program = *look.program;
    if (rows) {
        recorder.GlobalSet(program);
        return true;
    }
    small_vector<vk::WriteDescriptorSet, 64> writes;
    u32 buffer = 0, image = 0, sampler = 0;
    const auto write = [&](vk::DescriptorType type) -> vk::WriteDescriptorSet& {
        return writes.emplace_back(vk::WriteDescriptorSet{.dstBinding = static_cast<u32>(writes.size()), .descriptorCount = 1, .descriptorType = type});
    };
    const auto stage = [&](const Stage& of) {
        for (size_t i = 0; i < of.buffers.size(); ++i) {
            write(vk::DescriptorType::eStorageBuffer).pBufferInfo = &buffers[buffer++];
        }
        for (const ImagePlace& place : of.images) {
            write(place.written ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage).pImageInfo = &images[image++];
        }
        for (size_t i = 0; i < of.samplers.size(); ++i) {
            write(vk::DescriptorType::eSampler).pImageInfo = &samplers[sampler++];
        }
    };
    if (program.has_pixel) {
        stage(program.pixel);
    }
    stage(program.vertex);
    if (writes.empty()) {
        return true;
    }
    if (program.push_descriptors) {
        cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, program.layout, 0, writes);
    } else {
        const vk::DescriptorSet set = NewDescriptorSet(program.set_layout);
        if (!set) {
            return false;
        }
        for (vk::WriteDescriptorSet& entry : writes) {
            entry.dstSet = set;
        }
        Vkb::Device::Instance().GetDevice().updateDescriptorSets(writes, {});
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, program.layout, 0, set, {});
    }
    recorder.ForgetGlobalSet();
    return true;
}

/// Debug: the draw's time on the card, and its line in the capture of one frame
void DrawJob::Amend(vk::CommandBuffer cmd) {
    const u64 vs = look.program->vertex.hash, ps = look.program->pixel.hash;
    const bool indirect = kind == DrawKind::IndexedIndirect;
    Stream::StampDraw(debug_id, vs, ps, indirect ? 0 : amounts.count, amounts.instances);
    if (!capture) {
        return;
    }
    nlohmann::json views = nlohmann::json::array();
    for (const vk::DescriptorImageInfo& image : images) {
        views.push_back(fmt::format("{:#x}", reinterpret_cast<u64>(static_cast<VkImageView>(image.imageView))));
    }
    std::string pushed;
    for (const u8 byte : std::bit_cast<std::array<u8, sizeof(inputs)>>(inputs)) {
        pushed += fmt::format("{:02x}", byte);
    }
    const Stream::Pass& pass = targets.pass;
    (void)Stream::NoteCapturedDraw({{"id", debug_id}, {"vs", fmt::format("{:016x}", vs)}, {"ps", fmt::format("{:016x}", ps)},
                                    {"kind", indirect ? "indirect" : kind == DrawKind::Auto ? "auto" : "indexed"}, {"count", amounts.count}, {"first", amounts.first},
                                    {"instances", amounts.instances}, {"targets", pass.color_count}, {"size", fmt::format("{}x{}", pass.extent.width, pass.extent.height)},
                                    {"depth", static_cast<bool>(pass.depth)}, {"images", std::move(views)}, {"push_data_hex", std::move(pushed)}},
                                   {buffers.data(), buffers.size()});
}

/// The draw as the pass listeners get it. `context` points into the lists beside it, so this is made in place and not copied.
struct ListenedDraw {
    ListenedDraw(const DrawJob& job, vk::CommandBuffer cmd) {
        const Stream::Pass& pass = job.targets.pass;
        size_t next = 0; // the attachments stand one after the other, without the targets that are not drawn to, and the depth image last
        for (u32 i = 0; i < pass.color_count; ++i) {
            colors[i] = pass.colors[i] ? job.Attachment(next++) : vk::Image{};
        }
        for (const Stream::Use& use : job.uses) {
            const vk::Image image{reinterpret_cast<VkImage>(use.handle)};
            if (use.write || std::ranges::find(reads, image) != reads.end()) {
                continue;
            }
            Images::Facts facts;
            if (Images::OfHandle(image, facts) && !facts.texture.shape.depth_target) {
                reads.push_back(image);
            }
        }
        context = {.cmd = cmd,
                   .vs_hash = job.look.program->vertex.hash,
                   .ps_hash = job.look.program->pixel.hash,
                   .extent = pass.extent,
                   .color_attachments = {colors.data(), pass.color_count},
                   .depth_image = pass.depth ? job.Attachment(next) : vk::Image{},
                   .sampled_images = {reads.data(), reads.size()}};
    }
    ListenedDraw(const ListenedDraw&) = delete;
    ListenedDraw& operator=(const ListenedDraw&) = delete;

    std::array<vk::Image, 8> colors{};
    small_vector<vk::Image, 32> reads;
    Vk::PassContext context;
};

void DrawJob::Run(vk::CommandBuffer cmd) {
    const auto& program = *look.program;
    if (!(prepared ? found : FindLate())) {
        Count(refused[static_cast<u32>(Refused::LateBuffer)]);
        return;
    }
    CopyGameMemory();
    Stream::SetHazardTag(program.pixel.hash);
    Stream::Hazard(cmd, std::span<const Stream::Use>{uses.data(), uses.size()});
    std::optional<ListenedDraw> listened;
    if (Vk::AnyPassListener() && Vk::SeesDraw(program.vertex.hash, program.pixel.hash)) [[unlikely]] {
        listened.emplace(*this, cmd);
        if (Vk::BeforeDraw(listened->context)) {
            Vk::AfterDraw(listened->context);
            return;
        }
    }
    if (program.hdr_output && Vk::Hdr().Enlarges()) [[unlikely]] {
        UseUpscaledPicture(cmd);
    }
    const Stream::Pass pass = OpenPass(cmd);
    Recorder& recorder = Recorder::For(cmd);
    recorder.Pipeline(program);
    if (!Bind(cmd, recorder)) {
        Count(refused[static_cast<u32>(Refused::DescriptorSet)]);
        return;
    }
    recorder.Push(look, inputs);
    recorder.Settings(look, targets.pass, pass);
    recorder.VertexInputs(vertices);
    if (listened) [[unlikely]] {
        listened->context.extent = pass.extent;
    }
    const bool smaa_decided = program.vertex.hash == Vk::SmaaVs && look.smaa_left_out >= 0; // by the recorded frame: nobody else is asked
    if (listened && !smaa_decided && Vk::DrawInPass(listened->context)) [[unlikely]] {
        // a listener recorded its own commands in place of the draw command
    } else if (smaa_decided && look.smaa_left_out != 0) [[unlikely]] {
        // the game's own antialiasing was off: its passes leave nothing behind
        const vk::ClearAttachment clear{.aspectMask = vk::ImageAspectFlagBits::eColor, .colorAttachment = 0, .clearValue = {}};
        cmd.clearAttachments(clear, vk::ClearRect{.rect = {{0, 0}, pass.extent}, .baseArrayLayer = 0, .layerCount = 1});
    } else if (kind == DrawKind::Auto) {
        cmd.draw(amounts.count, amounts.instances, static_cast<u32>(amounts.first_vertex), 0);
    } else {
        recorder.Index(index.buffer, index.offset, index_type);
        RecordIndexed(cmd, amounts);
    }
    if (listened) [[unlikely]] {
        Vk::AfterDraw(listened->context);
    }
    if (debug_id != 0) [[unlikely]] {
        Amend(cmd);
    }
}

// ---------------------------------------------------------------- what the game has bound

/// Fills a job with everything a program without rows reads
class Finder {
public:
    Finder(const DrawState& state_, DrawJob& job_) : state{state_}, job{job_}, settings{Decisions::Samplers(job_.look.program->color_mask)} {}

    bool Stage(const Draws::Stage& stage, const StageBindings& bound, Refused& why) {
        why = Refused::Buffer;
        for (const BufferPlace& place : stage.buffers) {
            if (!Buffer(place, bound)) {
                return false;
            }
        }
        why = Refused::Image;
        for (const ImagePlace& place : stage.images) {
            const ViewBinding* view = place.known ? ViewAt(bound, place.slot) : nullptr;
            vk::ImageView shown{};
            vk::Image image{};
            if (view == nullptr || !Images::Shown(view->view, place.shape, shown, &image)) {
                return false;
            }
            job.images.push_back({{}, shown, vk::ImageLayout::eGeneral});
            job.image_of.push_back(image);
            job.uses.push_back(Stream::ImageUse(image, place.written));
        }
        why = Refused::Sampler;
        for (const SamplerPlace& place : stage.samplers) {
            if (!Sampler(place, bound)) {
                return false;
            }
        }
        return true;
    }

    /// Every input reads from the start of its own binding, so the pipeline does not depend on the vertex layout
    bool VertexInputs() {
        const Program& program = *job.look.program;
        std::shared_ptr<const Tracker::VertexLayout> layout;
        if (program.inputs.empty()) {
            return true;
        }
        if (!Tracker::Resources().Get(state.vertex_layout.value, layout) || layout == nullptr) {
            return false;
        }
        for (u32 i = 0; i < program.inputs.size(); ++i) {
            const VertexInput& input = program.inputs[i];
            if (!input.known || input.element >= layout->elements.size()) {
                return false;
            }
            const VertexElement& element = layout->elements[input.element];
            const BufferBinding* bound = At(state.vertex_buffers, element.slot);
            const u64 start = bound != nullptr ? bound->offset + element.offset + input.offset : 0;
            if (bound == nullptr || bound->memory.bytes <= start) {
                return false;
            }
            vk::Format format = input.format;
            if (format == vk::Format::eUndefined) {
                u32 data = 0, number = 0;
                NativeDraw::VertexFormatOf(element.format, data, number);
                format = Vk::Convert::SurfaceFormat(data, number);
            }
            job.vertices.bindings.push_back({.binding = i, .stride = bound->stride, .inputRate = input.rate, .divisor = input.divisor});
            job.vertices.attributes.push_back({.location = i, .binding = i, .format = format, .offset = 0});
            job.vertices.buffers.emplace_back();
            job.vertices.offsets.emplace_back();
            job.vertices_in_game.emplace_back();
            if (!job.SetNowOrLater({.place = DrawJob::Late::Place::Vertices, .at = i, .buffer = {bound->buffer.value, bound->buffer.value, bound->memory},
                                    .offset = start, .bytes = bound->memory.bytes - start})) {
                return false;
            }
        }
        return true;
    }

private:
    bool Buffer(const BufferPlace& place, const StageBindings& bound) {
        const u32 at = static_cast<u32>(job.buffers.size());
        if (at >= ShaderInputs::MostBuffers) {
            return false;
        }
        job.buffers.emplace_back();
        job.in_game.emplace_back();
        switch (place.from) {
        case From::Slot: return place.slot.kind == SlotKind::Constant ? Constants(at, place, bound) : View(at, place, bound);
        case From::Shader: return Later(at, place.constants);
        case From::Counters: // the counters are a resource like any other: a shader's writes order the later users
            job.buffers[at] = vk::DescriptorBufferInfo{Stream::GdsBuffer(), 0, WholeBuffer};
            job.uses.push_back(Stream::BufferUse(Stream::GdsBuffer(), 0, WholeBuffer, place.written));
            return true;
        case From::Empty: job.buffers[at] = vk::DescriptorBufferInfo{Stream::NullBuffer(), 0, WholeBuffer}; return true;
        case From::UserWords: Copy(at, bound.user_words.data(), bound.user_words.size_bytes(), std::max<u64>(bound.user_words.size_bytes(), 16)); return true;
        case From::SharedMemory:
        case From::Nowhere: break;
        }
        return false;
    }
    /// Constants are read where the game put them for this frame; anywhere else the game may write the next values before the card reads these, so they are copied now
    bool Constants(u32 at, const BufferPlace& place, const StageBindings& bound) {
        const BufferBinding* constants = At(bound.constants, place.slot.slot);
        if (constants == nullptr || constants->memory.address == 0 || constants->memory.bytes == 0) {
            return false;
        }
        const MemoryRange& range = constants->memory;
        Storage::Memory memory;
        if (CardMemory::InRing(range.address, range.bytes, memory)) {
            job.SetBinding(at, memory, range.bytes);
            return true;
        }
        if (!place.written && range.bytes <= CardMemory::MostCopiedConstants) {
            Copy(at, reinterpret_cast<const void*>(range.address), range.bytes, range.bytes);
            return true;
        }
        return Later(at, range);
    }
    bool View(u32 at, const BufferPlace& place, const StageBindings& bound) {
        const ViewBinding* view = place.slot.kind == SlotKind::View ? At(bound.views, place.slot.slot) : nullptr; // no draw of the game writes a buffer
        return view != nullptr && view->memory.bytes != 0 && view->size != 0 &&
               job.SetNowOrLater({.place = DrawJob::Late::Place::Binding, .at = at, .buffer = {view->buffer.value, view->buffer.value, view->memory},
                                  .offset = view->offset, .bytes = view->size});
    }
    bool Later(u32 at, const MemoryRange& range) {
        job.later.push_back({.place = DrawJob::Late::Place::Binding, .at = at, .whole_range = true, .buffer = {.memory = range}, .bytes = range.bytes});
        return range.bytes != 0;
    }
    void Copy(u32 at, const void* data, u64 bytes, u64 size) {
        const Stream::Slice slice = Stream::HostRing(size, Vkb::Device::Instance().StorageMinAlignment());
        if (bytes != 0) {
            std::memcpy(slice.data, data, bytes);
        }
        std::memset(static_cast<u8*>(slice.data) + bytes, 0, size - bytes);
        job.buffers[at] = vk::DescriptorBufferInfo{slice.buffer, slice.offset, size};
    }
    bool Sampler(const SamplerPlace& place, const StageBindings& bound) {
        const Vk::SamplerLook look = Vk::ForSampler(settings, place.compare);
        const Samplers::Use use{.compare = place.compare, .bias_quarters = look.bias_q, .anisotropy = look.aniso};
        vk::Sampler sampler{};
        if (place.constant != nullptr) {
            sampler = Samplers::ForConstant(*place.constant, use);
        } else if (const SamplerBinding* binding = place.known ? At(bound.samplers, place.slot) : nullptr; binding != nullptr) {
            SamplerDescription description;
            sampler = Tracker::Resources().Get(binding->sampler.value, description) ? Samplers::For(description, use) : vk::Sampler{};
        }
        job.samplers.push_back({sampler, {}, vk::ImageLayout::eUndefined});
        return static_cast<bool>(sampler);
    }

    const DrawState& state;
    DrawJob& job;
    Vk::SamplerLook settings;
};

// ---------------------------------------------------------------- one draw

/// A draw may only read what the game has now: a view that has ended is a mistake of the game's caller or of ours, and its memory may belong to something else by now.
/// Such a draw is left out; this says so in the log.
void NoteEndedViews(const DrawState& state) {
    for (const StageBindings* stage : {&state.pixel, &state.vertex}) {
        for (const ViewBinding& view : stage->views) {
            if (ViewDescription known; view.ended || (view.view && !Tracker::Resources().Get(view.view.value, known))) {
                Count(ended_views);
                TLG_RARE("ended_view_bound", "a draw has a view bound (slot {}, {} shader) that has ended; the draw is left out", view.slot, stage == &state.pixel ? "pixel" : "vertex");
            }
        }
    }
}

struct Draw {
    const DrawState& state;
    const DrawArguments& arguments;
    const VkbVulkan::FixedState& fixed;

    [[nodiscard]] bool Indirect() const { return arguments.kind == DrawKind::IndexedIndirect; }
    [[nodiscard]] vk::IndexType IndexType() const { return state.index_32bit ? vk::IndexType::eUint32 : vk::IndexType::eUint16; }
    [[nodiscard]] u64 IndexStep() const { return state.index_32bit ? 4 : 2; }
    /// The part of the index buffer the draw reads: of an indirect draw the whole of it
    [[nodiscard]] u64 IndexBytes() const { return (Indirect() ? u64{arguments.count} : u64{arguments.first} + arguments.count) * IndexStep(); }
    [[nodiscard]] BufferBinding Indices() const {
        BufferBinding indices = state.index_buffer;
        indices.memory.address = IndexAddress(indices);
        return indices;
    }
    [[nodiscard]] Look MakeLook(const Program& program) const { return {.program = &program, .fixed = &fixed}; }
    [[nodiscard]] ShaderInputs Inputs() const {
        return {.x_offset = fixed.transform.x_offset, .y_offset = fixed.transform.y_offset, .x_scale = fixed.transform.x_scale, .y_scale = fixed.transform.y_scale};
    }
    [[nodiscard]] Amounts MakeAmounts(const Program& program) const {
        Amounts amounts{.count = arguments.count, .first = arguments.first, .instances = std::max(arguments.instances, 1u)};
        if (!Indirect() && program.card_adds_first_vertex) {
            amounts.first_vertex = arguments.kind == DrawKind::Auto ? static_cast<s32>(arguments.first) : arguments.vertex_offset;
        }
        return amounts;
    }
    void Decide(Look& look) const {
        Decisions::Look& noted = Decisions::noted;
        if (Decisions::given) [[unlikely]] {
            look.jittered = Decisions::given->jittered, look.jitter = Decisions::given->jitter, look.smaa_left_out = Decisions::given->smaa_left_out;
        } else if (Vk::Scene().On()) {
            look.jittered = Shift(*look.program, state, arguments, fixed.depth_write, look.jitter);
        }
        noted.jittered = look.jittered, noted.jitter = look.jitter, noted.smaa_left_out = look.smaa_left_out;
        if (look.program->vertex.hash == Vk::SmaaVs && look.smaa_left_out < 0) [[unlikely]] {
            noted.smaa_left_out = Vk::Scene().LeavesOutGameSmaa() ? 1 : 0;
        }
    }
};

void NoteDraw(const Draw& draw, const Program& program, const Stream::Pass& pass) {
    Vkb::Census::Work(0);
    if (Marker::Enabled()) {
        Marker::NoteRow({.vs_hash = program.vertex.hash,
                         .ps_hash = program.pixel.hash,
                         .color0 = draw.state.targets[0].value,
                         .depth = draw.state.depth_target.value,
                         .frame = static_cast<u32>(DebugServer::PresentCount()),
                         .count = draw.arguments.count,
                         .instances = draw.arguments.instances,
                         .kind = static_cast<u8>(draw.Indirect() ? 1 : 0),
                         .draw_class = 15,
                         .flags = 2,
                         .colors = static_cast<u8>(pass.color_count),
                         .width = static_cast<u16>(pass.extent.width),
                         .height = static_cast<u16>(pass.extent.height)});
    }
}

/// With HDR: a draw of the menus, which goes into a full-size picture of ours (DrawJob::OpenPass)
bool GoesIntoLargePicture(const Draw& draw, const Program& program) {
    return program.color_formats[0] == vk::Format::eB10G11R11UfloatPack32 && Vk::Hdr().TakesInterfaceDraw(draw.fixed.viewports[0].width, draw.fixed.clip_disabled, false);
}

/// Draws that something must happen before or after in the command stream, or that go into other targets than the game's
bool NeedsOwnJob(const Draw& draw, const Program& program) {
    return !program.inputs.empty() || program.hdr_output || program.vertex.hash == Vk::SmaaVs || GoesIntoLargePicture(draw, program) ||
           FrameWalk::DebuggerMode() || (Vk::AnyPassListener() && Vk::WantsDraw(program.vertex.hash, program.pixel.hash));
}

/// Everything a draw with a row reads. False: not possible with a row
bool FindForRow(const Draw& draw, const Program& program, u64 group, Uses& uses, RowDraw& out) {
    out = {.look = draw.MakeLook(program), .inputs = draw.Inputs(), .index_type = draw.IndexType(), .amounts = draw.MakeAmounts(program)};
    const BufferBinding indices = draw.Indices();
    const u64 bytes = draw.IndexBytes();
    if (!indices.buffer || indices.memory.address == 0 || bytes == 0 || !FindIndex(indices, bytes, group, uses, out.index) || out.index.offset % draw.IndexStep() != 0) {
        return false;
    }
    if (draw.Indirect()) {
        const IndirectArguments& indirect = draw.arguments.indirect;
        Storage::Memory found;
        if (!indirect.buffer || !Buffers::Find({indirect.buffer.value, indirect.buffer.value, indirect.memory}, indirect.offset, IndirectBytes, found) || (found.offset & 3) != 0) {
            return false;
        }
        out.amounts.arguments = found.buffer, out.amounts.arguments_offset = found.offset;
        if (found.own) {
            uses.push_back(Stream::BufferUse(found.buffer, found.offset, IndirectBytes, false));
        } else {
            out.amounts.arguments_in_game = found.game;
        }
    }
    return MakeRow(program, draw.state, group, uses, out.inputs.row);
}

/// Through the global set, into the thread's open batch. Several threads draw like this at once: nothing here is shared between them.
bool AddRow(const Draw& draw, const Program& program, const PassTargets& targets) {
    const RingAge::Reader reader{{.first = program.vertex.hash, .second = program.has_pixel ? program.pixel.hash : 0, .draw = true}};
    Uses uses;
    RowDraw row;
    u64 group = OpenGroup(targets.pass);
    if (group == 0) {
        group = NewGroup();
    } else {
        if (!FindForRow(draw, program, group, uses, row)) {
            FlushBatch(); // what was found before that counts as named in this batch, and is not
            return false;
        }
        if (OpenGroup(targets.pass) == group) {
            draw.Decide(row.look);
            AddToBatch(group, targets, uses, row);
            return true;
        }
        // finding a resource made other work, which sent the batch off: what it had named is missing in `uses`
        Count(group_cut);
        uses.clear();
        group = NewGroup();
    }
    if (!FindForRow(draw, program, group, uses, row)) {
        return false;
    }
    draw.Decide(row.look);
    AddToBatch(group, targets, uses, row);
    return true;
}

Result Alone(const Draw& draw, const Program& program, const PassTargets& targets, bool rows) {
    const RingAge::Reader reader{{.first = program.vertex.hash, .second = program.has_pixel ? program.pixel.hash : 0, .draw = true}};
    auto job = std::make_unique<DrawJob>();
    job->work = Stream::Work::Draw;
    job->look = draw.MakeLook(program);
    job->kind = draw.arguments.kind;
    job->rows = rows;
    job->enlarges = Vk::Scene().EnlargesInDraw(program.pixel.hash) || (program.hdr_output && Vk::Hdr().Enlarges()) || GoesIntoLargePicture(draw, program);
    job->targets = targets;
    if (rows) {
        RowDraw row;
        if (!FindForRow(draw, program, NewGroup(), job->uses, row)) {
            return Result::NotBuilt; // the caller takes the other program
        }
        job->inputs = row.inputs, job->index = row.index, job->index_type = row.index_type, job->amounts = row.amounts;
        if (!program.inputs.empty()) {
            if (Finder finder{draw.state, *job}; !finder.VertexInputs()) {
                return Refuse(Refused::VertexInput);
            }
        }
    } else {
        job->inputs = draw.Inputs();
        job->index_type = draw.IndexType();
        job->amounts = draw.MakeAmounts(program);
        Finder finder{draw.state, *job};
        if (Refused why{}; (program.has_pixel && !finder.Stage(program.pixel, draw.state.pixel, why)) || !finder.Stage(program.vertex, draw.state.vertex, why)) {
            NoteEndedViews(draw.state);
            return Refuse(why);
        }
        if (!finder.VertexInputs()) {
            return Refuse(Refused::VertexInput);
        }
        if (draw.arguments.kind != DrawKind::Auto) {
            const BufferBinding indices = draw.Indices();
            const u64 bytes = draw.IndexBytes();
            if (!indices.buffer || indices.memory.address == 0 || bytes == 0 ||
                !job->SetNowOrLater({.place = DrawJob::Late::Place::Indices, .buffer = {indices.buffer.value, indices.buffer.value, indices.memory}, .bytes = bytes})) {
                return Refuse(Refused::Index);
            }
        }
        if (draw.Indirect()) {
            const IndirectArguments& indirect = draw.arguments.indirect;
            if (!indirect.buffer) {
                return Refuse(Refused::Arguments);
            }
            job->later.push_back({.place = DrawJob::Late::Place::Arguments, .buffer = {indirect.buffer.value, indirect.buffer.value, indirect.memory},
                                  .offset = indirect.offset, .bytes = IndirectBytes});
        }
    }
    draw.Decide(job->look);
    if (FrameWalk::DebuggerMode()) [[unlikely]] {
        static std::atomic<u64> last_id{0};
        job->debug_id = last_id.fetch_add(1, std::memory_order_relaxed) + 1;
        if (Stream::FrameCaptureOn()) {
            job->capture = true;
            Stream::CaptureDrawQueued();
        }
    }
    Stream::Enqueue(std::move(job));
    return Result::Done;
}

} // namespace

Result Run(const DrawState& state, const DrawArguments& arguments) {
    if (!Vkb::Device::Ready() || state.program.state == 0) {
        return Refuse(Refused::NoProgram);
    }
    const Draw draw{state, arguments, *reinterpret_cast<const VkbVulkan::FixedState*>(state.program.state)};
    static std::mutex one_at_a_time; // draws with a job of their own: the notes for the antialiasing and the frame generation have one writer
    Refused why{};

    if (const Program* program = Programs::Row(state.program, &Vkb::Graphics::RowProgramOf); program != nullptr && arguments.kind != DrawKind::Auto) {
        const PassTargets* targets = TargetsOf(*program, state, why);
        if (targets == nullptr) {
            return Refuse(why);
        }
        bool done = false;
        if (!NeedsOwnJob(draw, *program)) {
            done = AddRow(draw, *program, *targets);
        } else if (!program->hdr_output && !(program->vertex.hash == Vk::SmaaVs && Vk::Scene().GameSmaaWithoutRow())) { // (HDR output: that pass gets another picture bound, not with a row)
            std::scoped_lock lock{one_at_a_time};
            const Result result = Alone(draw, *program, *targets, true);
            if (result == Result::Failed) {
                return result;
            }
            done = result == Result::Done;
            if (done) {
                Count(rows_alone);
            }
        }
        if (done) {
            Count(recorded_rows);
            NoteDraw(draw, *program, targets->pass);
            return Result::Done;
        }
        Count(row_not_possible);
    }

    const Program* program = Programs::Draw(state.program, &Vkb::Graphics::ProgramOf);
    if (program == nullptr) {
        return Refuse(Refused::NoProgram);
    }
    const PassTargets* targets = TargetsOf(*program, state, why);
    if (targets == nullptr) {
        return Refuse(why);
    }
    std::scoped_lock lock{one_at_a_time};
    const Result result = Alone(draw, *program, *targets, false);
    if (result == Result::Done) {
        Count(recorded);
        NoteDraw(draw, *program, targets->pass);
    }
    return result;
}

void Flush() { FlushBatch(); }

nlohmann::json Refusals() {
    constexpr const char* names[] = {"no_program", "color_target", "depth_target", "no_target", "buffer", "image", "sampler", "vertex_input", "index_buffer", "arguments", "late_buffer", "descriptor_set"};
    static_assert(std::size(names) == static_cast<u32>(Refused::Count));
    nlohmann::json out = nlohmann::json::object();
    for (u32 i = 0; i < std::size(names); ++i) {
        out[names[i]] = refused[i].load(std::memory_order_relaxed);
    }
    return out;
}

void Publish() {
    nlohmann::json report{{"own_bindings", recorded.load()}, {"rows", recorded_rows.load()}, {"rows_with_own_job", rows_alone.load()}, {"row_not_possible", row_not_possible.load()},
                          {"batch_sent_while_adding", group_cut.load()}, {"ended_views_bound", ended_views.load()}, {"descriptor_sets", sets.load()},
                          {"descriptor_pools", pools.load()}, {"batches", ReportBatches()}, {"row_lookups", ReportRows()}};
    nlohmann::json& reasons = report["refused"] = nlohmann::json::object();
    // Held in a variable: a range-for over items() of a temporary reads freed memory with compilers
    // that do not keep the temporary alive for the loop (GCC 14; hung or crashed replay-test on Linux).
    const nlohmann::json refusals = Refusals();
    for (const auto& [name, n] : refusals.items()) {
        if (n != 0) {
            reasons[name] = n;
        }
    }
    DebugServer::Publish("device_draw", std::move(report));
}

} // namespace Core::Device::Draws
