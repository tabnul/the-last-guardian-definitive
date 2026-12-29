// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/device/table_walk.h"

#include <atomic>
#include <cstring>
#include <mutex>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <ucontext.h>
#endif

#include "base/log.h"

namespace Core::Program::TableWalk {
namespace {

/// Every kept function is: its size, the copy that runs, the copy that is never changed
struct Head {
    u64 mark;
    u64 size;
};
constexpr u64 Mark = 0x6b6c61772d626174ull;
constexpr size_t Room = 64 * 1024 * 1024; // pages are only taken when written
constexpr size_t Align = 16;

std::mutex g_lock;
std::atomic<u8*> g_code{nullptr};
size_t g_used = 0; // under g_lock

u8* RoomForCode() {
#ifdef _WIN32
    return static_cast<u8*>(VirtualAlloc(nullptr, Room, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
#else
    void* const at = mmap(nullptr, Room, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return at == MAP_FAILED ? nullptr : static_cast<u8*>(at);
#endif
}

bool IsOurs(const u8* at) {
    const u8* const code = g_code.load(std::memory_order_acquire);
    return code != nullptr && at >= code && at < code + Room;
}

u8* InstructionAt(void* context) {
#ifdef _WIN32
    return reinterpret_cast<u8*>(static_cast<EXCEPTION_POINTERS*>(context)->ContextRecord->Rip);
#else
    return reinterpret_cast<u8*>(static_cast<ucontext_t*>(context)->uc_mcontext.gregs[REG_RIP]);
#endif
}

constexpr u8 PointerZero[3] = {0x48, 0x31, 0xff}; // xor rdi, rdi
constexpr u8 WordZero[3] = {0x45, 0x31, 0xd2};    // xor r10d, r10d

} // namespace

Function Keep(std::span<const u8> code) {
    if (code.empty()) {
        return nullptr;
    }
    std::scoped_lock lock{g_lock};
    u8* room = g_code.load(std::memory_order_relaxed);
    if (room == nullptr) {
        room = RoomForCode();
        if (room == nullptr) {
            LOG_ERROR(Render_Vulkan, "table walk: no memory for the code that reads resource tables");
            return nullptr;
        }
        g_code.store(room, std::memory_order_release);
    }
    const size_t bytes = (sizeof(Head) + 2 * code.size() + Align - 1) / Align * Align;
    if (bytes > Room - g_used) {
        LOG_ERROR(Render_Vulkan, "table walk: the {} MB for the code that reads resource tables are full", Room / (1024 * 1024));
        return nullptr;
    }
    u8* const at = room + g_used;
    g_used += bytes;
    const Head head{Mark, code.size()};
    std::memcpy(at, &head, sizeof(head));
    std::memcpy(at + sizeof(head), code.data(), code.size());
    std::memcpy(at + sizeof(head) + code.size(), code.data(), code.size());
    return reinterpret_cast<Function>(at + sizeof(head));
}

std::vector<u8> CodeOf(Function function) {
    const u8* const at = reinterpret_cast<const u8*>(function);
    if (at == nullptr || !IsOurs(at)) {
        return {};
    }
    Head head;
    std::memcpy(&head, at - sizeof(head), sizeof(head));
    if (head.mark != Mark) {
        return {};
    }
    return {at + head.size, at + 2 * head.size};
}

u32 ZeroInstead(const u8* at, u8 (&zero)[8]) {
    // A walk reads memory in two forms: `mov rdi, [rdi + n]` follows a pointer, `mov r10d, [rdi + n]` takes a word (n: a constant, or r10).
    // Both are a prefix (0100WRXB), 8b, a register byte, and a second register byte when n is a register.
    const u8 prefix = at[0], registers = at[2];
    if ((prefix & 0xf0) != 0x40 || at[1] != 0x8b) {
        return 0;
    }
    const bool wide = (prefix & 8) != 0, high = (prefix & 4) != 0;
    const u32 target = ((registers >> 3) & 7u) + (high ? 8u : 0u), base = registers & 7u, form = registers >> 6;
    const bool pointer = wide && target == 7, word = !wide && target == 10;
    if (!(pointer || word) || form == 3 || (prefix & 1) != 0 || (base != 7 && base != 4)) {
        return 0;
    }
    if (base == 4 && (at[3] & 7) != 7) {
        return 0;
    }
    const u32 size = 3 + (base == 4 ? 1u : 0u) + (form == 1 ? 1u : form == 2 ? 4u : 0u);
    std::memset(zero, 0x90, sizeof(zero));
    std::memcpy(zero, pointer ? PointerZero : WordZero, 3);
    return size;
}

bool OnFault(void* context, void* fault_address) {
    u8* const at = InstructionAt(context);
    if (!IsOurs(at)) {
        return false;
    }
    if (std::memcmp(at, PointerZero, 3) == 0 || std::memcmp(at, WordZero, 3) == 0) {
        return true; // another thread failed at the same place and changed it in the meantime
    }
    u8 zero[8];
    const u32 size = ZeroInstead(at, zero);
    if (size == 0) {
        LOG_CRITICAL(Render_Vulkan, "table walk: unexpected instruction {:02x} {:02x} {:02x} {:02x} failed at {}, reading {}", at[0], at[1], at[2], at[3],
                     fmt::ptr(at), fault_address);
        return false;
    }
    std::memcpy(zero + size, at + size, sizeof(zero) - size); // (a `ret` or the untouched copy follows: these bytes are ours)
    std::memcpy(at, zero, sizeof(zero));                      // one 8-byte write: another thread sees the old or the new instruction
    LOG_WARNING(Render_Vulkan, "Resource walk: an unreadable table gives zeros at {}, fault address {}", fmt::ptr(at), fault_address);
    return true;
}

} // namespace Core::Program::TableWalk
