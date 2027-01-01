// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/graphics_driver.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <utility>

#include <fmt/format.h>

#include "arico/binding/game_image.h"
#include "arico/device/device.h"
#include "arico/device/driver_rules.h"
#include "arico/device/driver_work.h"
#include "arico/device/game_screen.h"
#include "arico/device/native_display.h"
#include "arico/device/native_flip.h"
#include "arico/device/native_frame_events.h"
#include "arico/device/native_frame_gate.h"
#include "arico/device/native_sync.h"
#include "arico/diag/native_debug_server.h"
#include "arico/diag/native_framewalk.h"
#include "arico/diag/native_timeline.h"
#include "base/check.h"
#include "base/log.h"
#include "core/libraries/kernel/equeue.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/libs.h"
#include "base/game.h"

namespace Core::GraphicsDriver {

namespace {
namespace Rules = DriverRules;
namespace Kernel = Libraries::Kernel;

void (*g_at_frame)() = [] {}; ///< AtEachFrame

// ---- Calls that only want an answer --------------------------------------------------------------------------------------------------------------------------------

/// A call the port has nothing to do for: always the same answer.
template <s32 answer>
s32 PS4_SYSV_ABI Answer() {
    return answer;
}
constexpr auto Nothing = Answer<Rules::Ok>;
constexpr auto NotAvailable = Answer<Rules::NotAvailable>;
constexpr auto ValidationOff = Answer<Rules::ValidationOff>;

s32 PS4_SYSV_ABI BeginWorkload(u32 stream, u64* workload) {
    if (!workload) {
        return 3;
    }
    *workload = stream < 0x10 ? 1 : 0;
    return stream < 0x10 ? 0 : 1;
}
s32 PS4_SYSV_ABI CreateWorkloadStream(u64 name, u32* stream) {
    if (name == 0 || !stream) {
        return 3;
    }
    *stream = 1;
    return 0;
}
s32 PS4_SYSV_ABI EndWorkload(u64 workload) {
    return workload == 0 ? 2 : ((workload >> 0x38) & 0xff) > 0xf ? 2 : 0;
}

s32 PS4_SYSV_ABI PhysicalUnitMask(s64, s32 logical_mask) { return logical_mask; }

s32 PS4_SYSV_ABI SetGsRingSizes(u32 to_geometry, u32 from_geometry) {
    return Rules::GeometryRing(to_geometry) && Rules::GeometryRing(from_geometry) ? 0 : 0x08000000;
}

s32 PS4_SYSV_ABI SetupMipStatsReport(u64 output, u32 bytes, u8, u8, u32) {
    if (output == 0 || (output & 0xffffff000000003fULL) != 0) {
        return static_cast<s32>(0x80000001u);
    }
    if (bytes < 0x1040 || (bytes & 0x7ff) != 0x40) {
        return static_cast<s32>(0x80000002u);
    }
    return 0;
}

/// The console keeps this ring at the end of the memory reserved for the system.
u64 PS4_SYSV_ABI TessellationRingAddress() {
    constexpr u64 reserved_start = 0x700000000, reserved_bytes = 0x100000000, ring_bytes = 0x10000000;
    return reserved_start + reserved_bytes - ring_bytes;
}

// ---- Calls that wrote into the game's command buffer ----------------------------------------------------------------------------------------------------------------

/// A draw or dispatch the game asks the driver for itself. Nearly all of them never come here, because the engine takes them over at the game's own device; the rest is
/// settled by the hook that let the game's function run (device/driver_work.h).
void NoteWork(const char* name, const void* caller) {
    Device::DriverWork::Note(name, reinterpret_cast<u64>(caller) - NativeDraw::ImageBase());
}
void ReportWork(const Device::DriverWork::Call& call, bool lost, u64 calls) {
    const std::string what = fmt::format("a {} the game wrote into its own command buffer (called from image offset {:#x}, {} so far)", call.kind, call.place, calls);
    if (!lost) {
        LOG_INFO(Lib_GnmDriver, "{} was made by our own copy", what);
        return;
    }
    LOG_ERROR(Lib_GnmDriver, "{} is not drawn", what);
    RareEvents::Note(std::string{"driver_"} + call.kind, fmt::format("called from image offset {:#x}, {} so far", call.place, calls));
}

s32 PS4_SYSV_ABI DispatchDirect(u32* commands, u32 words, u32 x, u32 y, u32 z, u32) {
    NoteWork("dispatch", __builtin_return_address(0));
    return Rules::When(commands && words == 9 && static_cast<s32>(x | y | z) >= 0);
}
s32 PS4_SYSV_ABI DispatchIndirect(u32* commands, u32 words, u32, u32) {
    NoteWork("dispatch_indirect", __builtin_return_address(0));
    return Rules::When(commands && words == 7);
}
s32 PS4_SYSV_ABI DispatchIndirectOnMec(u32* commands, u32 words, u64 arguments, u32) {
    NoteWork("dispatch_indirect_queue", __builtin_return_address(0));
    return commands && words == 8 && arguments != 0 && (arguments & 3) == 0 ? ORBIS_OK : ORBIS_FAIL;
}
s32 PS4_SYSV_ABI DrawIndex(u32* commands, u32 words, u32, u64 indices, u32 flags, u32) {
    NoteWork("draw_index", __builtin_return_address(0));
    return Rules::When(commands && words == 10 && Rules::IndexAddress(indices) && Rules::DrawFlags(flags));
}
s32 PS4_SYSV_ABI DrawIndexAuto(u32* commands, u32 words, u32, u32 flags) {
    NoteWork("draw_auto", __builtin_return_address(0));
    return Rules::When(commands && words == 7 && Rules::DrawFlags(flags));
}
s32 PS4_SYSV_ABI DrawIndexOffset(u32* commands, u32 words, u32, u32, u32) {
    NoteWork("draw_index_offset", __builtin_return_address(0));
    return Rules::When(commands && words == 9);
}
s32 PS4_SYSV_ABI DrawIndirect(u32* commands, u32 words, u32, u32 stage, u32 vertex, u32 instance, u32) {
    NoteWork("draw_indirect", __builtin_return_address(0));
    return Rules::When(commands && words == 9 && stage < Rules::StageCount && Rules::OffsetWords(vertex, instance));
}
s32 PS4_SYSV_ABI DrawIndirectMulti(u32* commands, u32 words, u32, u32, u32 stage, u32 vertex, u32 instance, u32) {
    NoteWork("draw_indirect_multi", __builtin_return_address(0));
    return Rules::When(commands && words == 11 && stage < Rules::StageCount && Rules::OffsetWords(vertex, instance));
}
s32 PS4_SYSV_ABI DrawIndirectCountMulti(u32* commands, u32 words, u32, u32, u64, u32 stage, u32 vertex, u32 instance, u32) {
    NoteWork("draw_indirect_count", __builtin_return_address(0));
    return Rules::When(commands && words == 16 && stage < Rules::StageCount && Rules::OffsetWords(vertex, instance));
}
s32 PS4_SYSV_ABI DrawIndexIndirectMulti(u32* commands, u32 words, u32, u32, u32 stage, u32 vertex, u32 instance, u32) {
    NoteWork("draw_index_indirect_multi", __builtin_return_address(0));
    return Rules::When(commands && words == 11 && Rules::ReadsVertices(stage) && Rules::OffsetWords(vertex, instance));
}
s32 PS4_SYSV_ABI DrawIndexIndirectCountMulti(u32* commands, u32 words, u32, u32, u64, u32 stage, u32 vertex, u32 instance, u32) {
    NoteWork("draw_index_indirect_count", __builtin_return_address(0));
    return Rules::When(commands && words == 16 && Rules::ReadsVertices(stage) && Rules::OffsetWords(vertex, instance));
}

u32 PS4_SYSV_ABI StartState(u32*, u32 words) { return words < Rules::SetupWords ? 0 : Rules::SetupWords; }
u32 PS4_SYSV_ABI StartContext(u32*, u32 words) { return words != Rules::SetupWords ? 0 : Rules::SetupWords; }

template <u32 exact_words>
s32 PS4_SYSV_ABI PlainWords(u32* commands, u32 words) {
    return Rules::When(commands && words == exact_words);
}
template <bool coloured>
s32 PS4_SYSV_ABI Marker(u32* commands, u32 words, const char* text) {
    return Rules::When(commands && text && words == Rules::MarkerWords(text, coloured));
}
s32 PS4_SYSV_ABI SetVgtControl(u32* commands, u32 words, u32 group, u32 partial, u32 switch_at_end) {
    return Rules::When(commands && words == 3 && group < 0x100 && (switch_at_end | partial) < 2);
}

template <u32 least_words, u32 forbidden>
s32 PS4_SYSV_ABI SetShader(u32* commands, u32 words, const u32* registers, u32 modifier) {
    return Rules::When(Rules::ShaderRecord(commands, words, least_words, registers, modifier, forbidden));
}
s32 PS4_SYSV_ABI SetPixelShader(u32* commands, u32 words, const u32* registers) {
    // no registers = no pixel shader
    return Rules::When(commands && words >= 0x28 && (!registers || registers[1] == 0));
}
template <u32 shader_count>
s32 PS4_SYSV_ABI SetEmbeddedShader(u32*, u32, u32 shader, u32) {
    if (shader >= shader_count) {
        LOG_ERROR(Lib_GnmDriver, "the driver has no built-in shader {}", shader);
        return Rules::NotAvailable;
    }
    return Rules::Ok;
}

/// ORD-17: the game's wait for a free display buffer, done here on the processor, where the game asks for it (before the frame's draws). Without it the game can flip a
/// buffer the presenter is still releasing, and the presenter's clearing of the label races with the flip's label write ("Out of order flip IRQ" at a 144 fps limit).
s32 PS4_SYSV_ABI InsertWaitFlipDone(u32*, u32 words, s32, u32 buffer) {
    if (words != 7) {
        return Rules::Refused;
    }
    if (!NativeDisplay::IsFree(buffer)) {
        FrameTimeline::Span wait{FrameTimeline::FlipWait};
        NativeDisplay::WaitFree(buffer);
    }
    NativeDisplay::NoteWaitPassed(buffer);
    return Rules::Ok;
}

// ---- The event queue -------------------------------------------------------------------------------------------------------------------------------------------------

/// A compute queue's release (0 to 6) or the end of the graphics work.
bool IsWorkEvent(u32 id) { return id <= NativeFrameEvents::LastComputeReleaseId || id == NativeFrameEvents::EndOfPipeId; }

s32 PS4_SYSV_ABI AddEqEvent(Kernel::OrbisKernelEqueue handle, u64 id, void* user_data) {
    auto queue = Kernel::GetEqueue(handle);
    if (!queue) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    Kernel::EqueueEvent event{};
    event.event.ident = id;
    event.event.filter = Kernel::OrbisKernelEvent::Filter::GraphicsCore;
    event.event.flags = Kernel::OrbisKernelEvent::Flags::Add;
    event.event.fflags = 0;
    event.event.data = id;
    event.event.udata = user_data;
    queue->AddEvent(event);
    NativeFrameEvents::Subscribe(
        static_cast<u32>(id),
        [queue, id](u32 raised) {
            ASSERT_MSG(raised == static_cast<u32>(id), "event {} raised for the subscriber of event {}", raised, id);
            if (IsWorkEvent(raised)) {
                queue->TriggerEvent(id, Kernel::OrbisKernelEvent::Filter::GraphicsCore, reinterpret_cast<void*>(id)); // the event's data is its kind
            }
        },
        queue);
    return ORBIS_OK;
}
s32 PS4_SYSV_ABI DeleteEqEvent(Kernel::OrbisKernelEqueue handle, u64 id) {
    auto queue = Kernel::GetEqueue(handle);
    if (!queue) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    queue->RemoveEvent(id, Kernel::OrbisKernelEvent::Filter::GraphicsCore);
    NativeFrameEvents::Unsubscribe(static_cast<u32>(id), queue);
    return ORBIS_OK;
}
s32 PS4_SYSV_ABI EqEventType(const Kernel::OrbisKernelEvent* event) { return static_cast<s32>(Kernel::sceKernelGetEventData(event)); }

// ---- Submits, compute queues and flips --------------------------------------------------------------------------------------------------------------------------------

/// One submit, kick or flip at a time: the order of the game's calls is the order of the device's work.
std::mutex g_submit_mutex;

struct ComputeQueue {
    u32* read_pointer{};
    u32 ring_words{};
    u32 next_word{};
    u32 pipe{};
    bool used{};
};
std::array<ComputeQueue, 7 * 8> g_compute_queues{};
/// One for each queue: a doorbell is a register write on the console and waits for nobody. It must not take g_submit_mutex: the flip holds that while the picture's last work goes
/// to the card, that work waits for the physics question in front of it, and the question goes with this very doorbell.
std::array<std::mutex, 7 * 8> g_queue_mutexes{};

s32 PS4_SYSV_ABI MapComputeQueue(u32 pipe, u32 queue, u64 ring_address, u32 ring_words, u32* read_pointer) {
    if (const s32 checked = Rules::ComputeQueue(pipe, queue, ring_address, ring_words, reinterpret_cast<u64>(read_pointer)); checked != Rules::Ok) {
        return checked;
    }
    const std::scoped_lock lock{g_submit_mutex};
    const auto free = std::ranges::find(g_compute_queues, false, &ComputeQueue::used);
    if (free == g_compute_queues.end()) {
        return Rules::WrongQueue;
    }
    const std::scoped_lock queue_lock{g_queue_mutexes[free - g_compute_queues.begin()]};
    *free = {read_pointer, ring_words, 0, pipe, true};
    *read_pointer = 0;
    const s32 number = static_cast<s32>(free - g_compute_queues.begin()) + 1; // the game's queue numbers start at 1
    LOG_INFO(Lib_GnmDriver, "compute pipe {} queue {} is queue number {}", pipe, queue, number);
    return number;
}
s32 PS4_SYSV_ABI MapComputeQueueWithPriority(u32 pipe, u32 queue, u64 ring_address, u32 ring_words, u32* read_pointer, u32) {
    return MapComputeQueue(pipe, queue, ring_address, ring_words, read_pointer);
}
s32 PS4_SYSV_ABI UnmapComputeQueue(u32 number) {
    const std::scoped_lock lock{g_submit_mutex};
    if (number >= 1 && number <= g_compute_queues.size()) {
        const std::scoped_lock queue_lock{g_queue_mutexes[number - 1]};
        g_compute_queues[number - 1] = {};
    }
    return ORBIS_OK;
}

/// A kick of a compute queue: its ring is not read. The game sees it as consumed (its read pointer), and the signals its hooks recorded run in order.
void PS4_SYSV_ABI DingDong(u32 number, u32 next_word) {
    if (number == 0 || number > g_compute_queues.size()) {
        return;
    }
    const u64 start = FrameTimeline::Now();
    const std::scoped_lock lock{g_queue_mutexes[number - 1]};
    if (FrameTimeline::capture_active.load(std::memory_order_relaxed)) {
        const u64 now = FrameTimeline::Now();
        FrameTimeline::Record(FrameTimeline::AscKick, number, now, now - start);
    }
    ComputeQueue& queue = g_compute_queues[number - 1];
    if (!queue.used || next_word == queue.next_word) {
        return;
    }
    queue.next_word = next_word;
    *queue.read_pointer = next_word % queue.ring_words;
    (void)Device::Route(Device::Call::Submit, [&] { return Device::Current().Submit(Device::QueueId{number}, queue.pipe); });
}
void PS4_SYSV_ABI DingDongForWorkload(u32 number, u32 next_word, u64) { DingDong(number, next_word); }

/// The sizes of a submit's command buffers, as the driver checks them.
s32 CheckSizes(u32 count, const u32* draw_bytes, const u32* constant_bytes) {
    for (u32 i = 0; i < count; ++i) {
        if (draw_bytes[i] == 0 || draw_bytes[i] > Rules::LargestBufferBytes || (constant_bytes && constant_bytes[i] > Rules::LargestBufferBytes)) {
            LOG_ERROR(Lib_GnmDriver, "a submit with a command buffer of a wrong size: buffer {} has {} bytes, its constant buffer {}", i, draw_bytes[i],
                      constant_bytes ? constant_bytes[i] : 0);
            return Rules::WrongArgument;
        }
    }
    return Rules::Ok;
}

/// The end of a piece of graphics work: the signals the hooks recorded for the graphics queue run in order.
void SubmitGraphics() {
    (void)Device::Route(Device::Call::Submit, [] { return Device::Current().Submit(Device::GraphicsQueue, 0); });
}

/// Puts the flip into the screen's queue and describes it, with what the game's note asks for besides.
s32 PrepareFlip(const Rules::FlipNote& note, u32 screen, u32 buffer, u32 mode, s64 argument, NativeFlip::Request& request) {
    ASSERT_MSG(buffer != 0xffffffffu, "a flip without a display buffer");
    if (const s32 result = Device::Screen().ShowAfterWork(static_cast<s32>(screen), buffer, argument); result != Device::GameScreen::Ok) {
        const bool full = result == Device::GameScreen::TooManyFlips;
        LOG_ERROR(Lib_GnmDriver, "the flip was refused: {}", full ? "the screen's queue is full" : fmt::format("{:#x}", static_cast<u32>(result)));
        return full ? Rules::FlipQueueFull : result;
    }
    NativeFlip::NoteVariant(note.kind);
    request.video_out_handle = screen;
    request.buffer_index = buffer;
    request.flip_mode = mode;
    request.flip_arg = argument;
    request.display_label = Device::Screen().LabelAddress(buffer);
    request.has_label = note.has_label;
    request.has_fence = note.has_signal;
    if (note.has_label) {
        request.label_address = note.address;
        request.label_value = note.value;
    }
    if (note.has_signal) {
        request.fence.address = note.address;
        request.fence.value = note.value;
        request.fence.source = note.kind == Rules::FlipInterruptLabel ? NativeSync::Source::Immediate32 : NativeSync::Source::None;
        request.fence.interrupt = true;
    }
    return ORBIS_OK;
}

void Present(const NativeFlip::Request& request) {
    (void)Device::Route(Device::Call::Present, [&] { return Device::Current().Present(request); });
}

s32 PS4_SYSV_ABI SubmitAndFlipForWorkload(u32, u32 count, u32* draw_buffers[], u32* draw_bytes, u32* constant_buffers[], u32* constant_bytes, u32 screen, u32 buffer,
                                          u32 mode, s64 argument) {
    FrameWalk::AtSubmit(); // the frame walk freeze (F5): the game's render thread waits here, at a frame boundary
    FrameTimeline::Submitted(FrameTimeline::SubmitFlip);
    g_at_frame(); // frame pacing study: the engine clock at each game frame

    // the frame's note sits in its last command buffer: a flip without a buffer cannot be described
    if (count == 0 || !draw_buffers || !draw_bytes || (constant_bytes && !constant_buffers)) {
        LOG_ERROR(Lib_GnmDriver, "a frame was submitted without its command buffers ({} buffers)", count);
        return Rules::WrongArgument;
    }
    if (const s32 checked = CheckSizes(count, draw_bytes, constant_bytes); checked != Rules::Ok) {
        return checked;
    }
    const u32 words = draw_bytes[count - 1] / 4;
    ASSERT_MSG(words >= Rules::FlipNoteWords, "the frame's last command buffer has no room for the flip note");
    const auto note = Rules::ReadFlipNote(std::span<const u32, Rules::FlipNoteWords>{draw_buffers[count - 1] + words - Rules::FlipNoteWords, Rules::FlipNoteWords});
    ASSERT_MSG(note.found, "the frame's last command buffer does not end with the flip note");
    {
        const std::scoped_lock lock{g_submit_mutex};
        FrameGate::WaitForSlot();
        NativeFlip::Request request;
        if (const s32 result = PrepareFlip(note, screen, buffer, mode, argument, request); result != ORBIS_OK) {
            return result;
        }
        FrameGate::NoteSubmitFlip();
        SubmitGraphics();
        Present(request); // after the frame's signals
    }
    // Frames in flight 0: the game gets its thread back when the frame's end was signalled (outside the submit lock)
    FrameGate::WaitOwnFrame();
    return ORBIS_OK;
}
s32 PS4_SYSV_ABI SubmitAndFlip(u32 count, u32* draw_buffers[], u32* draw_bytes, u32* constant_buffers[], u32* constant_bytes, u32 screen, u32 buffer, u32 mode,
                               s64 argument) {
    return SubmitAndFlipForWorkload(count, count, draw_buffers, draw_bytes, constant_buffers, constant_bytes, screen, buffer, mode, argument);
}

s32 PS4_SYSV_ABI SubmitForWorkload(u32, u32 count, const u32* draw_buffers[], u32* draw_bytes, const u32*[], u32* constant_bytes) {
    if (!draw_buffers || !draw_bytes) {
        LOG_ERROR(Lib_GnmDriver, "a submit without command buffers");
        return Rules::WrongArgument;
    }
    if (const s32 checked = CheckSizes(count, draw_bytes, constant_bytes); checked != Rules::Ok) {
        return checked;
    }
    const std::scoped_lock lock{g_submit_mutex};
    SubmitGraphics();
    return ORBIS_OK;
}
s32 PS4_SYSV_ABI Submit(u32 count, const u32* draw_buffers[], u32* draw_bytes, const u32* constant_buffers[], u32* constant_bytes) {
    return SubmitForWorkload(count, count, draw_buffers, draw_bytes, constant_buffers, constant_bytes);
}

/// A flip without a frame before it (a plain one: the game leaves no note).
s32 PS4_SYSV_ABI FlipAndSubmitDoneForWorkload(u64, u32*, u32 bytes, u32 screen, u32 buffer, u32 mode, s64 argument) {
    if (bytes < 0x100) {
        return Rules::NotEnoughRoom;
    }
    const std::scoped_lock lock{g_submit_mutex};
    NativeFlip::Request request;
    if (const s32 result = PrepareFlip({.found = true, .kind = Rules::FlipPlain}, screen, buffer, mode, argument, request); result != ORBIS_OK) {
        return result;
    }
    Present(request);
    FrameTimeline::Mark(FrameTimeline::SubmitDone, 2 | 8);
    return ORBIS_OK;
}
s32 PS4_SYSV_ABI FlipAndSubmitDone(u32* memory, u32 bytes, u32 screen, u32 buffer, u32 mode, s64 argument) {
    return FlipAndSubmitDoneForWorkload(0, memory, bytes, screen, buffer, mode, argument);
}

s32 PS4_SYSV_ABI SubmitDone() {
    const std::scoped_lock lock{g_submit_mutex};
    FrameTimeline::Mark(FrameTimeline::SubmitDone, 2 | 4);
    return ORBIS_OK;
}

// ---- The list ---------------------------------------------------------------------------------------------------------------------------------------------------------

struct Entry {
    const char* id; ///< the id the game links the function by
    void* function;
};
template <typename Function>
constexpr Entry Row(const char* id, Function* function) {
    return {id, reinterpret_cast<void*>(function)};
}
} // namespace

void AtEachFrame(void (*note)()) { g_at_frame = note; }

void Register(Loader::SymbolsResolver* symbols) {
    const Entry entries[] = {
        Row("b0xyllnVY-I", &AddEqEvent), // sceGnmAddEqEvent
        Row("b08AgtPlHPg", &Answer<1>), // sceGnmAreSubmitsAllowed
        Row("ihxrbsoSKWc", &BeginWorkload), // sceGnmBeginWorkload
        Row("5udAm+6boVg", &CreateWorkloadStream), // sceGnmCreateWorkloadStream
        Row("qpGITzPE+Zc", Nothing), // sceGnmDebugHardwareStatus
        Row("PVT+fuoS9gU", &DeleteEqEvent), // sceGnmDeleteEqEvent
        Row("UtObDRQiGbs", Nothing), // sceGnmDestroyWorkloadStream
        Row("bX5IbRvECXk", &DingDong), // sceGnmDingDong
        Row("byXlqupd8cE", &DingDongForWorkload), // sceGnmDingDongForWorkload
        Row("HHo1BAljZO8", Nothing), // sceGnmDisableMipStatsReport
        Row("0BzLGljcwBo", &DispatchDirect), // sceGnmDispatchDirect
        Row("Z43vKp5k7r0", &DispatchIndirect), // sceGnmDispatchIndirect
        Row("wED4ZXCFJT0", &DispatchIndirectOnMec), // sceGnmDispatchIndirectOnMec
        Row("nF6bFRUBRAU", &StartState), // sceGnmDispatchInitDefaultHardwareState
        Row("HlTPoZ-oY7Y", &DrawIndex), // sceGnmDrawIndex
        Row("GGsn7jMTxw4", &DrawIndexAuto), // sceGnmDrawIndexAuto
        Row("ED9-Fjr8Ta4", &DrawIndirect), // sceGnmDrawIndexIndirect
        Row("thbPcG7E7qk", &DrawIndexIndirectCountMulti), // sceGnmDrawIndexIndirectCountMulti
        Row("5q95ravnueg", &DrawIndexIndirectMulti), // sceGnmDrawIndexIndirectMulti
        Row("jHdPvIzlpKc", Nothing), // sceGnmDrawIndexMultiInstanced
        Row("oYM+YzfCm2Y", &DrawIndexOffset), // sceGnmDrawIndexOffset
        Row("4v+otIIdjqg", &DrawIndirect), // sceGnmDrawIndirect
        Row("cUCo8OvArrw", &DrawIndirectCountMulti), // sceGnmDrawIndirectCountMulti
        Row("f5QQLp9rzGk", &DrawIndirectMulti), // sceGnmDrawIndirectMulti
        Row("yb2cRhagD1I", &StartState), // sceGnmDrawInitDefaultHardwareState350
        Row("im2ZuItabu4", &StartContext), // sceGnmDrawInitToDefaultContextState400
        Row("stDSYW2SBVM", Nothing), // sceGnmDrawOpaqueAuto
        Row("TLV4mswiZ4A", Nothing), // sceGnmDriverCaptureInProgress
        Row("R6z1xM3pW-w", Nothing), // sceGnmDriverTraceInProgress
        Row("d88anrgNoKY", &Answer<Rules::CaptureToolMissing>), // sceGnmDriverTriggerCapture
        Row("Fa3x75OOLRA", &EndWorkload), // sceGnmEndWorkload
        Row("4Mv9OXypBG8", NotAvailable), // sceGnmFindResourcesPublic
        Row("iBt3Oe00Kvc", Nothing), // sceGnmFlushGarlic
        Row("UoYY0DWMC0U", &EqEventType), // sceGnmGetEqEventType
        Row("H7-fgvEutM0", Nothing), // sceGnmGetEqTimeStamp
        Row("oL4hGI1PMpw", Nothing), // sceGnmGetGpuBlockStatus
        Row("tZCSL5ulnB4", Nothing), // sceGnmGetGpuInfoStatus
        Row("iFirFzgYsvw", Nothing), // sceGnmGetLastWaitedAddress
        Row("KnldROUkWJY", Nothing), // sceGnmGetNumTcaUnits
        Row("FFVZcCu3zWU", &Answer<0x800000>), // sceGnmGetOffChipTessellationBufferSize
        Row("QJjPjlmPAL0", NotAvailable), // sceGnmGetOwnerName
        Row("fzJdEihTFV4", Nothing), // sceGnmGetProtectionFaultTimeStamp
        Row("4PKnYXOhcx4", NotAvailable), // sceGnmGetResourceBaseAddressAndSizeInBytes
        Row("O0S96YnD04U", NotAvailable), // sceGnmGetResourceName
        Row("UBv7FkVfzcQ", NotAvailable), // sceGnmGetResourceShaderGuid
        Row("bdqdvIkLPIU", NotAvailable), // sceGnmGetResourceType
        Row("UoBuWAhKk7U", NotAvailable), // sceGnmGetResourceUserData
        Row("nEyFbYUloIM", Nothing), // sceGnmGetShaderProgramBaseAddress
        Row("k7iGTvDQPLQ", Nothing), // sceGnmGetShaderStatus
        Row("ln33zjBrfjk", &TessellationRingAddress), // sceGnmGetTheTessellationFactorRingBufferBaseAddress
        Row("NfvOrNzy6sk", &PlainWords<4>), // sceGnmInsertDingDongMarker
        Row("7qZVNgEu+SY", &PlainWords<6>), // sceGnmInsertPopMarker
        Row("aPIZJTXC+cU", &Marker<true>), // sceGnmInsertPushColorMarker
        Row("W1Etj-jlW7Y", &Marker<false>), // sceGnmInsertPushMarker
        Row("aj3L-iaFmyk", Nothing), // sceGnmInsertSetColorMarker
        Row("jiItzS6+22g", &Marker<false>), // sceGnmInsertSetMarker
        Row("URDgJcXhQOs", Nothing), // sceGnmInsertThreadTraceMarker
        Row("1qXLHIpROPE", &InsertWaitFlipDone), // sceGnmInsertWaitFlipDone
        Row("jg33rEKLfVs", Nothing), // sceGnmIsUserPaEnabled
        Row("26PM5Mzl8zc", Nothing), // sceGnmLogicalCuIndexToPhysicalCuIndex
        Row("RU74kek-N0c", &PhysicalUnitMask), // sceGnmLogicalCuMaskToPhysicalCuMask
        Row("29oKvKXzEZo", &MapComputeQueue), // sceGnmMapComputeQueue
        Row("A+uGq+3KFtQ", &MapComputeQueueWithPriority), // sceGnmMapComputeQueueWithPriority
        Row("6IMbpR7nTzA", NotAvailable), // sceGnmQueryResourceRegistrationUserMemoryRequirements
        Row("9Mv61HaMhfA", NotAvailable), // sceGnmRegisterGdsResource
        Row("ZFqKFl23aMc", NotAvailable), // sceGnmRegisterOwner
        Row("nvEwfYAImTs", NotAvailable), // sceGnmRegisterResource
        Row("gObODli-OH8", &FlipAndSubmitDone), // sceGnmRequestFlipAndSubmitDone
        Row("6YRHhh5mHCs", &FlipAndSubmitDoneForWorkload), // sceGnmRequestFlipAndSubmitDoneForWorkload
        Row("f85orjx7qts", Nothing), // sceGnmRequestMipStatsReportAndReset
        Row("MYRtYhojKdA", &PlainWords<3>), // sceGnmResetVgtControl
        Row("Kx-h-nWQJ8A", &SetShader<0x19, Rules::ForbiddenModifierCompute>), // sceGnmSetCsShaderWithModifier
        Row("X9Omw9dwv5M", &SetEmbeddedShader<2>), // sceGnmSetEmbeddedPsShader
        Row("+AFvOEXrKJk", &SetEmbeddedShader<1>), // sceGnmSetEmbeddedVsShader
        Row("FUHG8sQ3R58", &SetShader<0x14, Rules::ForbiddenModifier>), // sceGnmSetEsShader
        Row("jtkqXpAOY6w", &SetGsRingSizes), // sceGnmSetGsRingSizes
        Row("UJwNuMBcUAk", &SetShader<0x1d, 0>), // sceGnmSetGsShader
        Row("VJNjFtqiF5w", &SetShader<0x1e, 0>), // sceGnmSetHsShader
        Row("vckdzbQ46SI", &SetShader<0x17, Rules::ForbiddenModifier>), // sceGnmSetLsShader
        Row("5uFKckiJYRM", &SetPixelShader), // sceGnmSetPsShader350
        Row("q-qhDxP67Hg", NotAvailable), // sceGnmSetResourceRegistrationUserMemory
        Row("K3BKBBYKUSE", NotAvailable), // sceGnmSetResourceUserData
        Row("cFCp0NX8wf0", &SetVgtControl), // sceGnmSetVgtControl
        Row("gAhCn6UiU4Y", &SetShader<0x1d, Rules::ForbiddenModifier>), // sceGnmSetVsShader
        Row("XiyzNZ9J4nQ", Nothing), // sceGnmSetWaveLimitMultipliers
        Row("+xuDhxlWRPg", &SetupMipStatsReport), // sceGnmSetupMipStatsReport
        Row("xbxNatawohc", &SubmitAndFlip), // sceGnmSubmitAndFlipCommandBuffers
        Row("Ga6r7H6Y0RI", &SubmitAndFlipForWorkload), // sceGnmSubmitAndFlipCommandBuffersForWorkload
        Row("zwY0YV91TTI", &Submit), // sceGnmSubmitCommandBuffers
        Row("jRcI8VcgTz4", &SubmitForWorkload), // sceGnmSubmitCommandBuffersForWorkload
        Row("yvZ73uQUqrk", &SubmitDone), // sceGnmSubmitDone
        Row("ArSg-TGinhk", &UnmapComputeQueue), // sceGnmUnmapComputeQueue
        Row("yhFCnaz5daw", NotAvailable), // sceGnmUnregisterAllResourcesForOwner
        Row("fhKwCVVj9nk", NotAvailable), // sceGnmUnregisterOwnerAndResources
        Row("k8EXkhIP+lM", NotAvailable), // sceGnmUnregisterResource
        Row("nLM2i2+65hA", &SetShader<0x1d, 0>), // sceGnmUpdateGsShader
        Row("GNlx+y7xPdE", &SetShader<0x1d, 0>), // sceGnmUpdateHsShader
        Row("mLVL7N7BVBg", &SetPixelShader), // sceGnmUpdatePsShader350
        Row("V31V01UiScY", &SetShader<0x1d, Rules::ForbiddenModifier>), // sceGnmUpdateVsShader
        Row("SXw4dZEkgpA", ValidationOff), // sceGnmValidateDisableDiagnostics
        Row("qGP74T5OWJc", ValidationOff), // sceGnmValidateDispatchCommandBuffers
        Row("hsZPf1lON7E", ValidationOff), // sceGnmValidateDrawCommandBuffers
        Row("RX7XCNSaL6I", ValidationOff), // sceGnmValidateGetDiagnosticInfo
        Row("5SHGNwLXBV4", ValidationOff), // sceGnmValidateGetDiagnostics
        Row("HzMN7ANqYEc", Nothing), // sceGnmValidateGetVersion
        Row("rTIV11nMQuM", Nothing), // sceGnmValidateOnSubmitEnabled
        Row("MBMa6EFu4Ko", ValidationOff), // sceGnmValidateResetState
        Row("Q7t4VEYLafI", ValidationOff), // sceGnmValidationRegisterMemoryCheckCallback
        Row("u9YKpRRHe-M", &Answer<Rules::CaptureFailed>), // sceRazorCaptureImmediate
        Row("f33OrruQYbM", Nothing), // sceRazorIsLoaded
    };
    Device::DriverWork::ReportTo(&ReportWork);
    for (const Entry& entry : entries) {
        symbols->AddSymbol(entry.id, "libSceGnmDriver", "libSceGnmDriver", Loader::SymbolType::Function, reinterpret_cast<u64>(entry.function));
    }
}

} // namespace Core::GraphicsDriver
