// SPDX-License-Identifier: GPL-2.0-or-later
#include "tools/replay/replay_memory.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <new>

#include <fmt/format.h>

#include "tlg_fault_recover.h" // runtime_fault_recover

namespace Core::Replay::Memory {
namespace {

constexpr u64 Unit = 65536; // the largest page a card's driver asks for
constexpr u64 Most = 32ull << 30;

struct Part {
    u64 end{}, offset{}; ///< of the recorded addresses; in the block
};
std::map<u64, Part> parts; ///< by their first recorded address, in whole units; without overlaps once built
u8* block = nullptr;
u64 block_bytes = 0;

/// The part of the block from `address` on, at most `bytes` long
u64 Inside(u64 address, u64 bytes) {
    const u64 begin = reinterpret_cast<u64>(block);
    return address >= begin && address < begin + block_bytes ? std::min(bytes, begin + block_bytes - address) : 0;
}

} // namespace

void Note(u64 address, u64 bytes) {
    const u64 begin = address & ~(Unit - 1), last = address + std::max<u64>(bytes, 1) - 1;
    if (last < address) {
        return; // (not a range of memory)
    }
    Part& part = parts[begin];
    part.end = std::max(part.end, (last | (Unit - 1)) + 1);
}

bool Build(std::string& error) {
    std::map<u64, Part> joined;
    for (const auto& [begin, part] : parts) {
        if (!joined.empty() && begin <= std::prev(joined.end())->second.end) {
            u64& end = std::prev(joined.end())->second.end;
            end = std::max(end, part.end);
        } else {
            joined.emplace(begin, part);
        }
    }
    parts = std::move(joined);
    u64 total = 0;
    for (auto& [begin, part] : parts) {
        part.offset = total;
        total += part.end - begin;
        if (total > Most) {
            error = fmt::format("the trace names more than {} GB of the game's memory: it is damaged, or not from the game", Most >> 30);
            return false;
        }
    }
    block_bytes = std::max(total, Unit);
    block = static_cast<u8*>(::operator new(block_bytes, std::align_val_t{Unit}, std::nothrow));
    if (block == nullptr) {
        error = fmt::format("there are no {} MB of memory free", block_bytes >> 20);
        return false;
    }
    std::memset(block, 0, block_bytes);
    return true;
}

u64 At(u64 address) {
    const auto after = parts.upper_bound(address);
    if (block == nullptr || after == parts.begin()) {
        return 0;
    }
    const auto& [begin, part] = *std::prev(after);
    return address < part.end ? reinterpret_cast<u64>(block) + part.offset + (address - begin) : 0;
}

u64 Bytes() { return block_bytes; }

} // namespace Core::Replay::Memory

// ---- What the game's runtime answers in the game (src/runtime_memory.c and its neighbours)
using Core::Replay::Memory::block;
using Core::Replay::Memory::block_bytes;
using Core::Replay::Memory::Inside;

extern "C" {
__thread sigjmp_buf* runtime_fault_recover = nullptr;

unsigned char* runtime_memory_view(uintptr_t address, uint64_t size) {
    return size != 0 && Inside(address, size) == size ? reinterpret_cast<unsigned char*>(address) : nullptr;
}
int runtime_memory_region(uintptr_t address, uintptr_t* start, uintptr_t* end, int* mapped) {
    if (Inside(address, 1) == 0) {
        return 0;
    }
    *start = reinterpret_cast<uintptr_t>(block), *end = *start + block_bytes, *mapped = 1;
    return 1;
}
uint64_t runtime_memory_clamp(uintptr_t address, uint64_t size) { return Inside(address, size); }
int runtime_memory_write_backing(uintptr_t address, const void* data, uint64_t size) {
    if (Inside(address, size) != size) {
        return 0;
    }
    std::memcpy(reinterpret_cast<void*>(address), data, size);
    return 1;
}
int runtime_memory_read_backing(uintptr_t address, void* data, uint64_t size) {
    if (Inside(address, size) != size) {
        return 0;
    }
    std::memcpy(data, reinterpret_cast<const void*>(address), size);
    return 1;
}
void runtime_memory_describe(uintptr_t, char* text, size_t size) {
    if (size != 0) {
        text[0] = '\0';
    }
}
int64_t runtime_memory_pool_ram(uint64_t*) { return -1; }
void* runtime_low_map(size_t, int) { return nullptr; }
void* runtime_texture_window(size_t* size) {
    *size = 0;
    return nullptr;
}

uint64_t runtime_process_time_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
uint64_t runtime_process_time_counter() { return runtime_process_time_us() * 1000; }
uint64_t runtime_tsc_frequency() { return 1000000000; }

// No threads, files or menus of the game
void runtime_report(void) {}
void runtime_set_timeline_hooks(const void*) {}
size_t runtime_thread_names(uint64_t*, char (*)[32], size_t) { return 0; }
uint32_t runtime_thread_tcb_offset(void) { std::abort(); }
int32_t* runtime_errno() { std::abort(); }
int runtime_file_translate(const char*, char*, size_t) { std::abort(); }
void runtime_restart() { std::abort(); }
void tlg_pad_timeline(const char*) {}
void tlg_door_closed(void) {}
void tlg_door_menu_gone(void) {}
int tlg_door_label(float*, float*, int*) { return 0; }
}
