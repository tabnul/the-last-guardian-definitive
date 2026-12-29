// SPDX-License-Identifier: GPL-2.0-or-later
// What the renderer asks of the menu and the key pictures, answered by them.
#include "plug_in.h"

#include <utility>

#include "arico/output/menu_layer.h"
#include "arico/vk/key_pictures.h"
#include "tlg_keycaps.h"
#include "tlg_overlay.h"
#include "tlg_perf_stats.h"

namespace TlgUi {
namespace {

struct Menu final : Core::Output::MenuLayer {
    void SetQueueMutex(std::mutex* mutex) override { TlgOverlay::SetQueueMutex(mutex); }
    void Init(const Core::Output::MenuDevice& device, vk::Format format, u32 image_count) override { TlgOverlay::Init(device, format, image_count); }
    void SetStatsDevice(Core::Output::MenuDeviceFigures device) override {
        TlgOverlay::SetStatsDevice(TlgPerfStats::Device{
            .name = std::move(device.name),
            .can_report_memory = std::move(device.can_report_memory),
            .memory_used = std::move(device.memory_used),
            .memory_budget = std::move(device.memory_budget),
        });
    }
    void StartRamWatch(bool line_every_5s) override { TlgPerfStats::StartRamWatch(line_every_5s); }
    void SetColorFormat(vk::Format format) override { TlgOverlay::SetColorFormat(format); }
    void SetPicture(s32 x, s32 y, u32 width, u32 height) override { TlgOverlay::SetPicture(x, y, width, height); }
    bool Visible() override { return TlgOverlay::Visible(); }
    void Render(vk::CommandBuffer cmdbuf, vk::ImageView view, vk::Extent2D extent) override { TlgOverlay::Render(cmdbuf, view, extent); }
    bool TakeScreenshotRequest() override { return TlgOverlay::TakeScreenshotRequest(); }
    void SetPresentingGenerated(bool generated) override { TlgOverlay::SetPresentingGenerated(generated); }
    void SetFrameGenerationName(const char* name) override { TlgOverlay::SetFrameGenerationName(name); }
    bool CapturesInput() override { return TlgOverlay::CapturesInput(); }
    void NoteBackendAa(const char* name) override { TlgOverlay::NoteBackendAa(name); }
    void Notice(const std::string& text, float seconds) override { TlgOverlay::Notice(text, seconds); }
    void SaveToast(int kind) override { TlgOverlay::SaveToast(kind); }
};

struct KeyDrawings final : Core::Vk::KeyPictures {
    u32 Version() override { return TlgKeycaps::Version(); }
    bool Picture(int slot, std::vector<u8>& rgba) override { return TlgKeycaps::Picture(slot, rgba); }
};

Menu menu;
KeyDrawings key_drawings;

} // namespace

void PlugIn() {
    Core::Output::SetMenuLayer(&menu);
    Core::Vk::SetKeyPictures(&key_drawings);
}

} // namespace TlgUi
