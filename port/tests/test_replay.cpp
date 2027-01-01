// SPDX-License-Identifier: GPL-2.0-or-later
// A small frame, made here: the game's recorder (TLG_TRACE_FRAME) writes it down while the game's device layer runs it, then tlg-replay plays the file in a program of its own.
// Every colour of the picture is known beforehand, so the recorder, the file and the replay are all checked against the truth, not against each other.
// Needs a graphics card with Vulkan: without one it says so and ends with 77 (skipped).
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "arico/device/device_interface.h"
#include "arico/device/shader_inputs.h"
#include "arico/tracker/native_vkb.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/vk/vk_card.h"
#include "arico/vk/vk_context.h"
#include "arico/vk/vk_convert.h"
#include "arico/vk/vk_decisions.h"
#include "arico/vk/vk_device.h"
#include "arico/vk/vk_fixed_state.h"
#include "arico/vk/vk_programs.h"
#include "arico/vk/vk_shader_inputs.h"
#include "arico/vk/vk_texture_formats.h"
#include "arico/vk/vk_trace.h"
#include "ui/tlg_png.h"
#include "tools/replay/replay_card.h"
#include "tools/replay/replay_formats.h"
#include "tools/replay/replay_memory.h"

#include "replay_test_comp.h"
#include "replay_test_frag.h"
#include "replay_test_vert.h"

using namespace Core::Device;
namespace Memory = Core::Replay::Memory;
namespace Vk = Core::Vk;
namespace Vkb = Core::Vkb;

namespace {

/// Without taking Vulkan down: the draw path's threads run to the end of the process, as in the game
[[noreturn]] void Leave(int code) {
    std::fflush(nullptr);
    std::_Exit(code);
}
void CheckAt(bool good, const char* what, int line) {
    if (!good) {
        std::fprintf(stderr, "test_replay.cpp:%d: %s\n", line, what);
        Leave(1);
    }
}
#define CHECK(...) CheckAt(static_cast<bool>(__VA_ARGS__), #__VA_ARGS__, __LINE__)
#define DONE(...) CheckAt((__VA_ARGS__) == Result::Done, #__VA_ARGS__, __LINE__)

void SetSwitch(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

/// Starts the tool without a shell. What it says goes to tool.txt, which is shown when it fails.
int RunTool(std::vector<const char*> args) {
#ifdef _WIN32
    args.insert(args.begin(), "\"" TLG_REPLAY_TOOL "\""); // (Windows joins the arguments: a folder name may have a space)
#else
    args.insert(args.begin(), TLG_REPLAY_TOOL);
#endif
    args.push_back(nullptr);
    std::fflush(nullptr);
#ifdef _WIN32
    const int said = _open("tool.txt", _O_CREAT | _O_TRUNC | _O_WRONLY, _S_IREAD | _S_IWRITE), out = _dup(1), err = _dup(2);
    _dup2(said, 1), _dup2(said, 2);
    const int code = static_cast<int>(_spawnv(_P_WAIT, TLG_REPLAY_TOOL, args.data()));
    _dup2(out, 1), _dup2(err, 2);
    _close(said), _close(out), _close(err);
#else
    int code = -1, status = 0;
    if (const pid_t child = fork(); child == 0) {
        const int said = open("tool.txt", O_CREAT | O_TRUNC | O_WRONLY, 0644);
        dup2(said, 1), dup2(said, 2);
        execv(TLG_REPLAY_TOOL, const_cast<char* const*>(args.data()));
        _exit(127);
    } else if (child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status)) {
        code = WEXITSTATUS(status);
    }
#endif
    if (code != 0) {
        std::ifstream text{"tool.txt"};
        std::fprintf(stderr, "tlg-replay ended with %d:\n%s\n", code, std::string{std::istreambuf_iterator<char>{text}, {}}.c_str());
    }
    return code;
}

// ---- the frame's memory: made-up addresses, for which the stand-in for the game's memory gives real ones
constexpr u64 FirstBlock = 0x1000000000, Constants = FirstBlock, Greens = FirstBlock + 0x10000, GreensSource = FirstBlock + 0x20000, PixelConstants = FirstBlock + 0x30000, Corners = FirstBlock + 0x40000, Unused = FirstBlock + 0x50000, MemoryBytes = 0x60000;
constexpr QueueId AsyncQueue{1};
constexpr u32 CornerBytes = 16, CornerAt = 8; ///< from one corner to the next, and where in it the position is
u32* Words(u64 address) { return reinterpret_cast<u32*>(Memory::At(address)); }
MemoryRange Range(u64 address, u64 bytes) { return {Memory::At(address), bytes}; }

/// The game's device without its screen
class NoScreen final : public Interface {
public:
#define PASS(name, parameters, ...) \
    Result name parameters override { return device.name(__VA_ARGS__); }
    PASS(CreateBuffer, (const BufferDescription& d), d)
    PASS(CreateTexture, (const TextureDescription& d), d)
    PASS(CreateView, (const ViewDescription& d), d)
    PASS(CreateSampler, (const SamplerDescription& d), d)
    PASS(CreateVertexLayout, (const VertexLayoutDescription& d), d)
    PASS(ClearColor, (QueueId q, ViewId v, const std::array<float, 4>& c), q, v, c)
    PASS(CopyRange, (QueueId q, u64 to, const MemoryRange& from), q, to, from)
    PASS(Draw, (QueueId q, const DrawState& s, const DrawArguments& a), q, s, a)
    PASS(Submit, (QueueId q, u32 pipe), q, pipe)
#undef PASS
    Result Dispatch(QueueId q, const DispatchState& s, const DispatchArguments& a) override {
        if (scene) { // what the antialiasing does inside the device, where the recorder cannot see it: the scene gets other contents just before it is read
            Tracing::NoteCombine(s);
            DONE(device.ClearColor(q, std::exchange(scene, {}), {0.4f, 0.0f, 0.0f, 1.0f}));
        }
        return device.Dispatch(q, s, a);
    }
    Result Present(const Core::NativeFlip::Request&) override { return Result::Done; }

    ViewId scene; ///< set: the next dispatch puts the frame together, and this is the scene it reads

private:
    VulkanDevice device;
};

/// In the game a ProgramId is a number of the translator's store; here it is the program's address
class TestPrograms final : public Programs::Source {
public:
    explicit TestPrograms(Source& recorder_) : recorder{recorder_} {}
    const Draws::Program* Draw(ProgramId id, Programs::DrawStore) override { return recorder.Draw(id, OfDraw); }
    const Draws::Program* Row(ProgramId id, Programs::DrawStore) override { return recorder.Row(id, OfDraw); }
    const Dispatches::Program* Dispatch(ProgramId id, Programs::DispatchStore) override {
        return recorder.Dispatch(id, [](ProgramId i) { return reinterpret_cast<const Dispatches::Program*>(i.value); });
    }

private:
    static const Draws::Program* OfDraw(ProgramId i) { return reinterpret_cast<const Draws::Program*>(i.value); }
    Source& recorder;
};

vk::ShaderModule Module(std::span<const u32> code) {
    const auto made = Vkb::Device::Instance().GetDevice().createShaderModule({.codeSize = code.size_bytes(), .pCode = code.data()});
    CHECK(made.result == vk::Result::eSuccess);
    return made.value;
}
/// One set, given with the work itself, and the block of values every translated shader has
void Layout(std::span<const vk::DescriptorSetLayoutBinding> bindings, vk::ShaderStageFlags stages, vk::DescriptorSetLayout& set, vk::PipelineLayout& layout) {
    const vk::Device device = Vkb::Device::Instance().GetDevice();
    const auto made = device.createDescriptorSetLayout(
        {.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR, .bindingCount = static_cast<u32>(bindings.size()), .pBindings = bindings.data()});
    CHECK(made.result == vk::Result::eSuccess);
    set = made.value;
    const vk::PushConstantRange inputs{stages, 0, sizeof(ShaderInputs)};
    const auto whole = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &set, .pushConstantRangeCount = 1, .pPushConstantRanges = &inputs});
    CHECK(whole.result == vk::Result::eSuccess);
    layout = whole.value;
}

Dispatches::Program ComputeProgram() {
    Dispatches::Program p{.hash = 0x7e57c,
                          .buffers = {{.from = From::Slot, .slot = {SlotKind::Constant, 0}}, {.from = From::Slot, .slot = {SlotKind::View, 1}}},
                          .images = {{.known = true, .slot = {SlotKind::View, 0}, .shape = vk::ImageViewType::e2D},
                                     {.known = true, .slot = {SlotKind::WriteView, 0}, .shape = vk::ImageViewType::e2D, .written = true}},
                          .samplers = {{.known = true, .slot = 0}},
                          .group_width = 8};
    using Type = vk::DescriptorType;
    std::array<vk::DescriptorSetLayoutBinding, 5> bindings;
    u32 at = 0;
    for (const Type type : {Type::eStorageBuffer, Type::eStorageBuffer, Type::eSampledImage, Type::eStorageImage, Type::eSampler}) {
        bindings[at] = {at, type, 1, vk::ShaderStageFlagBits::eCompute};
        ++at;
    }
    vk::DescriptorSetLayout set;
    Layout(bindings, vk::ShaderStageFlagBits::eCompute, set, p.layout);
    const auto made = Vkb::Device::Instance().GetDevice().createComputePipeline(
        {}, {.stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = Module(REPLAY_TEST_COMP), .pName = "main"}, .layout = p.layout});
    CHECK(made.result == vk::Result::eSuccess);
    p.pipeline = made.value;
    return p;
}

/// The replay has its own table of the formats a vertex can have: every entry has to be the format the device layer gives the same number
void CheckVertexFormats() {
    u32 known = 0;
    for (u32 dxgi = 0; dxgi < 256; ++dxgi) {
        if (!Core::Replay::Formats::Known(dxgi)) {
            continue;
        }
        ++known;
        u32 data = 0, number = 0;
        Core::NativeDraw::VertexFormatOf(dxgi, data, number);
        const vk::Format is = Vk::Convert::SurfaceFormat(data, number);
        const vk::Format should = dxgi == 7 ? vk::Format::eR32G32B32Uint : dxgi == 8 ? vk::Format::eR32G32B32Sint : Formats::Color(dxgi); // (no texture has 7 or 8)
        if (is != should || is == vk::Format::eUndefined) {
            std::fprintf(stderr, "vertex format %u is %s, should be %s\n", dxgi, vk::to_string(is).c_str(), vk::to_string(should).c_str());
            Leave(1);
        }
    }
    CHECK(known > 30 && !Core::Replay::Formats::Known(0) && !Core::Replay::Formats::Known(1000));
}

/// The state a draw sets itself is the same list as for the game's draws (native_vkb_pipeline.cpp)
Draws::Program DrawProgram() {
    const Vk::Context& card = Vkb::Device::Instance();
    using Stage = vk::ShaderStageFlagBits;
    Draws::Program p{.push_descriptors = true,
                     .vertex = {.hash = 0x7e57f},
                     .pixel = {.hash = 0x7e571, .buffers = {{.from = From::Slot, .slot = {SlotKind::Constant, 0}}}},
                     .has_pixel = true,
                     .inputs = {{.known = true, .element = 0}},
                     .color_formats = {vk::Format::eR8G8B8A8Unorm},
                     .color_count = 1,
                     .color_mask = 1,
                     .card_adds_first_vertex = true};
    p.write_masks[0] = vk::FlagTraits<vk::ColorComponentFlagBits>::allFlags;
    const vk::DescriptorSetLayoutBinding constants{0, vk::DescriptorType::eStorageBuffer, 1, Stage::eFragment};
    Layout({&constants, 1}, Stage::eVertex | Stage::eTessellationControl | Stage::eTessellationEvaluation | Stage::eGeometry | Stage::eFragment, p.set_layout, p.layout);
    const std::array stages{vk::PipelineShaderStageCreateInfo{.stage = Stage::eVertex, .module = Module(REPLAY_TEST_VERT), .pName = "main"},
                            vk::PipelineShaderStageCreateInfo{.stage = Stage::eFragment, .module = Module(REPLAY_TEST_FRAG), .pName = "main"}};
    const vk::VertexInputBindingDescription corners{0, CornerBytes, vk::VertexInputRate::eVertex}; // (for a card on which a draw cannot set these itself)
    const vk::VertexInputAttributeDescription corner{0, 0, vk::Format::eR32G32Sfloat, 0};
    const vk::PipelineVertexInputStateCreateInfo vertices{
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &corners, .vertexAttributeDescriptionCount = 1, .pVertexAttributeDescriptions = &corner};
    const vk::PipelineInputAssemblyStateCreateInfo assembly{.topology = vk::PrimitiveTopology::eTriangleList};
    const vk::PipelineViewportStateCreateInfo viewport{};
    const vk::PipelineRasterizationStateCreateInfo rasterizer{.lineWidth = 1.0f};
    const vk::PipelineMultisampleStateCreateInfo multisample{.rasterizationSamples = vk::SampleCountFlagBits::e1};
    const vk::PipelineColorBlendAttachmentState blend_target{.colorWriteMask = p.write_masks[0]};
    const vk::PipelineColorBlendStateCreateInfo blend{.attachmentCount = 1, .pAttachments = &blend_target};
    using D = vk::DynamicState;
    std::vector<D> own{D::eViewportWithCount, D::eScissorWithCount, D::eBlendConstants, D::eDepthTestEnable, D::eDepthWriteEnable, D::eDepthCompareOp,
                       D::eDepthBiasEnable, D::eDepthBias, D::eStencilTestEnable, D::eStencilReference, D::eStencilCompareMask, D::eStencilWriteMask, D::eStencilOp,
                       D::eCullMode, D::eFrontFace, D::eRasterizerDiscardEnable, D::eLineWidth, D::ePrimitiveRestartEnable};
    if (card.IsDepthBoundsSupported()) {
        own.insert(own.end(), {D::eDepthBoundsTestEnable, D::eDepthBounds});
    }
    if (card.IsDynamicColorWriteMaskSupported()) {
        own.push_back(D::eColorWriteMaskEXT);
    }
    if (card.IsVertexInputDynamicState()) {
        own.push_back(D::eVertexInputEXT);
    }
    const vk::PipelineDynamicStateCreateInfo dynamic{.dynamicStateCount = static_cast<u32>(own.size()), .pDynamicStates = own.data()};
    const vk::PipelineRenderingCreateInfo targets{.colorAttachmentCount = 1, .pColorAttachmentFormats = p.color_formats.data()};
    const auto made = card.GetDevice().createGraphicsPipeline({}, {.pNext = &targets,
                                                                   .stageCount = static_cast<u32>(stages.size()),
                                                                   .pStages = stages.data(),
                                                                   .pVertexInputState = &vertices,
                                                                   .pInputAssemblyState = &assembly,
                                                                   .pViewportState = &viewport,
                                                                   .pRasterizationState = &rasterizer,
                                                                   .pMultisampleState = &multisample,
                                                                   .pColorBlendState = &blend,
                                                                   .pDynamicState = &dynamic,
                                                                   .layout = p.layout});
    CHECK(made.result == vk::Result::eSuccess);
    p.pipeline = made.value;
    return p;
}

constexpr u32 Width = 64, Height = 48;
/// What the frame below puts where
std::array<int, 3> Expected(u32 x, u32 y) {
    if (x >= 48 && y >= 8 && y < 40) {
        return {200, 100, 50}; // the draw, which the antialiasing moved 8 to the right
    }
    if (x < 32 && y < 32) { // the two dispatches
        const u32 cell = (y % 16) / 8 * 4 + x / 8;
        return {y < 16 ? 51 : 102, static_cast<int>(10 + 20 * cell), y < 16 ? 70 : 140};
    }
    return {0, 0, 255}; // the clear
}

} // namespace

int main() {
    if (std::getenv("TLG_TEST_NO_GPU") != nullptr) {
        std::puts("skipped: TLG_TEST_NO_GPU is set");
        return 77;
    }
    // The frame below writes a copy's source after the call and expects the card to read it at the queue's submit. The default (2) sends work in the order of the calls and holds only what the
    // game is known to change afterwards (its Map copies, the physics' queue). The setting is read before main: CMakeLists.txt gives it to the test.
    if (const char* release = std::getenv("TLG_VKB_RELEASE_AT_SUBMIT"); release == nullptr || std::strcmp(release, "1") != 0) {
        std::puts("replay-test: run it with TLG_VKB_RELEASE_AT_SUBMIT=1, as ctest does");
        return 1;
    }
    for (const auto& [name, value] : {std::pair{"TLG_VKB_AA", "off"}, {"TLG_TRACE_FRAME", "2"}}) {
        SetSwitch(name, value);
    }
    std::string error;
    if (!Core::Replay::HasCard(error)) {
        std::printf("skipped: %s\n", error.c_str());
        return 77;
    }
    // Not "replay-test": ctest runs the test in the folder that holds this program, and on Linux the
    // program file has that very name (no .exe), so clearing the folder deleted the program itself.
    const std::filesystem::path folder = std::filesystem::current_path() / "replay-test-run";
    std::error_code in_use;
    std::filesystem::remove_all(folder, in_use);
    CHECK(!in_use);
    std::filesystem::create_directories(folder);
    std::filesystem::current_path(folder); // the recorder writes to log/ there

    Memory::Note(FirstBlock, MemoryBytes);
    CHECK(Memory::Build(error));
    if (!Core::Replay::OpenCard(-1, error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        Leave(1);
    }
    Core::Replay::Formats::Open(); // the draw below looks its vertex format up
    CheckVertexFormats();
    NoScreen screen;
    Interface& device = Tracing::Recorder(screen);
    TestPrograms programs{*Programs::source};
    Programs::source = &programs;

    // ---- what is there before the frame: nothing of it is in the recorded calls
    const TextureId picture{101}, source{102};
    const ViewId picture_target{111}, picture_write{112}, source_target{113}, source_read{114}, greens_read{115};
    const BufferId greens{121}, corners{122};
    const StateId point{131}, corner_layout{132};
    constexpr u32 Rgba8 = 28, Scene = 26; // (the format of the game's 3D scene)
    const auto texture = [&](TextureId id, u32 width, u32 height, u32 format, u32 bind) {
        DONE(device.CreateTexture({.id = id, .kind = TextureKind::Texture2D, .width = width, .height = height, .depth = 1, .mips = 1, .layers = 1, .format = format, .bind = bind}));
    };
    texture(picture, Width, Height, Rgba8, BindRenderTarget | BindUnorderedAccess | BindShaderResource);
    texture(source, 32, 32, Scene, BindRenderTarget | BindShaderResource);
    const auto view = [&](ViewId id, ViewKind kind, TextureId of) {
        DONE(device.CreateView({.id = id, .kind = kind, .texture = of, .format = of == source ? Scene : Rgba8, .whole = true}));
    };
    view(picture_target, ViewKind::RenderTarget, picture);
    view(picture_write, ViewKind::UnorderedAccess, picture);
    view(source_target, ViewKind::RenderTarget, source);
    view(source_read, ViewKind::ShaderResource, source);
    const MemoryRange greens_memory = Range(Greens, 64);
    DONE(device.CreateBuffer({.id = greens, .memory = greens_memory, .bind = BindShaderResource}));
    DONE(device.CreateView({.id = greens_read, .kind = ViewKind::ShaderResource, .buffer = greens, .whole = true}));
    DONE(device.CreateSampler({.id = point, .address = {2, 2, 2}, .max_anisotropy = 1, .max_lod = 1000.0f}));
    const MemoryRange corners_memory = Range(Corners, 3 * CornerBytes);
    DONE(device.CreateBuffer({.id = corners, .memory = corners_memory, .bind = BindVertexBuffer}));
    const std::array elements{VertexElement{.slot = 0, .offset = CornerAt, .format = 16}}; // two floats
    DONE(device.CreateVertexLayout({.id = corner_layout, .elements = elements}));
    const Dispatches::Program compute = ComputeProgram();
    const Draws::Program drawing = DrawProgram();

    DONE(device.ClearColor(GraphicsQueue, source_target, {0.2f, 0.0f, 0.0f, 1.0f}));
    DONE(device.ClearColor(GraphicsQueue, picture_target, {1.0f, 1.0f, 1.0f, 1.0f}));
    Tracing::NoteShown(picture);
    for (u32 i = 0; i < 2; ++i) {
        DONE(device.Submit(GraphicsQueue, 0));
        DONE(device.Present({}));
    }

    // ---- the recorded frame
    for (u32 i = 0; i < 8; ++i) {
        Words(GreensSource)[i] = 77;
        Words(Greens)[i] = 255; // (the copy has to come before the dispatches)
    }
    DONE(device.ClearColor(GraphicsQueue, picture_target, {0.0f, 0.0f, 1.0f, 1.0f}));
    DONE(device.CopyRange(GraphicsQueue, greens_memory.address, Range(GreensSource, 32)));
    // Another queue reads a larger piece around the same memory, by a later call but on the card earlier: it finds what was there before the game wrote it.
    // In the file its contents stand behind the ones above, and the copy above has to get its own all the same.
    DONE(device.CopyRange(AsyncQueue, Range(Unused, 0).address, Range(GreensSource, 0x100)));
    DONE(device.Submit(AsyncQueue, 0));
    Vkb::Stream::Drain();
    Vkb::Stream::Wait(Vkb::Stream::LastValue());
    for (u32 i = 0; i < 8; ++i) {
        Words(GreensSource)[i] = 10 + 20 * i;
    }

    const std::array constants{BufferBinding{.slot = 0, .memory = Range(Constants, 16)}};
    const std::array views{ViewBinding{.slot = 0, .view = source_read},
                           ViewBinding{.slot = 1, .view = greens_read, .buffer = greens, .memory = greens_memory, .size = greens_memory.bytes}};
    const std::array write_views{ViewBinding{.slot = 0, .view = picture_write}};
    const std::array samplers{SamplerBinding{.slot = 0, .sampler = point}};
    const DispatchState dispatch{.program = {.value = reinterpret_cast<u64>(&compute)},
                                 .compute = {.shader = {141}, .constants = constants, .views = views, .samplers = samplers, .write_views = write_views}};
    const std::array<u32, 3> upper{0, 0, 70}, lower{0, 16, 140};
    std::ranges::copy(upper, Words(Constants));
    DONE(device.Dispatch(GraphicsQueue, dispatch, {.x = 4, .y = 2, .z = 1}));
    std::ranges::copy(lower, Words(Constants)); // as the game does: the same memory, before the first dispatch ran
    screen.scene = source_target;
    DONE(device.Dispatch(GraphicsQueue, dispatch, {.x = 4, .y = 2, .z = 1}));
    std::ranges::fill_n(Words(Constants), 3, 0);

    const std::array<u32, 3> colour{200, 100, 50};
    std::ranges::copy(colour, Words(PixelConstants));
    const std::array pixel_constants{BufferBinding{.slot = 0, .memory = Range(PixelConstants, 16)}};
    const std::array<std::array<float, 2>, 3> places{{{-1.0f, -1.0f}, {3.0f, -1.0f}, {-1.0f, 3.0f}}};
    for (u32 i = 0; i < places.size(); ++i) {
        std::memcpy(Words(Corners + i * CornerBytes + CornerAt), places[i].data(), sizeof(places[i]));
    }
    const std::array vertex_buffers{BufferBinding{.slot = 0, .buffer = corners, .memory = corners_memory, .stride = CornerBytes}};
    VkbVulkan::FixedState fixed{.viewport_count = 1, .front_face = vk::FrontFace::eClockwise, .line_width = 1.0f, .color_enabled = true};
    fixed.viewports[0] = vk::Viewport{40.0f, 8.0f, 24.0f, 32.0f, 0.0f, 1.0f};
    fixed.scissors[0] = vk::Rect2D{{40, 8}, {24, 32}};
    fixed.target_write_mask[0] = 0xf;
    DrawState draw{.program = {.value = reinterpret_cast<u64>(&drawing), .state = reinterpret_cast<u64>(&fixed)},
                   .vertex = {.shader = {142}},
                   .pixel = {.shader = {143}, .constants = pixel_constants},
                   .vertex_layout = corner_layout,
                   .vertex_buffers = vertex_buffers,
                   .topology = 4,
                   .viewport = {40.0f, 8.0f, 24.0f, 32.0f}};
    draw.targets[0] = picture_target;
    Decisions::given = Decisions::Look{.jittered = true, .jitter = {8.0f, 0.0f}}; // as if the antialiasing had decided it
    DONE(device.Draw(GraphicsQueue, draw, {.kind = DrawKind::Auto, .count = 3}));
    Decisions::given.reset();
    DONE(device.Submit(GraphicsQueue, 0));
    DONE(device.Present({}));

    // ---- later frames, until the file is written; the next one spoils the picture, which must not reach the file
    const std::filesystem::path trace = folder / "log" / "arico_frame_2.trace";
    for (u32 i = 0; i < 300 && !std::filesystem::exists(trace); ++i) {
        DONE(device.ClearColor(GraphicsQueue, picture_target, {1.0f, 1.0f, 1.0f, 1.0f}));
        DONE(device.Submit(GraphicsQueue, 0));
        Vkb::Stream::Drain();
        Vkb::Stream::Wait(Vkb::Stream::LastValue());
        DONE(device.Present({}));
    }
    CHECK(std::filesystem::exists(trace));

    // ---- played by the tool: the same as the recorder's picture, and both as they have to be
    CHECK(RunTool({"--info", "log/arico_frame_2.trace"}) == 0);
    CHECK(RunTool({"log/arico_frame_2.trace", "replayed.png", "--recorded", "recorded.png"}) == 0);
    std::ifstream text{"tool.txt"};
    const std::string said{std::istreambuf_iterator<char>{text}, {}};
    CHECK(said.contains("picture before anti-aliasing: the same as in the game")); // (the scene is red 0.2 there, 0.4 behind it)
    CHECK(said.contains("finished picture (what came out of the anti-aliasing is taken from the file): the same as in the game"));
    CHECK(!said.contains("to the last bit"));
    for (const char* name : {"recorded.png", "replayed.png"}) {
        TlgPng::Image image;
        CHECK(TlgPng::LoadRgba(name, image));
        CHECK(image.width == static_cast<int>(Width) && image.height == static_cast<int>(Height));
        for (u32 y = 0; y < Height; ++y) {
            for (u32 x = 0; x < Width; ++x) {
                const unsigned char* const is = &image.rgba[(y * Width + x) * 4];
                const std::array<int, 3> should = Expected(x, y);
                if (is[0] != should[0] || is[1] != should[1] || is[2] != should[2]) {
                    std::fprintf(stderr, "%s: at %u, %u is %d %d %d, should be %d %d %d\n", name, x, y, is[0], is[1], is[2], should[0], should[1], should[2]);
                    Leave(1);
                }
            }
        }
    }
    std::puts("replay-test: recorded and replayed, the picture is as expected");
    Leave(0);
}
