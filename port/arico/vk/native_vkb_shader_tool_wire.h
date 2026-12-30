// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// What the game and its shader tool say to each other (native_vkb_shader_tool.h) over two file descriptors: messages of a kind, a length and
// that many bytes. One shader at a time: the game sends Build, answers what the tool asks for, and ends with the tool's Done.

#include <cstring>
#include <span>
#include <type_traits>
#include <vector>

#ifdef _WIN32
#include <io.h>
#else
#include <cerrno>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "base/types.h"

namespace Core::Vkb::ShaderTool::Wire {

enum class Kind : u32 {
    Build = 1,   ///< game: a recipe file's bytes (ShaderRecipe::Encode) with the program's code only
    Memory = 2,  ///< tool: MemoryAsk; the answer's bytes are the guest memory from there, as far as it can be read
    Flat = 3,    ///< tool: FlatAsk and the walker's code; the answer's bytes are the flattened user data
    Answer = 4,  ///< game
    Done = 5,    ///< tool: one byte (Result), then a text: the stage's file, or the reason
};
enum class Result : u8 {
    Failed = 0,
    Built = 1,          ///< the stage is in the store's folder
    FailedAndEnds = 2,  ///< the tool could not go on (guest memory it cannot have) and ends: the next shader needs a new one
};

struct MemoryAsk {
    u64 address;
    u64 least; ///< this many bytes, or the answer is empty
    u64 most;
};
struct FlatAsk {
    u32 user_data[16];
    u32 words; ///< of the flattened user data
    u32 pad;
};

struct Message {
    Kind kind{};
    std::vector<u8> bytes;
};

namespace Detail {
struct Head {
    u32 kind;
    u32 pad;
    u64 size;
};
constexpr u64 Largest = 64ull << 20; ///< no message comes near it: a larger length is a broken stream

inline bool Write(int fd, const void* data, u64 size) {
    const auto* p = static_cast<const char*>(data);
    while (size != 0) {
        const auto step = size < (1u << 20) ? static_cast<unsigned>(size) : 1u << 20;
#ifdef _WIN32
        const int n = _write(fd, p, step);
#else
        const ssize_t n = send(fd, p, step, MSG_NOSIGNAL); // a socket pair: an ended tool is an error here, not a signal for the game
        if (n < 0 && errno == EINTR) {
            continue;
        }
#endif
        if (n <= 0) {
            return false;
        }
        p += n;
        size -= static_cast<u64>(n);
    }
    return true;
}

inline bool Read(int fd, void* data, u64 size) {
    auto* p = static_cast<char*>(data);
    while (size != 0) {
        const auto step = size < (1u << 20) ? static_cast<unsigned>(size) : 1u << 20;
#ifdef _WIN32
        const int n = _read(fd, p, step);
#else
        const ssize_t n = read(fd, p, step);
        if (n < 0 && errno == EINTR) {
            continue;
        }
#endif
        if (n <= 0) {
            return false;
        }
        p += n;
        size -= static_cast<u64>(n);
    }
    return true;
}
} // namespace Detail

/// One message of `parts`, one after the other. False: the other side is gone.
template <typename... Parts>
bool Send(int fd, Kind kind, const Parts&... parts) {
    std::vector<u8> bytes(sizeof(Detail::Head));
    const auto add = [&](std::span<const u8> part) { bytes.insert(bytes.end(), part.begin(), part.end()); };
    (add(parts), ...);
    const Detail::Head head{static_cast<u32>(kind), 0, bytes.size() - sizeof(Detail::Head)};
    std::memcpy(bytes.data(), &head, sizeof(head));
    return Detail::Write(fd, bytes.data(), bytes.size());
}

inline bool Receive(int fd, Message& message) {
    Detail::Head head{};
    if (!Detail::Read(fd, &head, sizeof(head)) || head.size > Detail::Largest) {
        return false;
    }
    message.kind = static_cast<Kind>(head.kind);
    message.bytes.resize(static_cast<size_t>(head.size));
    return Detail::Read(fd, message.bytes.data(), head.size);
}

template <typename T>
std::span<const u8> BytesOf(const T& value) {
    static_assert(std::is_trivially_copyable_v<T>);
    return {reinterpret_cast<const u8*>(&value), sizeof(T)};
}

} // namespace Core::Vkb::ShaderTool::Wire
