// SPDX-License-Identifier: GPL-2.0-or-later
#include "tools/replay/trace_reader.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <utility>

namespace Core::Trace {

namespace {
bool Check(File& file, std::string& error) {
    const std::vector<u8>& data = file.data;
    if (data.size() < sizeof(Header)) {
        error = "this is not a recorded frame: the file has only " + std::to_string(data.size()) + " bytes";
        return false;
    }
    std::memcpy(&file.header, data.data(), sizeof(Header));
    if (file.header.magic != Magic) {
        error = "this is not a recorded frame: it does not start with the mark of one";
        return false;
    }
    if (file.header.version != Version) {
        error = "the frame was recorded in version " + std::to_string(file.header.version) + " of the format, and this program reads version " + std::to_string(Version) +
                ": record the frame again with a game of the same build";
        return false;
    }
    if (file.header.header_bytes != sizeof(Header)) {
        error = "the file is damaged: its header has a wrong size";
        return false;
    }
    u64 at = sizeof(Header);
    for (u64 number = 0;; ++number) {
        const std::string where = "block " + std::to_string(number) + " at byte " + std::to_string(at);
        if (data.size() - at < sizeof(BlockHead)) {
            error = "the file was cut off: it ends before its end mark, at " + where;
            return false;
        }
        BlockHead head;
        std::memcpy(&head, data.data() + at, sizeof(head));
        at += sizeof(head);
        if (head.number != number || head.kind < Block::Info || head.kind > Block::End) {
            error = "the file is damaged: " + where + " does not start as a block does";
            return false;
        }
        if (head.bytes > data.size() - at) {
            error = "the file was cut off, or is damaged: " + where + " (" + Name(head.kind) + ") should have " + std::to_string(head.bytes) + " bytes, and " +
                    std::to_string(data.size() - at) + " are left";
            return false;
        }
        const std::span<const u8> bytes{data.data() + at, static_cast<size_t>(head.bytes)};
        if (Crc32(bytes.data(), bytes.size()) != head.check) {
            error = "the file is damaged: the contents of " + where + " (" + Name(head.kind) + ") are not what was written";
            return false;
        }
        at += head.bytes;
        at += (8 - at % 8) % 8;
        if (head.kind == Block::End) {
            u64 count = 0;
            if (bytes.size() != sizeof(count) || (std::memcpy(&count, bytes.data(), sizeof(count)), count != number)) {
                error = "the file is damaged: its end mark counts another number of blocks";
                return false;
            }
            if (at != data.size()) {
                error = "the file is damaged: there is something behind its end mark";
                return false;
            }
            return true;
        }
        if (at > data.size()) {
            error = "the file was cut off in " + where;
            return false;
        }
        file.blocks.push_back({head.kind, bytes});
    }
}
} // namespace

bool Parse(std::vector<u8> data, File& out, std::string& error) {
    File file;
    file.data = std::move(data);
    if (!Check(file, error)) {
        out = {};
        return false;
    }
    out = std::move(file); // (the vector's memory moves along: the spans stay right)
    return true;
}

bool ReadFile(const std::string& path, File& out, std::string& error) {
    out = {};
    std::error_code ec;
    const u64 bytes = std::filesystem::file_size(path, ec);
    std::ifstream in{path, std::ios::binary};
    if (ec || !in) {
        error = "cannot open " + path;
        return false;
    }
    std::vector<u8> data(bytes);
    in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(bytes));
    if (static_cast<u64>(in.gcount()) != bytes) {
        error = "cannot read " + path + " to its end";
        return false;
    }
    if (!Parse(std::move(data), out, error)) {
        error = path + ": " + error;
        return false;
    }
    return true;
}

} // namespace Core::Trace
