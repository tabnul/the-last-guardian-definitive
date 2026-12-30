// SPDX-License-Identifier: GPL-2.0-or-later
// The recorded-frame file: written and read back it is the same; another version, a cut or a damaged file is refused and told why. And every call of the device interface comes
// out of the replay's reader with the arguments the recorder's writer got.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>

#include "arico/diag/trace_file.h"
#include "tools/replay/trace_play.h"
#include "tools/replay/trace_reader.h"

// (in this namespace, so that `Fields` is found for it)
namespace Core::Trace {
/// Gives every field another value, with the same `Fields` the writer and the reader use
struct Fill {
    static constexpr bool Reads = true;
    u32 next{1};
    std::vector<std::shared_ptr<void>> kept;

    template <class T>
    void Raw(T& value) {
        ++next;
        if constexpr (std::is_enum_v<T>) {
            value = static_cast<T>(next % 4);
        } else {
            value = static_cast<T>(next);
        }
    }
    void Flag(bool& value) { value = (++next % 2) != 0; }
    void Address(u64& address, u64) { address = 0x10'0000'0000 + 0x100 * ++next; }
    void Range(Device::MemoryRange& range) { Address(range.address, 0), range.bytes = ++next; }
    template <class T>
    void List(std::span<const T>& items) {
        const auto list = std::make_shared<std::vector<T>>(3);
        for (T& item : *list) {
            Row(*this, item);
        }
        items = *list, kept.push_back(list);
    }
};
} // namespace Core::Trace

using namespace Core;
using Trace::Fill;
using Device::Result;

namespace {

/// Writes down every call it gets, as the recorder does
struct Echo final : Device::Interface {
    std::vector<u8> bytes;
    std::vector<u8> fixed;

    template <Device::Call call>
    Result Keep(const Trace::Arguments<call>& a) {
        bytes = Trace::PackCall<call>(Result::Done, a);
        return Result::Done;
    }
#define KEEP(name, ...) return Keep<Device::Call::name>({__VA_ARGS__})
    Result CreateBuffer(const Device::BufferDescription& d) override { KEEP(CreateBuffer, d); }
    Result CreateTexture(const Device::TextureDescription& d) override { KEEP(CreateTexture, d); }
    Result CreateView(const Device::ViewDescription& d) override { KEEP(CreateView, d); }
    Result CreateSampler(const Device::SamplerDescription& d) override { KEEP(CreateSampler, d); }
    Result CreateBlendState(const Device::BlendDescription& d) override { KEEP(CreateBlendState, d); }
    Result CreateRasterizerState(const Device::RasterizerDescription& d) override { KEEP(CreateRasterizerState, d); }
    Result CreateDepthStencilState(const Device::DepthStencilDescription& d) override { KEEP(CreateDepthStencilState, d); }
    Result CreateVertexLayout(const Device::VertexLayoutDescription& d) override { KEEP(CreateVertexLayout, d); }
    Result CreateShader(const Device::ShaderDescription& d) override { KEEP(CreateShader, d); }
    Result Destroy(u64 id) override { KEEP(Destroy, id); }
    Result MapBuffer(const Device::BufferMap& map) override { KEEP(MapBuffer, map); }
    Result UnmapBuffer(const Device::MemoryRange& memory) override { KEEP(UnmapBuffer, memory); }
    Result WriteBuffer(const Device::BufferWrite& write) override { KEEP(WriteBuffer, write); }
    Result ShareBuffer(Device::BufferId buffer) override { KEEP(ShareBuffer, buffer); }
    Result MoveRange(u64 to, u64 from, u64 count) override { KEEP(MoveRange, to, from, count); }
    Result ClearColor(Device::QueueId q, Device::ViewId view, const std::array<float, 4>& color) override { KEEP(ClearColor, q, view, color); }
    Result ClearDepthStencil(Device::QueueId q, Device::ViewId view, bool depth, bool stencil, float d, u8 s) override { KEEP(ClearDepthStencil, q, view, depth, stencil, d, s); }
    Result FillRange(Device::QueueId q, const Device::MemoryRange& to, u32 value) override { KEEP(FillRange, q, to, value); }
    Result FillPattern(Device::QueueId q, const Device::MemoryRange& to, const Device::MemoryRange& pattern) override { KEEP(FillPattern, q, to, pattern); }
    Result CopyRange(Device::QueueId q, u64 to, const Device::MemoryRange& from) override { KEEP(CopyRange, q, to, from); }
    Result CopySubresource(Device::QueueId q, Device::TextureId to, u32 i, Device::TextureId from, u32 j) override { KEEP(CopySubresource, q, to, i, from, j); }
    Result CopyTexture(Device::QueueId q, Device::TextureId to, Device::TextureId from) override { KEEP(CopyTexture, q, to, from); }
    Result CopyTextureLayer(Device::QueueId q, Device::TextureId to, u32 i, Device::TextureId from, u32 j, u32 mip) override { KEEP(CopyTextureLayer, q, to, i, from, j, mip); }
    Result CopyCounter(Device::QueueId q, u64 to, u32 counter) override { KEEP(CopyCounter, q, to, counter); }
    Result Draw(Device::QueueId q, const Device::DrawState& state, const Device::DrawArguments& a) override {
        assert(state.program.state == fixed.size());
        KEEP(Draw, q, state, a, fixed);
    }
    Result Dispatch(Device::QueueId q, const Device::DispatchState& state, const Device::DispatchArguments& a) override { KEEP(Dispatch, q, state, a); }
    Result BeginOcclusionQuery(Device::QueueId q, u64 result) override { KEEP(BeginOcclusionQuery, q, result); }
    Result EndOcclusionQuery(Device::QueueId q, u64 result) override { KEEP(EndOcclusionQuery, q, result); }
    u64 BeginLabelUnit(u64 label) override {
        (void)Keep<Device::Call::BeginLabelUnit>({label, unit});
        return unit;
    }
    Result Signal(Device::QueueId q, const NativeSync::Fence& fence, u64 u) override { KEEP(Signal, q, fence, u); }
    Result WriteLabel(Device::QueueId q, u64 label, std::span<const u32> words, u64 u) override { KEEP(WriteLabel, q, label, words, u); }
    Result Wait(Device::QueueId q, u64 label) override { KEEP(Wait, q, label); }
    Result CopyDma(Device::QueueId q, const NativeSync::DmaCopy& copy) override { KEEP(CopyDma, q, copy); }
    Result Submit(Device::QueueId q, u32 pipe) override { KEEP(Submit, q, pipe); }
    // UpdateTexture, WriteTexture, ReadTexture, PrepareReadback, LoadMemory, MoveTexture and Present are never made by the replay: NotBuilt here
#undef KEEP
    u64 unit{77};
};

template <Device::Call call>
void RoundTrip(u32 seed) {
    Fill fill;
    fill.next = seed;
    Trace::Arguments<call> a;
    a.Go(fill);
    Echo echo;
    u64 label_unit = 0;
    if constexpr (requires { a.unit; }) {
        label_unit = a.unit = echo.unit;
    }
    if constexpr (call == Device::Call::Draw) {
        echo.fixed.assign(a.fixed.begin(), a.fixed.end());
    }
    if constexpr (call == Device::Call::Signal) {
        a.fence.interrupt = false; // the one field the replay changes
    }
    const std::vector<u8> block = Trace::PackCall<call>(Result::Done, a);

    Trace::Player player{echo, {}};
    player.fixed_state = [](std::span<const u8> bytes) { return bytes.size(); };
    Trace::Player::Made made;
    std::string error;
    if (label_unit != 0 && call != Device::Call::BeginLabelUnit) {
        assert(player.PlayCall(Trace::PackCall<Device::Call::BeginLabelUnit>(Result::Done, {0x1000, label_unit}), made, error));
    }
    echo.bytes.clear();
    const bool read = player.PlayCall(block, made, error);
    if (!read) {
        std::fprintf(stderr, "%s: %s\n", Device::Counts(call).name, error.c_str());
    }
    assert(read && made.call == call && made.recorded == Result::Done);
    if (made.left_out) {
        assert(echo.bytes.empty() && Trace::Player::LeftOut(call) != nullptr);
    } else {
        assert(made.answer == Result::Done && echo.bytes == block);
    }
    // one byte less or more: refused, and nothing is called
    echo.bytes.clear();
    std::vector<u8> cut{block.begin(), block.end() - 1}, longer = block;
    longer.push_back(0);
    assert(!player.PlayCall(cut, made, error) && error.find(Device::Counts(call).name) != std::string::npos);
    assert(!player.PlayCall(longer, made, error) && echo.bytes.empty());

    // every address goes through `place`, and only addresses do
    std::set<u64> seen;
    Trace::Player finds{echo, [&](u64 address, u64) {
                            assert(address >= 0x10'0000'0000);
                            seen.insert(address);
                            return address;
                        }};
    finds.fixed_state = player.fixed_state;
    assert(finds.PlayCall(block, made, error));
    if constexpr (call == Device::Call::CopyRange || call == Device::Call::MoveRange || call == Device::Call::FillPattern) {
        assert(seen.size() == 2);
    }
    if constexpr (call == Device::Call::Draw) {
        // two stages of 3 constants, 3 views and 3 written views, 3 vertex buffers, the index buffer and the indirect arguments
        assert(seen.size() == 2 * 9 + 3 + 1 + 1);
    }
}

void AllCalls() {
    for (u32 seed = 1; seed < 9; ++seed) { // (several: the enum values go round)
#define X(name) RoundTrip<Device::Call::name>(seed);
        TLG_DEVICE_CALLS(X)
#undef X
    }
    Echo echo;
    Trace::Player player{echo, {}};
    Trace::Player::Made made;
    std::string error;
    const std::vector<u8> unknown{0xf0, 0};
    assert(!player.PlayCall(unknown, made, error) && error.find("unknown") != std::string::npos);
    assert(!player.PlayObject(unknown, error) && !player.PlayObject({}, error));
}

template <class T>
void OneObject(Trace::ObjectKind kind, Device::Call call) {
    Fill fill;
    T d;
    Trace::Row(fill, d);
    Trace::Pack block;
    block.Raw(kind);
    Trace::Put(block, d);
    Echo echo;
    Trace::Player player{echo, {}};
    std::string error;
    assert(player.PlayObject(block.bytes, error));
    assert(echo.bytes.size() == block.bytes.size() + 1 && echo.bytes[0] == static_cast<u8>(call));
    assert(std::memcmp(echo.bytes.data() + 2, block.bytes.data() + 1, block.bytes.size() - 1) == 0);
    block.bytes.pop_back();
    assert(!player.PlayObject(block.bytes, error));
}

std::vector<u8> Load(const std::filesystem::path& path) {
    std::ifstream in{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{in}, {}};
}

void FileFormat() {
    const auto path = std::filesystem::temp_directory_path() / "tlg-trace-file-test.trace";
    std::vector<Trace::Record> records;
    for (u32 n = 0; n < 20; ++n) { // lengths 0..19: with and without filling up to 8
        std::vector<u8> bytes(n);
        for (u32 i = 0; i < n; ++i) {
            bytes[i] = static_cast<u8>(n * 7 + i);
        }
        records.push_back({n % 2 == 0 ? Trace::Block::Call : Trace::Block::Memory, bytes});
    }
    std::string error;
    assert(Trace::WriteFile(path.string(), 1234, records, error));
    assert(!std::filesystem::exists(path.string() + ".part"));

    Trace::File file;
    assert(Trace::ReadFile(path.string(), file, error));
    assert(file.header.frame == 1234 && file.header.version == Trace::Version && file.blocks.size() == records.size());
    for (size_t i = 0; i < records.size(); ++i) {
        assert(file.blocks[i].kind == records[i].kind);
        assert(std::vector<u8>(file.blocks[i].bytes.begin(), file.blocks[i].bytes.end()) == records[i].bytes);
    }

    const std::vector<u8> good = Load(path);
    const auto refused = [&](std::vector<u8> bytes, const char* words) {
        Trace::File out;
        std::string why;
        const bool taken = Trace::Parse(std::move(bytes), out, why);
        if (taken || why.find(words) == std::string::npos || !out.blocks.empty()) {
            std::fprintf(stderr, "expected a refusal with \"%s\", got %s \"%s\"\n", words, taken ? "none" : "", why.c_str());
            assert(false);
        }
    };
    refused({}, "only 0 bytes");
    auto other = good;
    other[0] = 'X';
    refused(other, "not a recorded frame");
    other = good, other[8] = Trace::Version + 1;
    refused(other, "version");
    other = good, other[good.size() / 2] ^= 1;
    refused(other, "damaged");
    // cut anywhere: always refused, never read past the end
    for (size_t bytes = 0; bytes < good.size(); ++bytes) {
        Trace::File out;
        std::string why;
        assert(!Trace::Parse({good.begin(), good.begin() + static_cast<ptrdiff_t>(bytes)}, out, why) && !why.empty() && out.blocks.empty());
    }
    refused({good.begin(), good.end() - 40}, "cut off");
    // one changed bit anywhere but in the header's frame number and in the filling: refused
    size_t taken = 0;
    for (size_t at = 0; at < good.size(); ++at) {
        auto damaged = good;
        damaged[at] ^= 0x10;
        Trace::File out;
        std::string why;
        taken += Trace::Parse(std::move(damaged), out, why);
    }
    size_t filling = 16; // the frame number and the reserved word
    for (const auto& record : records) {
        filling += (8 - record.bytes.size() % 8) % 8;
    }
    assert(taken <= filling);
    other = good, other.push_back(0);
    refused(other, "behind");

    assert(!Trace::ReadFile((path / "missing").string(), file, error) && !error.empty());
    assert(!Trace::WriteFile((path / "no-folder" / "x").string(), 1, records, error) && !error.empty());
    std::filesystem::remove(path);
    assert(Trace::Crc32("123456789", 9) == 0xcbf43926);
}

} // namespace

int main() {
    FileFormat();
    AllCalls();
    using Trace::ObjectKind;
    OneObject<Device::BufferDescription>(ObjectKind::Buffer, Device::Call::CreateBuffer);
    OneObject<Device::TextureDescription>(ObjectKind::Texture, Device::Call::CreateTexture);
    OneObject<Device::ViewDescription>(ObjectKind::View, Device::Call::CreateView);
    OneObject<Device::SamplerDescription>(ObjectKind::Sampler, Device::Call::CreateSampler);
    OneObject<Device::BlendDescription>(ObjectKind::Blend, Device::Call::CreateBlendState);
    OneObject<Device::RasterizerDescription>(ObjectKind::Rasterizer, Device::Call::CreateRasterizerState);
    OneObject<Device::DepthStencilDescription>(ObjectKind::DepthStencil, Device::Call::CreateDepthStencilState);
    OneObject<Device::VertexLayoutDescription>(ObjectKind::VertexLayout, Device::Call::CreateVertexLayout);
    OneObject<Device::ShaderDescription>(ObjectKind::Shader, Device::Call::CreateShader);
    std::puts("trace file: ok");
    return 0;
}
