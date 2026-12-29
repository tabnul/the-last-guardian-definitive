// SPDX-License-Identifier: GPL-2.0-or-later
// The recorder of one frame. What is in the file, and what is not: tools/replay/README.md.
//
// Every call is written down right after the device took it. In front of it go the things it needs and the file does not have yet: the descriptions of its objects, the contents of its
// textures and buffers. What only the card knows is copied by a job in the stream, right in front of the call's own work, so it is what that work finds. What is in the game's memory
// may still change until the game submits, and the card reads it after that: such memory is read at the submit, and stands in the file where it was first asked for.
#include "arico/vk/vk_trace.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <numeric>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <fmt/format.h>

#include "arico/device/device.h"
#include "arico/device/native_a18_phantom.h"
#include "arico/diag/switch_reader.h"
#include "arico/diag/trace_calls.h"
#include "arico/diag/trace_file.h"
#include "arico/tracker/native_vkb.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/tracker/resource_table.h"
#include "arico/vk/vk_buffers.h"
#include "arico/vk/vk_card.h"
#include "arico/vk/vk_card_memory.h"
#include "arico/vk/vk_context.h"
#include "arico/vk/vk_decisions.h"
#include "arico/vk/vk_fixed_state.h"
#include "arico/vk/vk_images.h"
#include "arico/vk/vk_programs.h"
#include "arico/vk/vk_retire.h"
#include "arico/vk/vk_texture_formats.h"
#include "arico/vk/vk_trace_recipe.h"
#include "base/log.h"

extern "C" int runtime_memory_read_backing(uintptr_t address, void* data, uint64_t size);
extern "C" int runtime_memory_region(uintptr_t address, uintptr_t* start, uintptr_t* end, int* mapped);

namespace Core::Device::Tracing {

u64 WantedFrame() {
    static const u64 wanted = Core::Diag::U64("TLG_TRACE_FRAME", 0);
    return wanted;
}

namespace {

namespace Stream = Core::Vkb::Stream;
using Trace::Block;
using Trace::ObjectKind;
using Bytes = std::vector<u8>;

/// Parts of the game's memory, without overlaps
class Ranges {
public:
    void Add(const MemoryRange& r) {
        if (r.bytes == 0) {
            return;
        }
        u64 begin = r.address, end = r.address + r.bytes;
        auto i = parts.upper_bound(begin);
        if (i != parts.begin() && std::prev(i)->second >= begin) {
            --i;
        }
        while (i != parts.end() && i->first <= end) {
            begin = std::min(begin, i->first), end = std::max(end, i->second);
            i = parts.erase(i);
        }
        parts.emplace(begin, end);
    }
    /// What of `r` is not in here
    [[nodiscard]] std::vector<MemoryRange> Missing(const MemoryRange& r) const {
        std::vector<MemoryRange> out;
        u64 at = r.address;
        const u64 end = r.address + r.bytes;
        auto i = parts.upper_bound(at);
        if (i != parts.begin()) {
            --i;
        }
        for (; i != parts.end() && i->first < end && at < end; ++i) {
            if (i->second <= at) {
                continue;
            }
            if (i->first > at) {
                out.push_back({at, i->first - at});
            }
            at = i->second;
        }
        if (at < end) {
            out.push_back({at, end - at});
        }
        return out;
    }
    [[nodiscard]] bool Meets(const MemoryRange& r) const {
        const auto i = parts.lower_bound(r.address + r.bytes);
        return r.bytes != 0 && i != parts.begin() && std::prev(i)->second > r.address;
    }
    void Clear() { parts.clear(); }

private:
    std::map<u64, u64> parts; // begin, end
};

/// A copy the card makes for us, in memory we can read
struct Grab {
    VkBuffer buffer{};
    VmaAllocation allocation{};
    const u8* data{};
    u64 bytes{};
    std::atomic<u64> value{~0ull}; ///< the submission it goes with; ~0: not recorded yet

    ~Grab() {
        if (buffer != nullptr) {
            Retire::Later(vk::Buffer{buffer}, allocation);
        }
    }
};

struct Item {
    Block kind{};
    Bytes head;
    std::shared_ptr<const Bytes> memory;                       ///< after the head: contents read from the game's memory...
    std::vector<std::pair<u64, std::shared_ptr<Grab>>> copies; ///< ...and, laid over them, what the card copied for us (offset, copy)
    MemoryRange range;                                         ///< of a Memory block
};

/// Reads the game's memory; false: a part of it could not be read (it is zero then)
bool ReadGame(u64 address, u64 bytes, u8* out) {
    if (Storage::Memory ring; CardMemory::InRing(address, bytes, ring)) {
        std::memcpy(out, reinterpret_cast<const void*>(address), bytes);
        return true;
    }
    if (u64 base = 0, size = 0; Core::A18::ArenaRange(base, size) && address >= base && address + bytes <= base + size) { // ours, not the game's: a plain copy
        std::memcpy(out, reinterpret_cast<const void*>(address), bytes);
        return true;
    }
    bool whole = true;
    while (bytes != 0) {
        uintptr_t start = 0, end = 0;
        int mapped = 0;
        if (!runtime_memory_region(address, &start, &end, &mapped)) {
            mapped = 0, end = address + bytes;
        }
        const u64 count = std::min<u64>(bytes, end - address);
        if (mapped == 0) {
            std::memset(out, 0, count);
            whole = false;
        } else if (!runtime_memory_read_backing(address, out, count)) {
            std::memcpy(out, reinterpret_cast<const void*>(address), count);
        }
        address += count, out += count, bytes -= count;
    }
    return whole;
}

class Tape final : public Interface, public Programs::Source {
public:
    explicit Tape(Interface& next_) : next{next_} {}

    // ---- objects: described when a recorded call needs them, not when they are made
#define TLG_CREATE(name, type)                                                                                                                                                 \
    Result name(const type& d) override {                                                                                                                                      \
        if (!On()) [[likely]] {                                                                                                                                                \
            return next.name(d);                                                                                                                                               \
        }                                                                                                                                                                      \
        const std::scoped_lock lock{mutex};                                                                                                                                    \
        described.erase(d.id.value);                                                                                                                                           \
        return next.name(d);                                                                                                                                                   \
    }
    TLG_CREATE(CreateBuffer, BufferDescription)
    TLG_CREATE(CreateView, ViewDescription)
    TLG_CREATE(CreateSampler, SamplerDescription)
    TLG_CREATE(CreateBlendState, BlendDescription)
    TLG_CREATE(CreateRasterizerState, RasterizerDescription)
    TLG_CREATE(CreateDepthStencilState, DepthStencilDescription)
    TLG_CREATE(CreateVertexLayout, VertexLayoutDescription)
    TLG_CREATE(CreateShader, ShaderDescription)
#undef TLG_CREATE
    Result CreateTexture(const TextureDescription& d) override {
        if (!On()) [[likely]] {
            return next.CreateTexture(d);
        }
        const std::scoped_lock lock{mutex};
        described.erase(d.id.value), filled.erase(d.id.value);
        return next.CreateTexture(d);
    }
    Result Destroy(u64 id) override {
        if (!On()) [[likely]] {
            return next.Destroy(id);
        }
        const std::scoped_lock lock{mutex};
        const Result result = next.Destroy(id);
        if (On() && described.erase(id) != 0) {
            filled.erase(id);
            Keep<Call::Destroy>(result, {id});
        }
        return result;
    }

    // ---- contents
    Result MapBuffer(const BufferMap& map) override { return next.MapBuffer(map); }
    Result UnmapBuffer(const MemoryRange& memory) override {
        return Wrote(memory, reinterpret_cast<const u8*>(memory.address), true, [&] { return next.UnmapBuffer(memory); },
                     [&](Result r) { Keep<Call::UnmapBuffer>(r, {memory}); });
    }
    Result WriteBuffer(const BufferWrite& write) override {
        return Wrote(write.memory, nullptr, true, [&] { return next.WriteBuffer(write); }, [&](Result r) { Keep<Call::WriteBuffer>(r, {write}); });
    }
    Result UpdateTexture(TextureId texture, u32 subresource) override {
        return Refilled(texture, [&] { return next.UpdateTexture(texture, subresource); });
    }
    Result WriteTexture(TextureId texture, u32 subresource, const TextureData& data) override {
        return Refilled(texture, [&] { return next.WriteTexture(texture, subresource, data); });
    }
    // (these two answer the processor and may wait for the card: never under the lock)
    Result ReadTexture(TextureId texture, u32 subresource, u8* out, u32 row_bytes, u32 slice_bytes) override {
        return next.ReadTexture(texture, subresource, out, row_bytes, slice_bytes);
    }
    Result PrepareReadback(TextureId texture, u32 subresource) override { return next.PrepareReadback(texture, subresource); }
    Result ShareBuffer(BufferId buffer) override {
        if (!On()) [[likely]] {
            return next.ShareBuffer(buffer);
        }
        const std::scoped_lock lock{mutex};
        const Result result = next.ShareBuffer(buffer);
        if (On() && described.contains(buffer.value)) {
            Keep<Call::ShareBuffer>(result, {buffer});
        }
        return result;
    }
    Result LoadMemory(const MemoryRange& memory, bool texture_file, const u8* data) override {
        if (!On()) [[likely]] {
            return next.LoadMemory(memory, texture_file, data);
        }
        const std::scoped_lock lock{mutex};
        for (const Images::Facts& texture : Images::FilledFrom(memory)) {
            filled.erase(texture.id.value);
        }
        // (for buffers a file read is a write like any other; the replay gets it as one)
        return Wrote(memory, data, data == nullptr, [&] { return next.LoadMemory(memory, texture_file, data); },
                     [&](Result r) { Keep<Call::WriteBuffer>(r, {{.memory = memory, .writer = Writer::Loader}}); });
    }
    Result MoveTexture(QueueId queue, TextureId to, TextureId from, u32 first_mip) override {
        return Refilled(to, [&] { return next.MoveTexture(queue, to, from, first_mip); });
    }
    Result MoveRange(u64 destination, u64 source, u64 bytes) override {
        if (!On()) [[likely]] {
            return next.MoveRange(destination, source, bytes);
        }
        const std::scoped_lock lock{mutex};
        const bool ours = On() && bytes != 0 && known.Meets({destination, bytes});
        std::shared_ptr<const Bytes> before = ours ? Contents({source, bytes}) : nullptr; // (they may overlap)
        const Result result = next.MoveRange(destination, source, bytes);
        if (ours && result == Result::Done) {
            AddMemory({source, bytes}, std::move(before));
            Keep<Call::MoveRange>(result, {destination, source, bytes});
        }
        return result;
    }

    // ---- work
    Result ClearColor(QueueId queue, ViewId view, const std::array<float, 4>& color) override {
        return Work<Call::ClearColor>({queue, view, color}, [&] { NeedView(queue, view, true); }, [&] { return next.ClearColor(queue, view, color); });
    }
    Result ClearDepthStencil(QueueId queue, ViewId view, bool depth, bool stencil, float depth_value, u8 stencil_value) override {
        return Work<Call::ClearDepthStencil>({queue, view, depth, stencil, depth_value, stencil_value}, [&] { NeedView(queue, view, true); },
                                             [&] { return next.ClearDepthStencil(queue, view, depth, stencil, depth_value, stencil_value); });
    }
    Result FillRange(QueueId queue, const MemoryRange& destination, u32 value) override {
        return Work<Call::FillRange>({queue, destination, value}, [&] { NeedWritten(queue, destination); }, [&] { return next.FillRange(queue, destination, value); });
    }
    Result FillPattern(QueueId queue, const MemoryRange& destination, const MemoryRange& pattern) override {
        return Work<Call::FillPattern>({queue, destination, pattern}, [&] { NeedMemory(queue, pattern), NeedWritten(queue, destination); },
                                       [&] { return next.FillPattern(queue, destination, pattern); });
    }
    Result CopyRange(QueueId queue, u64 destination, const MemoryRange& source) override {
        return Work<Call::CopyRange>({queue, destination, source}, [&] { NeedMemory(queue, source), NeedWritten(queue, {destination, source.bytes}); },
                                     [&] { return next.CopyRange(queue, destination, source); });
    }
    Result CopySubresource(QueueId queue, TextureId destination, u32 destination_subresource, TextureId source, u32 source_subresource) override {
        return Work<Call::CopySubresource>({queue, destination, destination_subresource, source, source_subresource},
                                           [&] { NeedTexture(queue, source), NeedTexture(queue, destination, true); },
                                           [&] { return next.CopySubresource(queue, destination, destination_subresource, source, source_subresource); });
    }
    Result CopyTexture(QueueId queue, TextureId destination, TextureId source) override {
        return Work<Call::CopyTexture>({queue, destination, source}, [&] { NeedTexture(queue, source), NeedTexture(queue, destination, true); },
                                       [&] { return next.CopyTexture(queue, destination, source); });
    }
    Result CopyTextureLayer(QueueId queue, TextureId destination, u32 destination_layer, TextureId source, u32 source_layer, u32 mip) override {
        return Work<Call::CopyTextureLayer>({queue, destination, destination_layer, source, source_layer, mip},
                                            [&] { NeedTexture(queue, source), NeedTexture(queue, destination, true); },
                                            [&] { return next.CopyTextureLayer(queue, destination, destination_layer, source, source_layer, mip); });
    }
    Result CopyCounter(QueueId queue, u64 destination, u32 counter) override {
        return Work<Call::CopyCounter>({queue, destination, counter}, [&] { NeedWritten(queue, {destination, sizeof(u32)}); },
                                       [&] { return next.CopyCounter(queue, destination, counter); });
    }
    Result Draw(QueueId queue, const DrawState& state, const DrawArguments& arguments) override {
        if (!On()) [[likely]] {
            return next.Draw(queue, state, arguments);
        }
        const std::scoped_lock lock{mutex};
        if (On()) {
            NeedStage(queue, state.vertex), NeedStage(queue, state.pixel);
            for (const BufferBinding& b : state.vertex_buffers) {
                NeedBuffer(queue, b.buffer), NeedMemory(queue, b.memory);
            }
            if (arguments.kind != DrawKind::Auto) {
                NeedBuffer(queue, state.index_buffer.buffer), NeedMemory(queue, state.index_buffer.memory);
            }
            if (arguments.kind == DrawKind::IndexedIndirect) {
                NeedBuffer(queue, arguments.indirect.buffer), NeedMemory(queue, arguments.indirect.memory);
            }
            for (const ViewId target : state.targets) {
                NeedView(queue, target, true);
            }
            NeedView(queue, state.depth_target, true);
            NeedState<BlendDescription>(ObjectKind::Blend, state.blend.value);
            NeedState<RasterizerDescription>(ObjectKind::Rasterizer, state.rasterizer.value);
            NeedState<DepthStencilDescription>(ObjectKind::DepthStencil, state.depth_stencil.value);
            NeedLayout(state.vertex_layout);
        }
        program = 0, working_queue = queue, Decisions::noted = {};
        const Result result = next.Draw(queue, state, arguments);
        if (On() && Taken(result) && state.program.state != 0) {
            Trace::Arguments<Call::Draw> kept{queue, state, arguments, {reinterpret_cast<const u8*>(state.program.state), sizeof(VkbVulkan::FixedState)}};
            kept.state.program = {.value = program};
            KeepLook();
            Keep<Call::Draw>(result, kept);
        }
        return result;
    }
    Result Dispatch(QueueId queue, const DispatchState& state, const DispatchArguments& arguments) override {
        if (!On()) [[likely]] {
            return next.Dispatch(queue, state, arguments);
        }
        const std::scoped_lock lock{mutex};
        if (On()) {
            NeedStage(queue, state.compute);
            if (arguments.is_indirect) {
                NeedBuffer(queue, arguments.indirect.buffer), NeedMemory(queue, arguments.indirect.memory);
            }
        }
        program = 0, working_queue = queue, Decisions::noted = {};
        const Result result = next.Dispatch(queue, state, arguments);
        for (const TextureId scene : std::exchange(smoothed, {})) {
            if (Item item; On() && CopyOf(queue, scene, item, true)) {
                item.kind = Block::Smoothed;
                items.push_back(std::move(item));
            }
        }
        if (On() && Taken(result)) {
            Trace::Arguments<Call::Dispatch> kept{queue, state, arguments};
            kept.state.program = {.value = program};
            KeepLook();
            Keep<Call::Dispatch>(result, kept);
        }
        return result;
    }
    Result BeginOcclusionQuery(QueueId queue, u64 result) override {
        return Work<Call::BeginOcclusionQuery>({queue, result}, [] {}, [&] { return next.BeginOcclusionQuery(queue, result); });
    }
    Result EndOcclusionQuery(QueueId queue, u64 result) override {
        return Work<Call::EndOcclusionQuery>({queue, result}, [] {}, [&] { return next.EndOcclusionQuery(queue, result); });
    }
    u64 BeginLabelUnit(u64 label) override {
        if (!On()) [[likely]] {
            return next.BeginLabelUnit(label);
        }
        const std::scoped_lock lock{mutex};
        const u64 unit = next.BeginLabelUnit(label);
        if (On()) {
            Keep<Call::BeginLabelUnit>(Result::Done, {label, unit});
        }
        return unit;
    }
    Result Signal(QueueId queue, const NativeSync::Fence& fence, u64 unit) override {
        return Work<Call::Signal>({queue, fence, unit}, [&] { CardWrites({fence.address, Trace::SignalBytes(fence)}); }, [&] { return next.Signal(queue, fence, unit); });
    }
    Result WriteLabel(QueueId queue, u64 label, std::span<const u32> words, u64 unit) override {
        return Work<Call::WriteLabel>({queue, label, words, unit}, [&] { CardWrites({label, words.size_bytes()}); }, [&] { return next.WriteLabel(queue, label, words, unit); });
    }
    Result Wait(QueueId queue, u64 label) override {
        return Work<Call::Wait>({queue, label}, [] {}, [&] { return next.Wait(queue, label); });
    }
    Result CopyDma(QueueId queue, const NativeSync::DmaCopy& copy) override {
        using Kind = NativeSync::DmaCopy::Kind;
        const auto need = [&] {
            if (copy.kind == Kind::MemoryToGds || copy.kind == Kind::MemoryToMemory) {
                NeedMemory(queue, {copy.source, copy.bytes});
            }
            if (copy.kind == Kind::FillGuest || copy.kind == Kind::GdsToMemory || copy.kind == Kind::MemoryToMemory) {
                NeedWritten(queue, {copy.destination, copy.bytes});
            }
        };
        return Work<Call::CopyDma>({queue, copy}, need, [&] { return next.CopyDma(queue, copy); });
    }
    // These two wait for the card, and the card may wait for another queue's thread, which may be waiting for our lock: so without it.
    Result Submit(QueueId queue, u32 pipe) override {
        if (On()) [[unlikely]] {
            const std::scoped_lock lock{mutex};
            if (On()) {
                ReadWaiting(queue.value);
                Keep<Call::Submit>(Result::Done, {queue, pipe});
            }
        }
        return next.Submit(queue, pipe);
    }
    Result Present(const NativeFlip::Request& request) override {
        if (On()) {
            const std::scoped_lock lock{mutex};
            Finish(request);
        }
        const Result result = next.Present(request);
        const u64 now = ++presents;
        if (state.load(std::memory_order_relaxed) == State::Before && now == WantedFrame()) {
            Start();
        } else if (state.load(std::memory_order_relaxed) == State::Writing) {
            WriteWhenDone(now);
        }
        return result;
    }

    // ---- the programs the draw path picks (on the thread that is inside next.Draw or next.Dispatch: under the lock when recording)
    const Draws::Program* Draw(ProgramId id, Programs::DrawStore store) override {
        const Draws::Program* const p = store(id);
        if (On() && p != nullptr) {
            NoteProgram(p, p->pipeline);
        }
        return p;
    }
    const Draws::Program* Row(ProgramId id, Programs::DrawStore store) override { return On() ? nullptr : store(id); }
    const Dispatches::Program* Dispatch(ProgramId id, Programs::DispatchStore store) override {
        const Dispatches::Program* const p = store(id);
        if (On() && p != nullptr) {
            NoteProgram(p, p->pipeline);
        }
        return p;
    }

    /// Which of the pictures the dispatch reads is the scene, the antialiasing knows only later: it is the largest one in the scene's format
    void Combine(const DispatchState& state) {
        if (!On()) {
            return;
        }
        const std::scoped_lock lock{mutex};
        smoothed.clear();
        u64 largest = 0;
        for (const ViewBinding& b : state.compute.views) {
            ViewDescription view;
            Images::Facts facts;
            if (b.ended || !Tracker::Resources().Get(b.view.value, view) || !view.texture || !Images::Of(view.texture, facts) ||
                facts.texture.format != vk::Format::eB10G11R11UfloatPack32) {
                continue;
            }
            const u64 texels = u64{facts.texture.shape.width} * facts.texture.shape.height;
            if (texels > largest) {
                smoothed.clear(), largest = texels;
            }
            if (texels == largest && std::ranges::find(smoothed, view.texture) == smoothed.end()) {
                smoothed.push_back(view.texture);
            }
        }
        for (const TextureId scene : smoothed) {
            if (Item item; CopyOf(working_queue, scene, item, true)) {
                item.kind = Block::Scene;
                items.push_back(std::move(item));
            }
        }
    }
    void Shown(TextureId texture) {
        if (state.load(std::memory_order_relaxed) == State::Before) {
            const std::scoped_lock lock{mutex};
            shown.insert(texture.value);
        }
    }

private:
    enum class State : u8 { Before, Recording, Writing, Over };

    [[nodiscard]] bool On() const { return state.load(std::memory_order_acquire) == State::Recording; }
    [[nodiscard]] static bool Taken(Result result) { return result == Result::Done; }

    template <Call call>
    void Keep(Result result, const Trace::Arguments<call>& arguments) {
        items.push_back({.kind = Block::Call, .head = Trace::PackCall<call>(result, arguments)});
        ++calls;
    }
    /// A call that makes work: `need` first, then the call itself; written down when the device took it
    template <Call call, class Need, class Run>
    Result Work(const Trace::Arguments<call>& arguments, Need&& need, Run&& run) {
        if (!On()) [[likely]] {
            return run();
        }
        const std::scoped_lock lock{mutex};
        if (On()) {
            need();
        }
        const Result result = run();
        if (On() && Taken(result)) {
            Keep<call>(result, arguments);
        }
        return result;
    }
    /// The processor wrote `memory`. It counts when the file has a part of it: then its contents at this moment go with the call.
    template <class Run, class KeepCall>
    Result Wrote(const MemoryRange& memory, const u8* data, bool from_game, Run&& run, KeepCall&& keep) {
        if (!On()) [[likely]] {
            return run();
        }
        const std::scoped_lock lock{mutex};
        const bool ours = On() && memory.bytes != 0 && known.Meets(memory);
        std::shared_ptr<const Bytes> contents;
        if (ours) {
            contents = from_game ? Contents(memory) : std::make_shared<const Bytes>(data, data + memory.bytes);
        }
        const Result result = run();
        if (ours) {
            AddMemory(memory, std::move(contents));
            keep(result);
        }
        return result;
    }
    /// A texture gets contents by a call the replay does not make: they are copied anew before its next use
    template <class Run>
    Result Refilled(TextureId texture, Run&& run) {
        if (!On()) [[likely]] {
            return run();
        }
        const std::scoped_lock lock{mutex};
        filled.erase(texture.value);
        return run();
    }

    /// Only when it is not what the replay goes on with already
    void KeepLook() {
        const Decisions::Look& now = Decisions::noted;
        if (now == look) {
            return;
        }
        look = now;
        Trace::Pack out;
        out.Raw(now.bias_quarters), out.Raw(now.anisotropy), out.Raw(u32{now.jittered}), out.Raw(now.jitter[0]), out.Raw(now.jitter[1]), out.Raw(s32{now.smaa_left_out});
        items.push_back({.kind = Block::Look, .head = std::move(out.bytes)});
    }

    // ---- what a call needs
    template <class Description>
    void AddObject(ObjectKind kind, const Description& d) {
        Trace::Pack out;
        out.Raw(kind);
        Trace::Put(out, d);
        items.push_back({.kind = Block::Object, .head = std::move(out.bytes)});
        ++objects;
    }
    template <class Description>
    bool NeedState(ObjectKind kind, u64 id) {
        if (id == 0 || described.contains(id)) {
            return false;
        }
        Description d;
        if (!Tracker::Resources().Get(id, d)) {
            ++unknown_objects;
            return false;
        }
        described.insert(id);
        AddObject(kind, d);
        return true;
    }
    void NeedLayout(StateId id) {
        std::shared_ptr<const Tracker::VertexLayout> layout;
        if (!id || described.contains(id.value) || !Tracker::Resources().Get(id.value, layout) || !layout) {
            return;
        }
        described.insert(id.value);
        AddObject(ObjectKind::VertexLayout, VertexLayoutDescription{layout->id, layout->elements});
    }
    void NeedBuffer(QueueId queue, BufferId id) {
        BufferDescription d;
        if (!id || described.contains(id.value)) {
            return;
        }
        if (!Tracker::Resources().Get(id.value, d)) {
            ++unknown_objects;
            return;
        }
        described.insert(id.value);
        NeedMemory(queue, d.memory); // (in front: the replay gives a new buffer its first contents from there)
        AddObject(ObjectKind::Buffer, d);
    }
    void NeedTexture(QueueId queue, TextureId id, bool written = false) {
        if (!id) {
            return;
        }
        if (!described.contains(id.value)) {
            TextureDescription d;
            if (!Tracker::Resources().Get(id.value, d)) {
                ++unknown_objects;
                return;
            }
            d.memory = {}; // (its contents come from the card, never from the game's memory)
            described.insert(id.value);
            AddObject(ObjectKind::Texture, d);
        }
        if (filled.insert(id.value).second) {
            if (Item item; CopyOf(queue, id, item)) {
                item.kind = Block::Texture;
                items.push_back(std::move(item));
            }
        }
        if (written) {
            last_written[id.value] = ++writes;
        }
    }
    void NeedView(QueueId queue, ViewId id, bool written = false) {
        ViewDescription d;
        if (!id) {
            return;
        }
        if (!Tracker::Resources().Get(id.value, d)) {
            ++unknown_objects;
            return;
        }
        NeedBuffer(queue, d.buffer);
        if (BufferDescription b; written && d.buffer && Tracker::Resources().Get(d.buffer.value, b)) {
            CardWrites(b.memory);
        }
        NeedTexture(queue, d.texture, written);
        if (described.insert(id.value).second) {
            AddObject(ObjectKind::View, d);
        }
    }
    void NeedStage(QueueId queue, const StageBindings& stage) {
        for (const BufferBinding& b : stage.constants) {
            NeedBuffer(queue, b.buffer);
            // As far as the draw path copies constants at the call, ours are of the call, too. Also those of the frame's ring, which the card reads where they are:
            // the game fills them before the call, and a replay has no ring and copies them at the call.
            if (b.memory.bytes > CardMemory::MostCopiedConstants) {
                NeedMemory(queue, b.memory);
            } else if (b.memory.address != 0 && b.memory.bytes != 0) {
                known.Add(b.memory);
                AddMemory(b.memory, Contents(b.memory));
            }
        }
        for (const SamplerBinding& b : stage.samplers) {
            NeedState<SamplerDescription>(ObjectKind::Sampler, b.sampler.value);
        }
        const auto views = [&](std::span<const ViewBinding> bindings, bool written) {
            for (const ViewBinding& b : bindings) {
                if (b.ended) {
                    continue;
                }
                NeedView(queue, b.view, written), NeedBuffer(queue, b.buffer);
                written ? NeedWritten(queue, b.memory) : NeedMemory(queue, b.memory);
            }
        };
        views(stage.views, false), views(stage.write_views, true);
    }

    // ---- memory
    void CardWrites(const MemoryRange& range) {
        if (range.address != 0) {
            card_wrote.Add(range);
        }
    }
    void NeedWritten(QueueId queue, const MemoryRange& range) { NeedMemory(queue, range), CardWrites(range); }
    /// The card is going to read this memory: a place in the file for it, once for every submission of the queue
    void NeedMemory(QueueId queue, const MemoryRange& range) {
        if (range.address == 0 || range.bytes == 0) {
            return;
        }
        for (const u64 id : Buffers::Ids(range)) { // a call can name only the memory, and that is on the card when a buffer has it: the replay needs the buffer first, too
            if (BufferDescription d; !described.contains(id) && Tracker::Resources().Get(id, d)) { // (no: its deletion is on its way)
                NeedBuffer(queue, BufferId{id});
            }
        }
        Ranges& asked = asked_for[queue.value];
        const std::vector<MemoryRange> open = asked.Missing(range);
        if (open.empty()) {
            return;
        }
        asked.Add(range);
        for (const MemoryRange& part : open) {
            for (const MemoryRange& unwritten : card_wrote.Missing(part)) { // (what the frame's own work wrote, the replay makes itself)
                AddPlaces(queue, unwritten);
            }
        }
    }
    void AddPlaces(QueueId queue, const MemoryRange& range) {
        std::vector<Buffers::Part> on_card = Buffers::Owned(range);
        for (const Buffers::Part& copy : Buffers::Copies(range)) {
            on_card.push_back(copy);
        }
        Ranges card;
        for (const Buffers::Part& part : on_card) {
            card.Add(part.memory);
        }
        // Known already: only what lives in the game's memory can have changed without a call
        const std::vector<MemoryRange> fresh = known.Missing(range);
        known.Add(range);
        const bool all_new = fresh.size() == 1 && fresh.front() == range;
        const std::vector<MemoryRange> again = all_new ? std::vector<MemoryRange>{} : card.Missing(range);
        for (const MemoryRange& part : all_new ? fresh : again) {
            AddPlace(queue, part, on_card);
        }
        if (!all_new) {
            for (const MemoryRange& part : fresh) {
                Ranges read; // (what `again` has)
                for (const MemoryRange& a : again) {
                    read.Add(a);
                }
                for (const MemoryRange& rest : read.Missing(part)) {
                    AddPlace(queue, rest, on_card);
                }
            }
        }
    }
    void AddPlace(QueueId queue, const MemoryRange& range, const std::vector<Buffers::Part>& on_card) {
        Trace::Pack head;
        head.Range(range);
        Item item{.kind = Block::Memory, .head = std::move(head.bytes), .range = range};
        for (const Buffers::Part& part : on_card) {
            const u64 begin = std::max(part.memory.address, range.address), end = std::min(part.memory.address + part.memory.bytes, range.address + range.bytes);
            if (begin >= end) {
                continue;
            }
            const u64 offset = part.offset + (begin - part.memory.address);
            if (std::shared_ptr<Grab> grab = NewGrab(end - begin)) {
                const Vkb::QueueScope scope{queue.value};
                Stream::Defer(Stream::Work::CopyBuffer, [grab, from = part.buffer, offset](vk::CommandBuffer cmd) {
                    Stream::Hazard(cmd, {Stream::BufferUse(from, offset, grab->bytes, false)}, Stream::Agent::Transfer);
                    cmd.copyBuffer(from, vk::Buffer{grab->buffer}, vk::BufferCopy{offset, 0, grab->bytes});
                    Done(cmd, *grab);
                });
                item.copies.emplace_back(begin - range.address, std::move(grab));
            }
        }
        waiting[queue.value].push_back(items.size());
        items.push_back(std::move(item));
    }
    /// Reads the memory the queue's work was going to read; it goes to the card now
    void ReadWaiting(u32 queue) {
        // Memory that also went into the file as it was at another moment, at a call or when another queue's work went to the card, possibly at a place behind ours:
        // what the card finds is what it is now
        Ranges& asked = asked_for[queue];
        for (size_t i = checked[queue], end = placed.size(); i < end; ++i) {
            const auto [range, contents] = placed[i]; // (a copy: the list grows here)
            if (!asked.Meets(range)) {
                continue;
            }
            Ranges not_ours; // what this queue did not ask for, and what the card finds in its own memory
            for (const MemoryRange& other : asked.Missing(range)) {
                not_ours.Add(other);
            }
            for (const std::vector<Buffers::Part>& parts : {Buffers::Owned(range), Buffers::Copies(range)}) {
                for (const Buffers::Part& part : parts) {
                    not_ours.Add(part.memory);
                }
            }
            for (const MemoryRange& unwritten : card_wrote.Missing(range)) {
                for (const MemoryRange& part : not_ours.Missing(unwritten)) {
                    if (std::shared_ptr<const Bytes> now = Contents(part); std::memcmp(now->data(), contents->data() + (part.address - range.address), part.bytes) != 0) {
                        AddMemory(part, std::move(now));
                    }
                }
            }
        }
        for (const size_t i : waiting[queue]) {
            items[i].memory = Contents(items[i].range);
            placed.emplace_back(items[i].range, items[i].memory);
        }
        waiting[queue].clear();
        checked[queue] = placed.size();
        asked.Clear();
    }
    /// What the game's memory holds at this moment. The same contents as last time are kept once.
    [[nodiscard]] std::shared_ptr<const Bytes> Contents(const MemoryRange& range) {
        Bytes now(range.bytes);
        if (!ReadGame(range.address, range.bytes, now.data())) {
            ++unreadable;
        }
        std::shared_ptr<const Bytes>& last = latest[{range.address, range.bytes}];
        if (!last || *last != now) {
            last = std::make_shared<const Bytes>(std::move(now));
        }
        return last;
    }
    void AddMemory(const MemoryRange& range, std::shared_ptr<const Bytes> contents) {
        Trace::Pack head;
        head.Range(range);
        placed.emplace_back(range, contents);
        items.push_back({.kind = Block::Memory, .head = std::move(head.bytes), .memory = std::move(contents), .range = range});
    }

    // ---- copies the card makes
    [[nodiscard]] std::shared_ptr<Grab> NewGrab(u64 bytes) {
        auto grab = std::make_shared<Grab>();
        const VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        const VmaAllocationCreateInfo want{.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT, .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST};
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(Vkb::Device::Instance().GetAllocator(), &ci, &want, &grab->buffer, &grab->allocation, &info) != VK_SUCCESS) {
            grab->buffer = nullptr;
            ++no_room;
            return nullptr;
        }
        grab->data = static_cast<const u8*>(info.pMappedData), grab->bytes = bytes;
        grabs.push_back(grab);
        return grab;
    }
    /// The end of a copy job
    static void Done(vk::CommandBuffer cmd, Grab& grab) {
        const vk::MemoryBarrier2 to_host{.srcStageMask = vk::PipelineStageFlagBits2::eCopy,
                                         .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                         .dstStageMask = vk::PipelineStageFlagBits2::eHost,
                                         .dstAccessMask = vk::AccessFlagBits2::eHostRead};
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &to_host});
        grab.value.store(Stream::RecordingValue(), std::memory_order_release);
    }
    /// The whole texture, or its top level only. In the block: id, queue, format, extent, the number of parts, the parts, then the bytes.
    bool CopyOf(QueueId queue, TextureId id, Item& item, bool top_only = false) {
        Images::Facts facts;
        TextureDescription d;
        if (!Images::Of(id, facts) || !facts.texture.image || !Tracker::Resources().Get(id.value, d)) {
            ++no_image;
            return false;
        }
        if (d.samples > 1) {
            ++several_samples;
            return false;
        }
        const Tracker::TextureShape& shape = facts.texture.shape;
        if (shape.depth_target) {
            queue = GraphicsQueue; // (a compute queue cannot copy depth)
        }
        const bool volume = shape.kind == Tracker::TextureShape::Kind::Volume;
        const vk::Format format = facts.texture.format;
        const u32 layers = volume || top_only ? 1u : std::max(shape.layers, 1u), mips = top_only ? 1u : std::max(shape.mips, 1u);
        std::vector<vk::BufferImageCopy> regions;
        u64 bytes = 0;
        const auto add = [&](vk::ImageAspectFlagBits aspect, Formats::Block block) {
            for (u32 mip = 0; mip < mips; ++mip) {
                const Tracker::Extent e = shape.At(mip);
                const u64 align = std::lcm<u64>(16, block.bytes);
                bytes = (bytes + align - 1) / align * align;
                regions.push_back({.bufferOffset = bytes, .imageSubresource = {aspect, mip, 0, layers}, .imageExtent = {e.width, e.height, e.depth}});
                bytes += u64{(e.width + block.width - 1) / block.width} * ((e.height + block.height - 1) / block.height) * e.depth * layers * block.bytes;
            }
        };
        if (shape.depth_target) {
            if (format != vk::Format::eS8Uint) {
                add(vk::ImageAspectFlagBits::eDepth, {1, 1, format == vk::Format::eD16Unorm || format == vk::Format::eD16UnormS8Uint ? 2u : 4u});
            }
            if (facts.texture.stencil) {
                add(vk::ImageAspectFlagBits::eStencil, {1, 1, 1});
            }
        } else {
            const Formats::Block block = Formats::BlockOf(format);
            if (block.bytes == 0) {
                ++no_image;
                return false;
            }
            add(vk::ImageAspectFlagBits::eColor, block);
        }
        std::shared_ptr<Grab> grab = NewGrab(bytes);
        if (!grab) {
            return false;
        }
        Trace::Pack head;
        head.Raw(id.value), head.Raw(u32{queue.value}), head.Raw(static_cast<u32>(format)), head.Raw(shape.width), head.Raw(shape.height), head.Raw(static_cast<u32>(regions.size()));
        for (const vk::BufferImageCopy& r : regions) {
            head.Raw(static_cast<u32>(r.imageSubresource.aspectMask)), head.Raw(r.imageSubresource.mipLevel), head.Raw(r.imageSubresource.layerCount);
            head.Raw(r.imageExtent.width), head.Raw(r.imageExtent.height), head.Raw(r.imageExtent.depth), head.Raw(u64{r.bufferOffset});
        }
        const Vkb::QueueScope scope{queue.value};
        Stream::Defer(Stream::Work::Copy, [grab, image = facts.texture.image, regions = std::move(regions)](vk::CommandBuffer cmd) {
            Stream::Hazard(cmd, {Stream::ImageUse(image, false)}, Stream::Agent::Transfer);
            cmd.copyImageToBuffer(image, vk::ImageLayout::eGeneral, vk::Buffer{grab->buffer}, regions);
            Done(cmd, *grab);
        });
        item.head = std::move(head.bytes);
        item.copies.emplace_back(0, std::move(grab));
        ++textures;
        return true;
    }

    // ---- programs
    template <class Program>
    void NoteProgram(const Program* p, vk::Pipeline pipeline) {
        const auto [at, is_new] = numbers.try_emplace(p, numbers.size() + 1);
        program = at->second;
        if (!is_new) {
            return;
        }
        std::string why;
        const std::shared_ptr<const Trace::Recipe> recipe = RecipeOf(pipeline, why);
        if (!recipe) {
            ++no_recipe;
            LOG_WARNING(Render_Vulkan, "trace: program {} is left out ({}); the replay skips its work", program, why);
            return;
        }
        Trace::Pack out;
        out.Raw(program);
        Fields(out, const_cast<Trace::Recipe&>(*recipe)); // (writing does not change them)
        Fields(out, const_cast<Program&>(*p));
        const auto constants = [&](const std::vector<BufferPlace>& places) {
            for (const BufferPlace& place : places) {
                if (place.from == From::Shader) {
                    NeedMemory(working_queue, place.constants);
                }
            }
        };
        if constexpr (std::is_same_v<Program, Draws::Program>) {
            constants(p->vertex.buffers), constants(p->pixel.buffers);
        } else {
            constants(p->buffers);
        }
        items.push_back({.kind = Block::Program, .head = std::move(out.bytes)});
    }

    // ---- the frame's begin and end
    void Start() {
        Stream::Drain();
        Stream::Wait(Stream::LastValue());
        const std::scoped_lock lock{mutex};
        {
            Item item{.kind = Block::Counters};
            constexpr u64 all = 65536;
            if (std::shared_ptr<Grab> grab = NewGrab(all)) {
                const Vkb::QueueScope scope{GraphicsQueue.value};
                Stream::Defer(Stream::Work::CopyGds, [grab, from = Stream::GdsBuffer()](vk::CommandBuffer cmd) {
                    Stream::Hazard(cmd, {Stream::BufferUse(from, 0, all, false)}, Stream::Agent::Transfer);
                    cmd.copyBuffer(from, vk::Buffer{grab->buffer}, vk::BufferCopy{0, 0, all});
                    Done(cmd, *grab);
                });
                item.copies.emplace_back(0, std::move(grab));
                items.push_back(std::move(item));
            }
        }
        LOG_INFO(Render_Vulkan, "trace: recording frame {}", WantedFrame());
        state.store(State::Recording, std::memory_order_release);
    }
    /// The picture is about to go to the screen: the last recorded call
    void Finish(const NativeFlip::Request& request) {
        u64 best = 0, picture = 0;
        for (const bool only_shown : {true, false}) { // the texture that was on the screen before; when none of those was written, the last one written at all
            for (const auto& [id, when] : last_written) {
                Images::Facts facts;
                if (when > best && (!only_shown || shown.contains(id)) && Images::Of(TextureId{id}, facts) && !facts.texture.shape.depth_target) {
                    best = when, picture = id;
                }
            }
            if (picture != 0) {
                break;
            }
        }
        for (auto& [queue, places] : waiting) {
            if (!places.empty()) {
                ReadWaiting(queue);
            }
        }
        Keep<Call::Present>(Result::Done, {TextureId{picture}, static_cast<u32>(request.buffer_index)});
        if (Item item; picture != 0 && CopyOf(GraphicsQueue, TextureId{picture}, item, true)) {
            item.kind = Block::Picture;
            items.push_back(std::move(item));
        }
        LOG_INFO(Render_Vulkan, "trace: frame {} recorded: {} calls, {} objects, {} textures, {} programs; the picture is texture {:#x}{}", WantedFrame(), calls, objects, textures,
                 numbers.size(), picture, shown.contains(picture) ? "" : " (a guess: no texture of the frame was on the screen before)");
        ended_at = presents + 1;
        state.store(State::Writing, std::memory_order_release);
    }
    void WriteWhenDone(u64 now) {
        const std::scoped_lock lock{mutex};
        u64 last = 0;
        size_t open = 0;
        for (const std::shared_ptr<Grab>& grab : grabs) {
            const u64 value = grab->value.load(std::memory_order_acquire);
            value == ~0ull ? ++open : last = std::max(last, value);
        }
        if (open != 0 || Stream::CompletedValue() < last) {
            if (now > ended_at + 300) {
                LOG_ERROR(Render_Vulkan, "trace: given up: {} of {} copies were never made by the card", open, grabs.size());
                Over();
            }
            return;
        }
        std::vector<Trace::Record> records;
        records.push_back({Block::Info, Info()});
        std::map<u64, std::pair<u64, const Bytes*>> placed; // what the replay's memory holds at this point of the file, where it is one whole block: begin -> (bytes, contents)
        for (Item& item : items) {
            if (item.kind == Block::Memory) {
                const u64 begin = item.range.address, end = begin + item.range.bytes;
                const auto same = placed.find(begin);
                if (item.copies.empty() && same != placed.end() && same->second.first == item.range.bytes && same->second.second == item.memory.get()) {
                    continue;
                }
                auto i = placed.lower_bound(begin);
                if (i != placed.begin() && std::prev(i)->first + std::prev(i)->second.first > begin) {
                    --i;
                }
                while (i != placed.end() && i->first < end) {
                    i = placed.erase(i);
                }
                if (item.copies.empty()) {
                    placed[begin] = {item.range.bytes, item.memory.get()};
                }
            }
            Trace::Record& record = records.emplace_back(Trace::Record{item.kind, std::move(item.head)});
            const size_t from = record.bytes.size();
            if (item.memory) {
                record.bytes.insert(record.bytes.end(), item.memory->begin(), item.memory->end());
                kept.push_back(std::move(item.memory)); // (`placed` compares addresses: none may be used twice)
            }
            for (auto& [offset, grab] : item.copies) {
                record.bytes.resize(std::max(record.bytes.size(), from + offset + grab->bytes));
                vmaInvalidateAllocation(Vkb::Device::Instance().GetAllocator(), grab->allocation, 0, VK_WHOLE_SIZE);
                std::memcpy(record.bytes.data() + from + offset, grab->data, grab->bytes);
            }
            item.copies.clear();
        }
        const std::string path = fmt::format("log/arico_frame_{}.trace", WantedFrame());
        std::string error;
        if (Trace::WriteFile(path, WantedFrame(), records, error)) {
            u64 bytes = 0;
            for (const Trace::Record& r : records) {
                bytes += r.bytes.size();
            }
            LOG_INFO(Render_Vulkan, "trace: written to {} ({} MB, {} blocks)", path, bytes >> 20, records.size());
        } else {
            LOG_ERROR(Render_Vulkan, "trace: {}", error);
        }
        Over();
    }
    [[nodiscard]] Bytes Info() const {
        const Vk::Context& card = Vkb::Device::Instance();
        const std::string text = fmt::format("card={}\ndriver={:#x}\nframe={}\ncalls={}\nobjects={}\ntextures={}\nprograms={}\n"
                                             "programs_left_out={}\nobjects_unknown={}\ntextures_with_samples_left_out={}\ntextures_without_image={}\nmemory_not_readable={}\ncopies_without_room={}\n",
                                             card.GetModelName(), card.GetDriverVersion(), WantedFrame(), calls, objects, textures, numbers.size(), no_recipe, unknown_objects,
                                             several_samples, no_image, unreadable, no_room);
        LOG_INFO(Render_Vulkan, "trace: {}", text);
        return {text.begin(), text.end()};
    }
    void Over() {
        items = {}, grabs = {}, kept = {}, latest = {}, placed = {};
        state.store(State::Over, std::memory_order_release);
    }

    Interface& next;
    std::atomic<State> state{State::Before};
    std::atomic<u64> presents{0};

    std::recursive_mutex mutex; // for everything below, and around every recorded call: the file has the calls in the order the device got them
    std::vector<Item> items;
    std::vector<std::shared_ptr<Grab>> grabs;
    std::vector<std::shared_ptr<const Bytes>> kept;
    std::unordered_set<u64> described, filled; ///< objects in the file, and textures whose contents are what a replay has at this point
    std::unordered_set<u64> shown;             ///< textures that were on the screen before the frame
    std::unordered_map<u64, u64> last_written;
    std::unordered_map<const void*, u64> numbers; ///< of the programs
    Ranges known, card_wrote;                     ///< memory that is in the file; memory the card wrote in this frame
    std::map<u32, Ranges> asked_for;              ///< by queue: since its last submission
    std::map<u32, std::vector<size_t>> waiting;   ///< by queue: Memory blocks without contents yet
    std::map<std::pair<u64, u64>, std::shared_ptr<const Bytes>> latest;
    std::vector<std::pair<MemoryRange, std::shared_ptr<const Bytes>>> placed; ///< the contents that went into the file, in the order they were read
    std::map<u32, size_t> checked;                                           ///< by queue: how many of them its last submission has seen
    u64 program{};                                                             ///< the number of the one the running call picked
    QueueId working_queue;
    Decisions::Look look;            ///< the last one in the file
    std::vector<TextureId> smoothed; ///< the scene, while the dispatch that puts the frame together is being handed over
    u64 writes{}, ended_at{};
    u64 calls{}, objects{}, textures{}, no_recipe{}, unknown_objects{}, several_samples{}, no_image{}, unreadable{}, no_room{};
};

Tape* tape = nullptr;

} // namespace

Interface& Recorder(Interface& next) {
    static Tape one{next};
    tape = &one;
    Programs::source = &one;
    return one;
}

void NoteCombine(const DispatchState& state) {
    if (tape != nullptr) [[unlikely]] {
        tape->Combine(state);
    }
}

void NoteShown(TextureId texture) {
    if (tape != nullptr) [[unlikely]] {
        tape->Shown(texture);
    }
}

} // namespace Core::Device::Tracing
