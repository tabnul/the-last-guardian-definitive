// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/vk_dispatch.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>

#include <boost/container/small_vector.hpp>
#include <nlohmann/json.hpp>

#include "arico/diag/switch_reader.h"
#include "arico/diag/native_debug_server.h"
#include "arico/diag/native_marker.h"
#include "arico/diag/native_test_delay.h"
#include "arico/diag/trims.h"
#include "arico/tracker/native_vkb.h"
#include "arico/vk/native_vkb_compute.h"
#include "arico/vk/native_vkb_objects.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/systems/simulation_rate.h"
#include "arico/tracker/particle_records.h"
#include "arico/tracker/resource_table.h"
#include "arico/vk/pass_listener.h"
#include "arico/vk/scene_rules.h"
#include "arico/vk/vk_buffers.h"
#include "arico/vk/vk_card.h"
#include "arico/vk/vk_card_memory.h"
#include "arico/vk/vk_context.h"
#include "arico/vk/vk_dispatch_thread.h"
#include "arico/vk/vk_decisions.h"
#include "arico/vk/vk_images.h"
#include "arico/vk/vk_landings.h"
#include "arico/vk/vk_samplers.h"
#include "arico/vk/vk_shader_inputs.h"
#include "arico/vk/vk_trace.h"
#include "platform/settings/tlg_settings.h"

namespace Core::Device::Dispatches {

namespace {

namespace Stream = Core::Vkb::Stream;
using boost::container::small_vector;

constexpr u64 WholeBuffer = VK_WHOLE_SIZE;
constexpr u64 MostSharedMemory = 8u << 20;
constexpr u64 IndirectBytes = 3 * sizeof(u32);

enum class Refused : u32 { Arrays, Buffer, Image, Sampler, SharedMemory, Arguments, Count };
std::atomic<u64> refused[static_cast<u32>(Refused::Count)];
std::atomic<u64> recorded{0}, recorded_async{0}, recorded_indirect{0}, counter_starts{0}, wide_dispatches{0}, constants_copied{0}, ranges_narrowed{0}, ranges_whole{0};
std::atomic<u64> batch_kept{0}, batch_read{0}, batch_different{0};

void Count(std::atomic<u64>& counter) {
    counter.fetch_add(1, std::memory_order_relaxed);
}
Result Refuse(Refused why) {
    Count(refused[static_cast<u32>(why)]);
    return Result::Failed;
}

/// TLG_VKB_WRITE_WINDOWS=1: a written buffer counts as written only where the shader can write
bool NarrowWrites() {
    static const bool on = Diag::On("TLG_VKB_WRITE_WINDOWS", false, Diag::Off::NotOne);
    return on;
}

/// One dispatch, with everything it needs found. It is recorded later, on the recording thread, in the order of the game's calls.
struct Work {
    vk::Pipeline pipeline{};
    vk::PipelineLayout layout{};
    u64 hash{}, shader{};
    bool async{};
    u32 x{}, y{}, z{};
    vk::Buffer arguments{};
    u64 arguments_offset{};
    const u8* arguments_in_game{}; ///< they are in the game's memory: the card reads a copy
    ShaderInputs inputs{};
    small_vector<vk::DescriptorBufferInfo, 16> buffers;
    small_vector<const u8*, 16> in_game;    ///< per buffer: where it is in the game's memory, when the shader reads a copy of that (else null)
    small_vector<Storage::Memory, 2> results; ///< written buffers whose contents the processor brings to the game's memory
    small_vector<vk::DescriptorImageInfo, 16> images;
    small_vector<vk::DescriptorType, 16> image_types;
    small_vector<vk::DescriptorImageInfo, 8> samplers;
    small_vector<Stream::Use, 32> uses;
    struct CounterStart {
        u64 offset{};
        u32 value{};
    };
    small_vector<CounterStart, 4> counters;
    Stream::LanternFootprint particles{};
    Vk::DispatchNotes notes; ///< what the pass listeners take along; empty without one
    std::vector<std::pair<u64, std::string>> dumps; ///< debug: images to write to files after the dispatch

    void Record(vk::CommandBuffer cmd);
    void WaitForInputs(vk::CommandBuffer cmd);
    void Bind(vk::CommandBuffer cmd);
};
void StartCounters(vk::CommandBuffer cmd, std::span<const Work::CounterStart> counters);

void Work::WaitForInputs(vk::CommandBuffer cmd) {
    const bool particle_shader = Stream::IsLanternShader(hash);
    Stream::SetHazardTag(hash);
    Stream::SetLanternFootprint(particle_shader ? &particles : nullptr);
    Stream::SetJobAsync(async);
    Stream::Hazard(cmd, std::span<const Stream::Use>{uses.data(), uses.size()});
    Stream::SetJobAsync(false);
    Stream::SetLanternFootprint(nullptr);
}

void Work::Bind(vk::CommandBuffer cmd) {
    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
    for (u32 i = 0; i < buffers.size(); ++i) {
        if (in_game[i] != nullptr) {
            Stream::GameRead(in_game[i], buffers[i].range, buffers[i].buffer, buffers[i].offset);
        }
    }
    small_vector<vk::WriteDescriptorSet, 32> writes;
    const auto write = [&](vk::DescriptorType type) -> vk::WriteDescriptorSet& {
        return writes.emplace_back(vk::WriteDescriptorSet{.dstBinding = static_cast<u32>(writes.size()), .descriptorCount = 1, .descriptorType = type});
    };
    for (const vk::DescriptorBufferInfo& buffer : buffers) {
        write(vk::DescriptorType::eStorageBuffer).pBufferInfo = &buffer;
    }
    for (u32 i = 0; i < images.size(); ++i) {
        write(image_types[i]).pImageInfo = &images[i];
    }
    for (const vk::DescriptorImageInfo& sampler : samplers) {
        write(vk::DescriptorType::eSampler).pImageInfo = &sampler;
    }
    if (!writes.empty()) {
        cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
    }
    cmd.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(inputs), &inputs);
}

void Work::Record(vk::CommandBuffer cmd) {
    StartCounters(cmd, {counters.data(), counters.size()});
    if (Vk::AnyPassListener()) [[unlikely]] {
        Vk::BeforeDispatch(cmd, hash, notes);
    }
    for (const Storage::Memory& result : results) {
        Landings::Begin(cmd, result);
    }
    if (arguments_in_game != nullptr) {
        Stream::GameRead(arguments_in_game, IndirectBytes, arguments, arguments_offset);
    }
    WaitForInputs(cmd);
    Bind(cmd);
    const u32 stamp = Stream::Stamp(cmd);
    if (arguments) {
        cmd.dispatchIndirect(arguments, arguments_offset);
    } else {
        cmd.dispatch(x, y, z);
    }
    for (const auto& [view, name] : dumps) {
        Vkb::DumpView(cmd, view, name);
    }
    if (stamp != ~0u && Stream::Stamp(cmd) == stamp + 1) {
        Vkb::Compute::NoteTimed(shader, hash, stamp, x, y, z, static_cast<bool>(arguments));
    }
}

/// Counters that start at a value get it in front of the dispatch, at its place in the frame
void StartCounters(vk::CommandBuffer cmd, std::span<const Work::CounterStart> counters) {
    for (const Work::CounterStart& counter : counters) {
        Stream::Hazard(cmd, {Stream::BufferUse(Stream::GdsBuffer(), counter.offset, sizeof(u32), true)}, Stream::Agent::Transfer);
        cmd.fillBuffer(Stream::GdsBuffer(), counter.offset, sizeof(u32), counter.value);
    }
}

/// The dispatch as a job of the stream: filled in place, and its memory is used again
struct DispatchJob final : Stream::Job {
    static void* operator new(size_t) { return Stream::JobBlocks<sizeof(DispatchJob)>::Get(); }
    static void operator delete(void* p) { Stream::JobBlocks<sizeof(DispatchJob)>::Put(p); }
    Dispatches::Work dispatch;

    void Run(vk::CommandBuffer cmd) override { dispatch.Record(cmd); }
    /// For the lanes: what it reads and writes. It does not say when it has a result for the game's memory, which begins with the contents from before, wherever those are then
    /// (Landings::Begin), or when our antialiasing, upscaling or frame generation works in front of it: that writes the scene and reads its motion and depth, known only when it is recorded
    bool Says(std::vector<Stream::Use>& out) const override {
        if (!dispatch.results.empty() || dispatch.notes.more_work) {
            return false;
        }
        for (const Dispatches::Work::CounterStart& counter : dispatch.counters) {
            out.push_back(Stream::BufferUse(Stream::GdsBuffer(), counter.offset, sizeof(u32), true));
        }
        out.insert(out.end(), dispatch.uses.begin(), dispatch.uses.end());
        return true;
    }
    [[nodiscard]] u64 Program() const override { return dispatch.hash; }
};

/// Finds what a dispatch has bound and fills its Work
class Finder {
public:
    Finder(const Program& program_, const StageBindings& stage_, u32 groups_x, u64 groups_, bool indirect_, const Turn& turn_, Work& work_)
        : program{program_}, stage{stage_}, turn{turn_}, width{groups_x}, groups{groups_}, indirect{indirect_}, work{work_}, step{Vkb::Device::Instance().StorageMinAlignment()},
          memory(program_.buffers.size()), use(program_.buffers.size(), ~0u) {}

    bool Buffers(Refused& why) {
        for (u32 i = 0; i < program.buffers.size(); ++i) {
            const BufferPlace& place = program.buffers[i];
            why = place.from == From::SharedMemory ? Refused::SharedMemory : Refused::Buffer;
            if (!Buffer(i, place)) {
                return false;
            }
        }
        return true;
    }
    bool Images() {
        for (const ImagePlace& place : program.images) {
            const ViewBinding* bound = place.known ? ViewAt(stage, place.slot) : nullptr;
            vk::ImageView view{};
            vk::Image image{};
            if (bound == nullptr || !Device::Images::Shown(bound->view, place.shape, view, &image)) {
                return false;
            }
            work.images.push_back({{}, view, vk::ImageLayout::eGeneral});
            work.image_types.push_back(place.written ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage);
            work.uses.push_back(Stream::ImageUse(image, place.written));
        }
        return true;
    }
    bool Samplers() {
        if (program.samplers.empty() && Trims::On(Trims::KeepBatch)) {
            return true; // (most dispatches: nobody asks for the settings)
        }
        const Vk::SamplerLook settings = Decisions::Samplers(0); // compute gets the anisotropy setting, never the sharper mips of the scene
        for (const SamplerPlace& place : program.samplers) {
            const SamplerBinding* bound = place.known ? At(stage.samplers, place.slot) : nullptr;
            SamplerDescription description;
            if (bound == nullptr || !Tracker::Resources().Get(bound->sampler.value, description)) {
                return false;
            }
            const Vk::SamplerLook look = Vk::ForSampler(settings, place.compare);
            const vk::Sampler sampler = Device::Samplers::For(description, {.compare = place.compare, .bias_quarters = look.bias_q, .anisotropy = look.aniso});
            if (!sampler) {
                return false;
            }
            work.samplers.push_back({sampler, {}, vk::ImageLayout::eUndefined});
        }
        return true;
    }
    /// The lantern particles: which entries this dispatch changes
    void Particles() {
        if (indirect || !Stream::IsLanternShader(program.hash) || program.buffers.size() < 2 || !BoundAs(0, SlotKind::Constant) || !BoundAs(1, SlotKind::View)) {
            return;
        }
        std::span<const u32> constants = Words(memory[0]);
        // the number of records and the first one as they were written: the memory they went to is slow to read right after
        std::array<u32, Tracker::RecordFirstWord + 1> noted{};
        const BufferBinding* const block = At(stage.constants, program.buffers[0].slot.slot);
        if (Trims::On(Trims::KeepBatch) && constants.size() >= noted.size() && block != nullptr &&
            Vkb::Compute::NotedConstants(block->buffer.value, block->memory.address, noted[Tracker::RecordCountWord], noted[Tracker::RecordFirstWord])) {
            Count(batch_kept);
            if (Trims::On(Trims::FlatCheck) && (noted[Tracker::RecordCountWord] != constants[Tracker::RecordCountWord] || noted[Tracker::RecordFirstWord] != constants[Tracker::RecordFirstWord])) {
                Count(batch_different);
            }
            constants = noted;
        } else {
            Count(batch_read);
        }
        const Tracker::ParticleWrites writes = Tracker::ParticleWritesOf(constants, Words(memory[1]));
        work.particles = {.known = writes.known, .record_begin = writes.first, .record_end = writes.end, .slot_count = writes.slot_count, .slots = writes.slots};
    }
    /// A feather or grass program corrected for frame rates above 30: this frame's factor
    void Rate() {
        if (program.rate == nullptr) {
            return;
        }
        const BufferBinding* bound = At(stage.constants, SimulationRate::ConstantsSlot);
        const MemoryRange block = bound != nullptr ? bound->memory : MemoryRange{};
        work.inputs.x_scale = program.rate->kind == Core::Program::RateRules::Kind::Grass ? SimulationRate::ForGrass(block.address, block.bytes)
                                                                                          : SimulationRate::ForFeathers(program.rate->number, block.address, block.bytes);
    }
    /// A written buffer counts as written only where this dispatch can write, when the shader proves that. In doubt it stays the whole range: too small would lose a wait.
    void Narrow() {
        const auto constant = [&](u32 binding, u32 index, u64& value) {
            const std::span<const u32> words = binding < memory.size() ? Words(memory[binding]) : std::span<const u32>{};
            if (index >= words.size()) {
                return false;
            }
            value = words[index];
            return true;
        };
        for (u32 i = 0; i < program.windows.size() && i < use.size(); ++i) {
            if (!program.windows[i].valid || use[i] == ~0u) {
                continue;
            }
            Stream::Use& range = work.uses[use[i]];
            u64 low = 0, high = 0;
            if ((range.begin & 3) != 0 || range.end == ~0ull ||
                !Core::Program::WriteWindow::Evaluate(program.windows[i], program.group_width, indirect ? 0u : width, constant, low, high)) {
                Count(ranges_whole);
                continue;
            }
            const u64 bytes = range.end - range.begin, end = std::min(high * 4, bytes), begin = std::min(low * 4, end);
            range.end = range.begin + end;
            range.begin += begin;
            Count(ranges_narrowed);
        }
    }

private:
    static std::span<const u32> Words(const MemoryRange& range) {
        return range.address != 0 ? std::span{reinterpret_cast<const u32*>(range.address), range.bytes / sizeof(u32)} : std::span<const u32>{};
    }
    [[nodiscard]] bool BoundAs(u32 index, SlotKind kind) const {
        return program.buffers[index].from == From::Slot && program.buffers[index].slot.kind == kind;
    }

    bool Buffer(u32 index, const BufferPlace& place) {
        Storage::Memory found;
        switch (place.from) {
        case From::Slot:
            return place.slot.kind == SlotKind::Constant ? Constants(index, place) : View(index, place);
        case From::Shader:
            return place.constants.bytes != 0 && Device::Buffers::Find(place.constants, found) && Bind(index, place, place.constants, found);
        case From::Counters:
            work.buffers.push_back({Stream::GdsBuffer(), 0, WholeBuffer});
            work.in_game.push_back(nullptr);
            work.uses.push_back(Stream::BufferUse(Stream::GdsBuffer(), 0, WholeBuffer, place.written));
            return true;
        case From::UserWords:
            Copy(stage.user_words.data(), stage.user_words.size_bytes(), std::max<u64>(stage.user_words.size_bytes(), 16));
            return true;
        case From::SharedMemory: {
            const u64 bytes = program.shared_bytes * groups;
            if (bytes == 0 || bytes > MostSharedMemory) {
                return false; // also an indirect dispatch: how many groups it runs is not known here
            }
            Copy(nullptr, 0, bytes);
            return true;
        }
        case From::Empty: // only draws have one
        case From::Nowhere: break;
        }
        return false;
    }
    /// Constants are read where the game put them for this frame; anywhere else the game may write the next values before the card reads these, so they are copied now
    bool Constants(u32 index, const BufferPlace& place) {
        const BufferBinding* bound = At(stage.constants, place.slot.slot);
        if (bound == nullptr || bound->memory.address == 0 || bound->memory.bytes == 0) {
            return false;
        }
        Storage::Memory found;
        if (CardMemory::InRing(bound->memory.address, bound->memory.bytes, found)) {
            return Bind(index, place, bound->memory, found);
        }
        if (!place.written && bound->memory.bytes <= CardMemory::MostCopiedConstants) {
            Copy(reinterpret_cast<const void*>(bound->memory.address), bound->memory.bytes, bound->memory.bytes);
            memory[index] = bound->memory;
            Count(constants_copied);
            return true;
        }
        return Device::Buffers::Find(bound->memory, found) && Bind(index, place, bound->memory, found);
    }
    bool View(u32 index, const BufferPlace& place) {
        const ViewBinding* bound = ViewAt(stage, place.slot);
        Storage::Memory found;
        return bound != nullptr && bound->memory.bytes != 0 &&
               Device::Buffers::Find({bound->buffer.value, bound->buffer.value, bound->memory}, bound->offset, bound->size, found) &&
               Bind(index, place, {bound->memory.address + bound->offset, bound->size}, found);
    }
    /// The card binds only multiples of its own step; the shader adds the rest
    bool Bind(u32 index, const BufferPlace& place, const MemoryRange& range, Storage::Memory found) {
        if (place.written && (!found.own || found.passing)) {
            if (!Storage::OutputOf(range, true, found)) {
                return false;
            }
            work.results.push_back(found);
        }
        OwnScratch(range, found);
        const u64 rest = found.offset & (step - 1);
        memory[index] = range;
        work.inputs.buffer_offsets[index] = static_cast<u8>(rest);
        work.buffers.push_back({found.buffer, found.offset - rest, range.bytes + rest});
        work.in_game.push_back(found.own ? nullptr : found.game - rest);
        if (found.own) {
            use[index] = static_cast<u32>(work.uses.size());
            work.uses.push_back(Stream::BufferUse(found.buffer, found.offset, range.bytes, place.written));
        }
        return true;
    }
    /// The normals of every body go through one scratch buffer of the game's (TurnOf): each body gets one of ours instead
    void OwnScratch(const MemoryRange& range, Storage::Memory& found) const {
        if (turn.normals != 0 && range.address == turn.normals && found.own && !found.passing && found.offset == 0) {
            if (const vk::Buffer own = Stream::NormalsScratch(turn.body, range.bytes); own) {
                found.buffer = own;
            }
        }
    }
    /// `size` bytes of this frame's own memory, beginning with `bytes` of `data` and zero after that
    void Copy(const void* data, u64 bytes, u64 size) {
        const Stream::Slice slice = Stream::HostRing(size, step);
        if (bytes != 0) {
            std::memcpy(slice.data, data, bytes);
        }
        std::memset(static_cast<u8*>(slice.data) + bytes, 0, size - bytes);
        work.buffers.push_back({slice.buffer, slice.offset, size});
        work.in_game.push_back(nullptr);
    }

    const Program& program;
    const StageBindings& stage;
    const Turn& turn;
    u32 width;
    u64 groups; ///< zero for an indirect dispatch
    bool indirect;
    Work& work;
    u64 step;
    small_vector<MemoryRange, 16> memory; ///< per buffer: the game's memory it shows
    small_vector<u32, 16> use;            ///< per buffer: its entry in `uses`
};

} // namespace

void OnlyCounters(const DispatchState& state) {
    small_vector<Work::CounterStart, 4> counters;
    std::vector<Stream::Use> uses;
    for (const ViewBinding& view : state.compute.write_views) {
        if (view.counter_start != ~0u) {
            counters.push_back({view.counter * u64{sizeof(u32)}, view.counter_start});
            uses.push_back(Stream::BufferUse(Stream::GdsBuffer(), counters.back().offset, sizeof(u32), true));
            Count(counter_starts);
        }
    }
    if (!counters.empty()) {
        Stream::DeferSaid(Stream::Work::Dispatch, std::move(uses), [counters = std::move(counters)](vk::CommandBuffer cmd) { StartCounters(cmd, {counters.data(), counters.size()}); });
    }
}

Turn TurnOf(const Program& program, const StageBindings& stage) {
    // Clear, sum up, normalize: with waves on a side lane the bodies need not wait for each other when each has a scratch buffer of its own
    constexpr u64 ClearNormal = 0x48ff2aab, CalculateNormal = 0x9a6cbac7, NormalizeNormal = 0xf9a5a832;
    static std::mutex mutex;
    static Turn now;
    if (program.hash != ClearNormal && program.hash != CalculateNormal && program.hash != NormalizeNormal) {
        return {};
    }
    const std::scoped_lock lock{mutex};
    if (program.hash == ClearNormal) {
        const bool ours = TestDelay::CardLanes() && TestDelay::CardWaves() && !stage.write_views.empty();
        now = {.normals = ours ? stage.write_views[0].memory.address + stage.write_views[0].offset : 0, .body = now.body + 1};
    }
    return now;
}

bool StaysOnCard(const Program& program, const StageBindings& stage) {
    return std::ranges::all_of(program.buffers, [&](const BufferPlace& place) {
        if (!place.written || place.from != From::Slot) {
            return true;
        }
        const ViewBinding* const bound = place.slot.kind == SlotKind::Constant ? nullptr : ViewAt(stage, place.slot);
        Storage::Memory found;
        return bound != nullptr && bound->memory.bytes != 0 && Device::Buffers::Find({bound->buffer.value, bound->buffer.value, bound->memory}, bound->offset, bound->size, found) &&
               found.own && !found.passing;
    });
}

Result Run(const Program& program, const DispatchState& state, const DispatchArguments& arguments, const Turn& turn) {
    const auto Refuse = [&](Refused why) {
        if (program.async) {
            OnlyCounters(state); // (the device context keeps its start values for the next dispatch)
        }
        return Dispatches::Refuse(why);
    };
    if (program.arrays) {
        return Refuse(Refused::Arrays);
    }
    const bool indirect = arguments.is_indirect;
    auto job = std::make_unique<DispatchJob>();
    Work& work = job->dispatch;
    work.pipeline = program.pipeline, work.layout = program.layout, work.hash = program.hash, work.shader = state.compute.shader.value, work.async = program.async;
    work.x = arguments.x, work.y = arguments.y, work.z = arguments.z;
    if (program.wide_groups != 0 && !indirect && work.x == 1 && work.y == 1 && work.z == 1) {
        work.x = program.wide_groups;
        Count(wide_dispatches);
    }
    if (!indirect && arguments.x == 1 && arguments.y == 1 && arguments.z == 1) {
        if (const vk::Pipeline fewer = Vkb::Compute::FewerFeathers(state.program.value); fewer) {
            work.pipeline = fewer, work.x = 1; // the one group the game asks for: the feathers keep the game's order
        }
    }
    TlgSettings::LeafAoLive(work.inputs.x_offset, work.inputs.y_offset);

    Finder finder{program, state.compute, work.x, indirect ? 0 : u64{work.x} * work.y * work.z, indirect, turn, work};
    if (Refused why{}; !finder.Buffers(why)) {
        return Refuse(why);
    }
    finder.Particles();
    finder.Rate();
    if (NarrowWrites()) {
        finder.Narrow();
    }
    if (!finder.Images()) {
        return Refuse(Refused::Image);
    }
    if (!finder.Samplers()) {
        return Refuse(Refused::Sampler);
    }
    if (indirect) {
        const MemoryRange range{arguments.indirect.memory.address + arguments.indirect.offset, IndirectBytes};
        Storage::Memory found;
        if (!Buffers::Find(range, found) || (found.offset & 3) != 0) {
            return Refuse(Refused::Arguments);
        }
        work.arguments = found.buffer, work.arguments_offset = found.offset;
        if (found.own) {
            work.uses.push_back(Stream::BufferUse(found.buffer, found.offset, IndirectBytes, false));
        } else {
            work.arguments_in_game = found.game;
        }
        Count(recorded_indirect);
    }
    for (const ViewBinding& view : state.compute.write_views) {
        if (view.counter_start != ~0u) {
            work.counters.push_back({view.counter * u64{sizeof(u32)}, view.counter_start});
            Count(counter_starts);
        }
    }
    if (Vk::AnyPassListener()) [[unlikely]] {
        Vk::QueueDispatch(program.hash, work.notes);
    }
    if (program.hash == Vk::CombineCs && Vk::Scene().On()) [[unlikely]] {
        Tracing::NoteCombine(state); // the scene as the game drew it, before the antialiasing writes over it
    }
    work.dumps = Vkb::Compute::FrameDumpViews(state);
    const u32 x = work.x, y = work.y, z = work.z;
    job->work = Stream::Work::Dispatch;
    Stream::Enqueue(std::move(job)); // (`work` is gone)

    Count(recorded);
    if (program.async) {
        Count(recorded_async);
    }
    Vkb::Census::Work(program.async ? 2 : 1, program.hash, x, y, z);
    if (Marker::Enabled()) { // the debugger's table of the frame's work: the groups stand where a draw has its counts
        Marker::NoteRow({.vs_hash = program.hash,
                         .frame = static_cast<u32>(DebugServer::PresentCount()),
                         .count = x,
                         .instances = y,
                         .kind = static_cast<u8>(indirect ? 3 : 2),
                         .draw_class = 3,
                         .flags = static_cast<u8>(2 | (program.async ? 4 : 0))});
    }
    return Result::Done;
}

nlohmann::json Refusals() {
    constexpr const char* names[] = {"image_arrays", "buffer", "image", "sampler", "shared_memory", "arguments"};
    static_assert(std::size(names) == static_cast<u32>(Refused::Count));
    nlohmann::json out = nlohmann::json::object();
    for (u32 i = 0; i < std::size(names); ++i) {
        out[names[i]] = refused[i].load(std::memory_order_relaxed);
    }
    return out;
}

void Publish() {
    nlohmann::json report{{"recorded", recorded.load()}, {"async", recorded_async.load()}, {"indirect", recorded_indirect.load()}, {"counter_starts", counter_starts.load()},
                          {"split_loops", wide_dispatches.load()}, {"constants_copied", constants_copied.load()},
                          {"particle_batch", {{"kept", batch_kept.load()}, {"read_back", batch_read.load()}, {"different", batch_different.load()}}},
                          {"writes_narrowed", ranges_narrowed.load()}, {"writes_kept_whole", ranges_whole.load()}};
    report["thread"] = DispatchThread::Report();
    nlohmann::json& reasons = report["refused"] = nlohmann::json::object();
    // Held in a variable: a range-for over items() of a temporary reads freed memory with compilers
    // that do not keep the temporary alive for the loop (GCC 14; hung or crashed replay-test on Linux).
    const nlohmann::json refusals = Refusals();
    for (const auto& [name, n] : refusals.items()) {
        if (n != 0) {
            reasons[name] = n;
        }
    }
    DebugServer::Publish("device_dispatch", std::move(report));
}

} // namespace Core::Device::Dispatches
