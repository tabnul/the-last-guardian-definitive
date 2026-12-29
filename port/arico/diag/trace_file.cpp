// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/diag/trace_file.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace Core::Trace {

const char* Name(Block kind) {
    switch (kind) {
    case Block::Info: return "info";
    case Block::Object: return "object";
    case Block::Memory: return "memory";
    case Block::Texture: return "texture";
    case Block::Program: return "program";
    case Block::Counters: return "counters";
    case Block::Call: return "call";
    case Block::Picture: return "picture";
    case Block::Look: return "look";
    case Block::Scene: return "scene";
    case Block::Smoothed: return "smoothed";
    case Block::End: return "end";
    }
    return "unknown";
}

u32 Crc32(const void* data, u64 bytes, u32 before) {
    // eight bytes a step: a trace holds gigabytes
    static const auto table = [] {
        std::array<std::array<u32, 256>, 8> t{};
        for (u32 i = 0; i < 256; ++i) {
            u32 c = i;
            for (u32 bit = 0; bit < 8; ++bit) {
                c = (c & 1) != 0 ? 0xedb88320u ^ (c >> 1) : c >> 1;
            }
            t[0][i] = c;
        }
        for (u32 i = 0; i < 256; ++i) {
            for (u32 k = 1; k < 8; ++k) {
                t[k][i] = t[0][t[k - 1][i] & 0xff] ^ (t[k - 1][i] >> 8);
            }
        }
        return t;
    }();
    const u8* p = static_cast<const u8*>(data);
    u32 c = ~before;
    for (; bytes >= 8; bytes -= 8, p += 8) {
        u32 low, high;
        std::memcpy(&low, p, 4);
        std::memcpy(&high, p + 4, 4);
        low ^= c;
        c = table[7][low & 0xff] ^ table[6][(low >> 8) & 0xff] ^ table[5][(low >> 16) & 0xff] ^ table[4][low >> 24] ^ table[3][high & 0xff] ^ table[2][(high >> 8) & 0xff] ^
            table[1][(high >> 16) & 0xff] ^ table[0][high >> 24];
    }
    for (; bytes != 0; --bytes, ++p) {
        c = table[0][(c ^ *p) & 0xff] ^ (c >> 8);
    }
    return ~c;
}

bool WriteFile(const std::string& path, u64 frame, const std::vector<Record>& records, std::string& error) {
    namespace fs = std::filesystem;
    const fs::path to{path};
    fs::path part = to;
    part += ".part";
    std::error_code ec;
    if (to.has_parent_path()) {
        fs::create_directories(to.parent_path(), ec);
    }
    {
        std::ofstream out{part, std::ios::binary | std::ios::trunc};
        const Header header{.magic = Magic, .version = Version, .header_bytes = sizeof(Header), .frame = frame};
        out.write(reinterpret_cast<const char*>(&header), sizeof(header));
        u64 number = 0;
        const auto put = [&](Block kind, const void* data, u64 bytes) {
            const BlockHead head{.kind = kind, .check = Crc32(data, bytes), .bytes = bytes, .number = number++};
            constexpr char zeros[8]{};
            out.write(reinterpret_cast<const char*>(&head), sizeof(head));
            out.write(static_cast<const char*>(data), static_cast<std::streamsize>(bytes));
            out.write(zeros, static_cast<std::streamsize>((8 - bytes % 8) % 8));
        };
        for (const Record& record : records) {
            put(record.kind, record.bytes.data(), record.bytes.size());
        }
        const u64 count = number;
        put(Block::End, &count, sizeof(count));
        out.close();
        if (!out) {
            error = "could not write " + part.string() + " (is the disk full?)";
            fs::remove(part, ec);
            return false;
        }
    }
    fs::rename(part, to, ec);
    if (ec) {
        error = "could not give " + part.string() + " its final name: " + ec.message();
        return false;
    }
    return true;
}

} // namespace Core::Trace
