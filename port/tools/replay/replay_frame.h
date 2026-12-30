// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <map>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include "tools/replay/replay_picture.h"
#include "tools/replay/replay_programs.h"
#include "tools/replay/trace_play.h"
#include "tools/replay/trace_reader.h"

/// Plays a recorded frame on the device layer of the game, and reads the finished picture back
namespace Core::Replay {

class Frame {
public:
    /// The trace has to outlive this
    Frame(const Trace::File& file_, Device::Interface& device_) : file{file_}, device{device_} {}

    /// Reads the whole file and makes room for the game's memory (replay_memory.h); before the card is opened. False: `error`.
    [[nodiscard]] bool Prepare(std::string& error);
    /// Plays the frame, on the opened card. False: `error`.
    [[nodiscard]] bool Play(std::string& error);

    Picture picture;  ///< what the frame gave here
    Picture recorded; ///< and in the game
    bool has_recorded{};
    /// The picture of the 3D scene just before the game's antialiasing went over it, here and in the game. Only a frame recorded with antialiasing has it (as a rule one).
    struct Scene {
        Picture here, game;
        u64 unequal{}; ///< pixels that are not the same to the last bit, also when no colour of the pictures above differs
    };
    std::vector<Scene> scenes;
    bool verbose{}; ///< a line on stderr for every block
    std::vector<std::string> warnings; ///< what makes the picture less trustworthy
    std::string summary;               ///< what was done, one line

private:
    struct Contents;
    struct Staging;
    [[nodiscard]] bool Memory(std::span<const u8> block, std::string& error);
    /// `in_place`: also the first contents a texture gets keep their place among the work of the queue
    [[nodiscard]] bool Texture(std::span<const u8> block, bool in_place, std::string& error);
    [[nodiscard]] bool Counters(std::span<const u8> block, std::string& error);
    [[nodiscard]] static bool Look(std::span<const u8> block, std::string& error);
    [[nodiscard]] bool SceneBeforeAa(std::span<const u8> block, std::string& error);
    /// Has the card copy the texture `like` was made from, at this place among the work of its queue; what it copies can be read after the next Settle. Null: `error`.
    [[nodiscard]] static std::shared_ptr<Staging> ReadBack(const Contents& like, std::string& error);
    [[nodiscard]] bool Finish(std::span<const u8> block, std::string& error);
    [[nodiscard]] bool Settle(std::string& error);
    void Warn(std::string text);
    /// For the message of a crash, and for `verbose`. `call`: its number, counted from 1, or 0.
    void At(size_t block, u64 call) const;

    const Trace::File& file;
    Device::Interface& device;
    TracePrograms programs;
    std::unordered_set<u64> filled; ///< textures that got contents
    std::vector<std::shared_ptr<Staging>> scene_copies;    ///< one for every entry of `scenes`
    std::vector<std::span<const u8>> scene_blocks;         ///< and the block of the file it is compared with
    bool running{};                 ///< work went to the card since it was last waited for
    std::map<std::string, u64> seen; ///< warnings that come more than once -> how often
};

} // namespace Core::Replay
