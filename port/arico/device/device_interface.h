// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <span>

#include "base/types.h"
#include "arico/device/native_flip.h"
#include "arico/device/native_sync.h"

/// Arico's device interface: every call the game makes on its graphics device, with typed arguments.
///
/// Above it sit the hooks: they read the game's records (`Core::Binding`) and turn one device call of the game into one call here. Below it sit the state tracker and the
/// Vulkan layer: they see only what is in this header, never a game record, a register word or an offset. This header therefore includes no Vulkan and no binding header.
///
/// The calls are the ones the game makes today (the hook sites in native_draw.cpp, native_device.cpp and native_vkb.cpp), not a general graphics API.
///
/// Names of things:
///  - Every object the game creates on its device carries a 64 bit number that is never used again, also after the object is deleted. That number is the object's id here.
///  - Some work names memory instead of an object: fills, label writes, counter results, vertex and constant data taken from the game's per-frame memory. That is a `MemoryRange`.
///
/// Order: calls of one queue take effect in the order they are made. A compute queue and the graphics queue are only ordered by Signal and Wait. Work of a queue may
/// start only after the game's Submit of that queue; until then the game may still write the memory the work reads.
///
/// Threads: Draw may come from several threads at once (the game's parallel passes, each with its own state); everything else of one queue comes from one thread at a time.
///
/// Spans and pointers in an argument are valid during the call only.
namespace Core::Device {

/// What became of a call. Nothing is dropped silently: an implementation counts every Failed with its reason.
enum class Result : u8 {
    Done,     ///< taken
    Failed,   ///< refused with a counted reason: the hook goes on without it
    NotBuilt, ///< this implementation has no such call (a test's or a tool's device); nothing was done, and it is counted
    Nothing,  ///< rightly nothing done: another call already did this work, or what is asked for does not exist yet. The hook goes on as after Failed
};

// ---------------------------------------------------------------- names

struct BufferId {
    u64 value{};
    [[nodiscard]] explicit operator bool() const { return value != 0; }
    bool operator==(const BufferId&) const = default;
};
struct TextureId {
    u64 value{};
    [[nodiscard]] explicit operator bool() const { return value != 0; }
    bool operator==(const TextureId&) const = default;
};
struct ViewId {
    u64 value{};
    [[nodiscard]] explicit operator bool() const { return value != 0; }
    bool operator==(const ViewId&) const = default;
};
struct StateId {
    u64 value{};
    [[nodiscard]] explicit operator bool() const { return value != 0; }
    bool operator==(const StateId&) const = default;
};
struct ShaderId {
    u64 value{};
    [[nodiscard]] explicit operator bool() const { return value != 0; }
    bool operator==(const ShaderId&) const = default;
};

/// The game's queue a call belongs to: 0 graphics, 1 to 64 the compute queue with that number. Which queue of the graphics card runs it is decided below.
struct QueueId {
    u32 value{};
    bool operator==(const QueueId&) const = default;
};
constexpr QueueId GraphicsQueue{0};

/// Memory of the game with no object named
struct MemoryRange {
    u64 address{};
    u64 bytes{};
    bool operator==(const MemoryRange&) const = default;
};

/// One mip level of one array layer, counted as the game counts them (mip + layer * mip count)
constexpr u32 AllSubresources = ~0u;

// ---------------------------------------------------------------- descriptions

/// Direct3D 11's four usages, with its numbers
enum class Usage : u8 { Default = 0, Immutable = 1, Dynamic = 2, Staging = 3 };

/// Direct3D 11's bind flags, with its numbers
enum BindFlags : u32 {
    BindVertexBuffer = 0x1,
    BindIndexBuffer = 0x2,
    BindConstantBuffer = 0x4,
    BindShaderResource = 0x8,
    BindRenderTarget = 0x20,
    BindDepthStencil = 0x40,
    BindUnorderedAccess = 0x80,
};

struct BufferDescription {
    BufferId id;
    MemoryRange memory; ///< where the buffer's own memory is; `bytes` is the size the game asked for
    Usage usage{};
    u32 bind{};         ///< BindFlags
    u32 cpu_access{};   ///< Direct3D 11's numbers: 0x10000 write, 0x20000 read
    u32 misc{};
    u32 element_bytes{}; ///< of a structured buffer
};

enum class TextureKind : u8 { Texture1D, Texture2D, Texture3D };

struct TextureDescription {
    TextureId id;
    MemoryRange memory;
    TextureKind kind{};
    u32 width{}, height{}, depth{}, mips{}, layers{}, samples{1};
    u32 format{}; ///< the DXGI number
    Usage usage{};
    u32 bind{};
    u32 cpu_access{};
    u32 misc{}; ///< Direct3D 11's numbers: 0x4 cube map
};

enum class ViewKind : u8 { ShaderResource, UnorderedAccess, RenderTarget, DepthStencil };

struct ViewDescription {
    ViewId id;
    ViewKind kind{};
    BufferId buffer;   ///< one of the two is set: what the view looks at
    TextureId texture;
    u32 format{};      ///< the DXGI number (0: the resource's own)
    u32 dimension{};   ///< Direct3D 11's view dimension number for this kind of view
    std::array<u32, 6> range{}; ///< Direct3D 11's fields for that dimension, in its order (first mip, mips, first layer, layers; first element, elements, flags;
                                ///< depth views: their flags first)
    std::array<u8, 4> swizzle{0, 1, 2, 3}; ///< shader resource views: which channel each of x y z w reads (0 to 3), 4 zero, 5 one,
                                           ///< 6 what the format itself gives
    bool whole{}; ///< the game gave no description: the whole resource in its own format, whatever `format`, `dimension` and `range` say
};

struct SamplerDescription {
    StateId id;
    u32 filter{}; ///< the game's own number: 0 to 3 point minification, 4 to 7 linear, 8 anisotropic (bit 1 linear magnification, bit 0 linear between mips); 9 to 17 the same
                  ///< with a comparison
    std::array<u32, 3> address{}; ///< u, v, w: 0 wrap, 1 mirror, 2 clamp, 3 border, 4 mirror once
    float lod_bias{}; ///< zero: the game's device ignores the one it is given
    u32 max_anisotropy{};
    u32 comparison{};
    std::array<float, 4> border{};
    float min_lod{}, max_lod{};
};

struct BlendTarget {
    bool enabled{};
    u32 source{}, destination{}, operation{};
    u32 source_alpha{}, destination_alpha{}, operation_alpha{};
    u8 write_mask{0xf};
};
struct BlendDescription {
    StateId id;
    bool alpha_to_coverage{};
    bool independent{}; ///< false: target 0 counts for all
    std::array<BlendTarget, 8> targets{};
};

struct RasterizerDescription {
    StateId id;
    bool wireframe{};
    u32 cull{}; ///< 1 none, 2 front, 3 back
    bool front_counter_clockwise{};
    s32 depth_bias{};
    float depth_bias_clamp{}, slope_scaled_depth_bias{};
    bool depth_clip{true};
};

struct StencilFace {
    u32 fail{}, depth_fail{}, pass{}, function{};
};
struct DepthStencilDescription {
    StateId id;
    bool depth_test{}, depth_write{};
    u32 depth_function{};
    bool stencil_test{};
    u8 stencil_read_mask{}, stencil_write_mask{};
    StencilFace front, back;
};

struct VertexElement {
    u32 slot{};   ///< the vertex buffer slot
    u32 offset{};
    u32 format{}; ///< the DXGI number
    u32 location{};
    u32 instance_step{}; ///< 0: per vertex
};
struct VertexLayoutDescription {
    StateId id;
    std::span<const VertexElement> elements;
};

enum class ShaderStage : u8 { Vertex, Pixel, Compute };
struct ShaderDescription {
    ShaderId id;
    ShaderStage stage{};
    std::span<const u32> code;
    u64 code_hash{};
};

// ---------------------------------------------------------------- memory of buffers and textures

/// Direct3D 11's map types, with its numbers
enum class MapType : u8 { Read = 1, Write = 2, ReadWrite = 3, WriteDiscard = 4, WriteNoOverwrite = 5 };

struct BufferMap {
    BufferId buffer;
    MapType type{};
    Usage usage{};
    MemoryRange memory; ///< what the game was handed
    bool own_memory{};  ///< `memory` is the buffer's own; false: a block of the per-frame memory that stands in for it
};

/// Who writes buffer memory
enum class Writer : u8 {
    Game,       ///< the game's own Unmap or UpdateSubresource
    Loader,     ///< a file read
    Skinning,   ///< bone matrices
    Light,      ///< light constants
    SceneSlot,  ///< per-object scene constants
    FrameStart, ///< the per-frame constants the game stores when it starts recording
    Count,
};

struct BufferWrite {
    BufferId buffer;    ///< zero when the hook knows only the memory
    MemoryRange memory; ///< exactly what was written; it holds the new contents when the call is made
    Writer writer{};
};

struct TextureData {
    const u8* data{};
    u32 row_bytes{};   ///< from one row to the next
    u32 slice_bytes{}; ///< from one depth slice to the next
    u32 width{}, height{}; ///< the size the game used for this subresource
};

// ---------------------------------------------------------------- draw and dispatch

/// Buffer data a shader or the vertex fetch reads: an object, or a part of the per-frame memory with no object
struct BufferBinding {
    u32 slot{};
    BufferId buffer;
    MemoryRange memory;
    u32 stride{};
    u64 offset{};   ///< vertex and index buffers: `memory` is the whole buffer, and the binding starts this many bytes into it
};
struct ViewBinding {
    u32 slot{};
    ViewId view;
    u32 counter_start{~0u}; ///< write views with a counter: the value to set first (~0: keep)
    u32 counter{};          ///< the counter that gets `counter_start`: its number in the memory all counters share
    /// A view of a buffer: the whole buffer where it is at this moment (the game moves one to other memory and keeps the object), and the part the view shows. Zero for a
    /// view of a texture.
    BufferId buffer{};
    MemoryRange memory{};
    u64 offset{}, size{};
    bool ended{}; ///< the game deleted the view or its buffer while it was bound: there is nothing to read, `memory` is empty
};
struct SamplerBinding {
    u32 slot{};
    StateId sampler;
};

/// What one shader stage has bound: only the slots its shader uses, in slot order
struct StageBindings {
    ShaderId shader{};
    std::span<const BufferBinding> constants;
    std::span<const ViewBinding> views;
    std::span<const SamplerBinding> samplers;
    std::span<const ViewBinding> write_views;
    std::span<const u32> user_words{}; ///< the values the translated shader reads from its own table of bound objects; empty for most shaders
};

/// The translated shader a draw or dispatch runs with. The hook picks it, because the choice still needs the game's shader records; the shader translator behind the
/// interface will make this field go away. Opaque: only the device that handed it out can read it.
struct ProgramId {
    u64 value{};
    u64 state{}; ///< a draw's fixed-function state as the program was built for it; goes away together with `value`
    u64 fast{};  ///< a draw's quicker form of the same program, zero: it has none; goes away together with `value`
};

struct Viewport {
    float x{}, y{}, width{}, height{}, min_depth{}, max_depth{1.0f};
};

/// Everything a draw depends on, as it is at the moment of the draw. The game stores part of its state straight into the context without a call, so there are no "set state"
/// calls in this interface: they would miss those stores.
struct DrawState {
    ProgramId program{};
    StageBindings vertex;
    StageBindings pixel; ///< shader zero: a depth-only draw
    StateId vertex_layout;
    std::span<const BufferBinding> vertex_buffers; ///< empty when the vertex shader reads its vertices itself
    BufferBinding index_buffer;
    bool index_32bit{};
    u32 topology{}; ///< Direct3D 11's number
    std::array<ViewId, 8> targets{};
    ViewId depth_target;
    StateId blend;
    std::array<float, 4> blend_factor{};
    StateId rasterizer;
    StateId depth_stencil;
    u32 stencil_reference{};
    Viewport viewport;
};

/// Where indirect arguments are: a buffer and a byte offset, resolved to memory
struct IndirectArguments {
    BufferId buffer;
    MemoryRange memory;
    u64 offset{}; ///< a draw: `memory` is the whole buffer and its arguments start here; a dispatch: `memory` is the arguments, and this stays zero
};

enum class DrawKind : u8 { Indexed, Auto, IndexedIndirect };
struct DrawArguments {
    DrawKind kind{};
    u32 count{};        ///< indices, or vertices of an Auto draw; an indirect draw: all indices of the index buffer, the most its arguments may ask for
    u32 first{};        ///< first index, or first vertex of an Auto draw
    s32 vertex_offset{};
    u32 instances{1};
    IndirectArguments indirect;
};

struct DispatchState {
    ProgramId program;
    StageBindings compute;
};
struct DispatchArguments {
    u32 x{}, y{}, z{};
    bool is_indirect{};
    IndirectArguments indirect;
};

// ---------------------------------------------------------------- the calls

class Interface {
public:
    virtual ~Interface() = default;

    // Creation. A description comes once per id, before the id is used. State objects and shaders are created by the game without a hook of ours; the hooks announce one the first
    // time a draw or dispatch uses it.
    virtual Result CreateBuffer(const BufferDescription&) { return Result::NotBuilt; }
    virtual Result CreateTexture(const TextureDescription&) { return Result::NotBuilt; }
    virtual Result CreateView(const ViewDescription&) { return Result::NotBuilt; }
    virtual Result CreateSampler(const SamplerDescription&) { return Result::NotBuilt; }
    virtual Result CreateBlendState(const BlendDescription&) { return Result::NotBuilt; }
    virtual Result CreateRasterizerState(const RasterizerDescription&) { return Result::NotBuilt; }
    virtual Result CreateDepthStencilState(const DepthStencilDescription&) { return Result::NotBuilt; }
    virtual Result CreateVertexLayout(const VertexLayoutDescription&) { return Result::NotBuilt; }
    virtual Result CreateShader(const ShaderDescription&) { return Result::NotBuilt; }
    /// The game let go of the object with this number, of any kind. Work already recorded may still use it: its storage goes when that work is done.
    virtual Result Destroy(u64 /*id*/) { return Result::NotBuilt; }

    // Contents.
    virtual Result MapBuffer(const BufferMap&) { return Result::NotBuilt; }
    /// The game is done writing the range it got from MapBuffer
    virtual Result UnmapBuffer(const MemoryRange&) { return Result::NotBuilt; }
    /// Buffer memory was written (by whoever): also the writes the game makes without its device
    virtual Result WriteBuffer(const BufferWrite&) { return Result::NotBuilt; }
    /// The game changed a texture's own memory
    virtual Result UpdateTexture(TextureId, u32 /*subresource*/) { return Result::NotBuilt; }
    /// The same, with the data where the game put it
    virtual Result WriteTexture(TextureId, u32 /*subresource*/, const TextureData&) { return Result::NotBuilt; }
    /// The game maps a staging texture to read it: fills `out` with the newest finished contents
    virtual Result ReadTexture(TextureId, u32 /*subresource*/, u8* /*out*/, u32 /*row_bytes*/, u32 /*slice_bytes*/) { return Result::NotBuilt; }
    /// A copy into a staging texture was made: the game will read it
    virtual Result PrepareReadback(TextureId, u32 /*subresource*/) { return Result::NotBuilt; }
    /// The processor will read or write this buffer's memory at any time from now on
    virtual Result ShareBuffer(BufferId) { return Result::NotBuilt; }
    /// A file was read into game memory: every buffer and texture there has new contents. `data` holds the bytes when they are not at the range itself; `texture_file` says they
    /// are the payload of a texture file.
    virtual Result LoadMemory(const MemoryRange&, bool /*texture_file*/, const u8* /*data*/) { return Result::NotBuilt; }
    /// The game moved a texture to new memory as a new object: `to` gets the contents of `from`, from its mip `first_mip` on
    virtual Result MoveTexture(QueueId, TextureId /*to*/, TextureId /*from*/, u32 /*first_mip*/) { return Result::NotBuilt; }
    /// The game's memory manager moves a block now, on the calling thread
    virtual Result MoveRange(u64 /*destination*/, u64 /*source*/, u64 /*bytes*/) { return Result::NotBuilt; }

    // Work.
    virtual Result ClearColor(QueueId, ViewId, const std::array<float, 4>&) { return Result::NotBuilt; }
    virtual Result ClearDepthStencil(QueueId, ViewId, bool /*depth*/, bool /*stencil*/, float /*depth_value*/, u8 /*stencil_value*/) { return Result::NotBuilt; }
    virtual Result FillRange(QueueId, const MemoryRange&, u32 /*value*/) { return Result::NotBuilt; }
    /// The pattern is read at its place in the queue's work, not during the call
    virtual Result FillPattern(QueueId, const MemoryRange&, const MemoryRange& /*pattern*/) { return Result::NotBuilt; }
    virtual Result CopyRange(QueueId, u64 /*destination*/, const MemoryRange& /*source*/) { return Result::NotBuilt; }
    virtual Result CopySubresource(QueueId, TextureId /*destination*/, u32, TextureId /*source*/, u32) { return Result::NotBuilt; }
    virtual Result CopyTexture(QueueId, TextureId /*destination*/, TextureId /*source*/) { return Result::NotBuilt; }
    /// One mip of one array layer, copied as raw memory (cube map faces of the light probes)
    virtual Result CopyTextureLayer(QueueId, TextureId /*destination*/, u32 /*layer*/, TextureId /*source*/, u32 /*layer*/, u32 /*mip*/) { return Result::NotBuilt; }
    /// The current value of a write view's counter, four bytes. `counter` is its number in the memory all counters share
    virtual Result CopyCounter(QueueId, u64 /*destination*/, u32 /*counter*/) { return Result::NotBuilt; }
    virtual Result Draw(QueueId, const DrawState&, const DrawArguments&) { return Result::NotBuilt; }
    virtual Result Dispatch(QueueId, const DispatchState&, const DispatchArguments&) { return Result::NotBuilt; }

    // Queries. The result goes to `result`, in the game's layout.
    virtual Result BeginOcclusionQuery(QueueId, u64 /*result*/) { return Result::NotBuilt; }
    virtual Result EndOcclusionQuery(QueueId, u64 /*result*/) { return Result::NotBuilt; }

    // Order and submission. A `unit` is a number BeginLabelUnit gave for a label that several jobs share: only the newest job's writes count (0: not shared).
    virtual u64 BeginLabelUnit(u64 /*label*/) { return 0; }
    virtual Result Signal(QueueId, const NativeSync::Fence&, u64 /*unit*/) { return Result::NotBuilt; }
    virtual Result WriteLabel(QueueId, u64 /*label*/, std::span<const u32> /*words*/, u64 /*unit*/) { return Result::NotBuilt; }
    virtual Result Wait(QueueId, u64 /*label*/) { return Result::NotBuilt; }
    virtual Result CopyDma(QueueId, const NativeSync::DmaCopy&) { return Result::NotBuilt; }
    virtual Result Submit(QueueId, u32 /*pipe*/) { return Result::NotBuilt; }
    virtual Result Present(const NativeFlip::Request&) { return Result::NotBuilt; }
};

} // namespace Core::Device
