// SPDX-License-Identifier: GPL-2.0-or-later
#include "ray_settings.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <type_traits>
#include <vector>

#include "platform/switches.h"

namespace RaySettings {
namespace {

static_assert(std::is_standard_layout_v<Values> && sizeof(Values) % sizeof(float) == 0);

/// Marks a text for the language packs (launcher/langpack.py menu-scan); the menu translates it when it shows it
constexpr const char* TR(const char* en) {
    return en;
}

struct KindText {
    const char* key;
    const char* group;
    const char* strength_help;
    float most_strength, least_reach, most_reach;
};
constexpr std::array<KindText, KindCount> KindTexts{{
    {"torch", TR("Torches and flames"), TR("How bright the light of torches and flames is."), 3, 0.1f, 4},
    {"barrel", TR("Glowing barrels"), TR("How bright the light of the glowing barrels is."), 3, 0.1f, 4},
    {"eye", TR("Trico's eyes"), TR("How bright the light of Trico's eyes is."), 10, 0.1f, 4},
    {"shaft", TR("Light shafts"), TR("How bright the light that falls in from the sky is."), 3, 0.05f, 4},
    {"bounce", TR("Bounce light"), TR("How bright the soft light is that the game puts at the foot of a light shaft."), 10, 0.05f, 1},
    {"made", TR("Made-up bounce light"), TR("How bright the soft light is that is added at the foot of a light shaft that has none of its own."), 10, 1, 30},
    {"spot", TR("Other spot lamps"), TR("How bright the light of the other spot lamps is."), 3, 0.1f, 4},
}};

std::vector<Row> MakeRows() {
    std::vector<Row> rows;
    const auto add = [&](std::string key, const char* group, const char* label, std::string help, float low, float high, const char* format, size_t offset) {
        rows.push_back({std::move(key), group, label, std::move(help), low, high, format, offset});
    };
    const char* group = TR("General");
    add("strength", group, TR("Lamp strength"), TR("How bright all ray traced lamp light is."), 0, 3, "%.2f", offsetof(Values, strength));
    add("reach", group, TR("Torch light reach"), TR("How far the light of torches and lanterns reaches, times their own reach."), 1, 4, "%.2f", offsetof(Values, reach));
    add("extra", group, TR("Extra light strength"), TR("Strength of the light the longer reach adds."), 0, 3, "%.2f", offsetof(Values, extra));
    add("soft", group, TR("Shadow softness"), TR("Bigger: softer shadow edges. Each kind of light can change it again."), 0, 16, "%.1f", offsetof(Values, soft));
    add("reconstruct", group, TR("Ray reconstruction"), TR("DLSS cleans the traced light while it smooths the edges. Needs a GeForce RTX card and DLAA."), 0, 1, nullptr, offsetof(Values, reconstruct));
    add("calm", group, TR("Flicker smoothing"), TR("Seconds: how slowly the light follows the flicker of a torch. 0: as the game."), 0, 1, "%.2f", offsetof(Values, calm));
    add("clear", group, TR("Lamp holder gap"), TR("Metres next to a lamp that cast no shadow: its bowl or cage."), 0, 3, "%.2f", offsetof(Values, clear));
    group = TR("Compare and quality");
    add("markers", group, TR("Show the lights"),
        TR("A dot on every light that is ray traced. Orange: torch. Teal: barrel. Pink: Trico's eyes. Yellow: light shaft. Blue: bounce light. Red: made-up bounce light. Green: "
        "other spot lamp."),
        0, 1, nullptr, offsetof(Values, markers));
    add("split", group, TR("Split screen"), TR("Share of the screen with ray tracing, from the left. The rest shows the game's own light."), 0, 1, "%.2f", offsetof(Values, split));
    add("lamps", group, TR("Most lights"), TR("At most this many lights, the nearest ones, are ray traced. Fewer is faster."), 1, 64, "%.0f", offsetof(Values, lamps));
    add("range", group, TR("Range"), TR("Metres around the camera in which objects and lights take part. Less is faster."), 10, 300, "%.0f", offsetof(Values, range));
    for (u32 k = 0; k < KindCount; ++k) {
        const KindText& text = KindTexts[k];
        const size_t base = offsetof(Values, kind) + k * sizeof(Lamp);
        const auto own = [&](const char* key, const char* label, std::string help, float low, float high, const char* format, size_t offset) {
            add(std::string{text.key} + "_" + key, text.group, label, std::move(help), low, high, format, base + offset);
        };
        own("on", TR("On"), k == Made ? TR("Off: no light is added.") : TR("Off: this keeps the game's own light, without ray traced shadows."), 0, 1, nullptr, offsetof(Lamp, on));
        own("strength", TR("Strength"), text.strength_help, 0, text.most_strength, "%.2f", offsetof(Lamp, strength));
        own("reach", TR("Reach"), k == Made ? TR("How many metres it reaches.") : TR("How far it reaches, times its own reach."), text.least_reach, text.most_reach,
            k == Made ? "%.1f" : "%.2f", offsetof(Lamp, reach));
        if (k == Shaft || k == Spot) {
            own("width", TR("Width"), TR("Width of the cone of light, times its own."), 0.05f, 2, "%.2f", offsetof(Lamp, width));
        }
        own("shadow", TR("Cast shadows"), TR("Off: it shines through everything."), 0, 1, nullptr, offsetof(Lamp, shadow));
        own("dark", TR("Shadow darkness"), TR("Up to 1: how much of the light a blocker takes away. Above 1: the rest of the picture gets darker there too."), 0, 3, "%.2f",
            offsetof(Lamp, dark));
        own("soft", TR("Shadow softness"), TR("Softer or harder shadow edges, times the general softness."), 0, 4, "%.2f", offsetof(Lamp, soft));
        own("warmth", TR("Warmth"), TR("Colour of the light. Below 0: cooler. Above 0: warmer."), -1, 1, "%.2f", offsetof(Lamp, warmth));
        own("start", TR("Unlit zone"), TR("Metres around the light that get none of it."), 0, 3, "%.2f", offsetof(Lamp, start));
        own("gap", TR("Shadow gap"), TR("Metres next to the light where nothing casts a shadow. Below 0: the general lamp holder gap."), -1, 2, "%.2f", offsetof(Lamp, gap));
    }
    group = TR("Sun");
    add("sun", group, TR("Ray traced sun shadow"), TR("Adds the sun shadows the game leaves out: of small and far things, and where things touch."), 0, 1, nullptr, offsetof(Values, sun));
    add("sun_replace", group, TR("Rays replace the game's shadow"),
        TR("On: near the camera only the rays decide the shadow of solid things. Off: the rays only add shadow."), 0, 1, nullptr, offsetof(Values, sun_replace));
    add("sun_dark", group, TR("Shadow darkness"), TR("1: as dark as the game's own sun shadow."), 0, 1, "%.2f", offsetof(Values, sun_dark));
    add("sun_soft", group, TR("Shadow softness"), TR("Size of the sun in degrees. Bigger: shadow edges get softer further from what casts them."), 0, 5, "%.2f", offsetof(Values, sun_soft));
    add("sun_length", group, TR("Blocker search"), TR("How many metres toward the sun something can be and still cast a shadow."), 5, 300, "%.0f", offsetof(Values, sun_length));
    add("sun_fade", group, TR("Distance"), TR("Metres from the camera where only the game's own shadow is left."), 10, 300, "%.0f", offsetof(Values, sun_fade));
    add("sun_offset", group, TR("Surface offset"), TR("Metres a ray starts off the surface. Higher: fewer specks, but thin shadows go."), 0, 0.5f, "%.3f", offsetof(Values, sun_offset));
    group = TR("Corner shading");
    add("corner", group, TR("Ray traced corner shading"), TR("Soft darkness in corners and under things, in place of the game's own. Grass, leaves and feathers keep the game's."), 0, 1, nullptr,
        offsetof(Values, corner));
    add("corner_dark", group, TR("Darkness"), TR("Higher: darker corners."), 0.1f, 4, "%.2f", offsetof(Values, corner_dark));
    add("corner_reach", group, TR("Size"), TR("How many metres away something can be and still darken a surface."), 0.2f, 10, "%.1f", offsetof(Values, corner_reach));
    add("corner_fade", group, TR("Distance"), TR("Metres from the camera where only the game's own corner shading is left."), 10, 300, "%.0f", offsetof(Values, corner_fade));
    group = TR("Bounced light");
    add("indirect", group, TR("Ray traced bounced light"), TR("Light from the sun and the lamps that reaches a place by way of walls and floors."), 0, 1, nullptr, offsetof(Values, indirect));
    add("indirect_strength", group, TR("Strength"), TR("1: as much as the surfaces send back."), 0.1f, 4, "%.2f", offsetof(Values, indirect_strength));
    add("indirect_reach", group, TR("Reach"), TR("How many metres away a surface can be and still give light."), 2, 40, "%.0f", offsetof(Values, indirect_reach));
    group = TR("Advanced");
    add("shaft_min", group, TR("Shaft size"), TR("A spot lamp that reaches at least this many metres counts as a light shaft."), 10, 500, "%.0f", offsetof(Values, shaft_min));
    add("made_axis", group, TR("Made-up bounce search"),
        TR("A light shaft gets a made-up bounce light when the game has none within this many metres of it."), 0, 60, "%.0f", offsetof(Values, made_axis));
    return rows;
}

std::mutex lock; ///< of `now`
std::optional<Values> now;

std::filesystem::path FileOf(const std::string& name) {
    const char* settings = switch_raw(TLG_CONFIG);
    return std::filesystem::path{settings && settings[0] ? settings : "tlg.ini"}.replace_filename(name);
}
std::filesystem::path MainFile() {
    return FileOf("ray_tracing.txt");
}
std::filesystem::path SetFile(char slot) {
    return FileOf(std::string{"ray_tracing_"} + slot + ".txt");
}

std::optional<Values> Load(const std::filesystem::path& path) {
    std::ifstream file{path, std::ios::binary};
    if (!file) {
        return std::nullopt;
    }
    return Read(std::string{std::istreambuf_iterator<char>{file}, {}});
}
void Save(const std::filesystem::path& path, const Values& values) {
    std::ofstream{path, std::ios::binary | std::ios::trunc} << Write(values);
}

void Limit(Values& values) {
    for (const Row& row : Rows()) {
        float& value = row.In(values);
        value = std::isfinite(value) ? std::clamp(value, row.low, row.high) : row.low;
        if (row.format == nullptr) {
            value = value != 0 ? 1.0f : 0.0f;
        }
    }
}

} // namespace

Values::Values() {
    kind[Barrel].gap = 0.1f;
    kind[Eye].strength = 0.15f;
    kind[Eye].start = 1;
    kind[Eye].gap = 0.2f;
    kind[Bounce].strength = 2;
    kind[Bounce].reach = 0.3f;
    kind[Bounce].dark = 2;
    kind[Made].strength = 0.3f;
    kind[Made].reach = 8;
    kind[Made].dark = 1.5f;
    kind[Made].gap = 0.1f;
}

std::span<const Row> Rows() {
    static const std::vector<Row> rows = MakeRows();
    return rows;
}

Values Now() {
    const std::scoped_lock hold{lock};
    if (!now) {
        now = Load(MainFile()).value_or(Values{});
    }
    return *now;
}

void Set(const Values& values) {
    Values allowed = values;
    Limit(allowed);
    const std::scoped_lock hold{lock};
    now = allowed;
}

void Save() {
    Save(MainFile(), Now());
}

void SaveSet(char slot) {
    Save(SetFile(slot), Now());
}

bool LoadSet(char slot) {
    const auto values = Load(SetFile(slot));
    if (values) {
        Set(*values);
        Save();
    }
    return values.has_value();
}

bool SetExists(char slot) {
    std::error_code ignored;
    return std::filesystem::exists(SetFile(slot), ignored);
}

std::string Write(const Values& values) {
    std::string text;
    Values copy = values;
    for (const Row& row : Rows()) {
        std::array<char, 32> number{};
        const auto end = std::to_chars(number.data(), number.data() + number.size(), row.In(copy)).ptr; // the point stays a point in every language
        text += row.key + "=" + std::string{number.data(), end} + "\n";
    }
    return text;
}

Values Read(std::string_view text) {
    Values values;
    while (!text.empty()) {
        const size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        if (line.ends_with('\r')) {
            line.remove_suffix(1);
        }
        const size_t equals = line.find('=');
        if (equals == std::string_view::npos) {
            continue;
        }
        const std::string_view key = line.substr(0, equals), number = line.substr(equals + 1);
        const auto row = std::ranges::find(Rows(), key, &Row::key);
        float value = 0;
        if (row != Rows().end() && std::from_chars(number.data(), number.data() + number.size(), value).ec == std::errc{}) {
            row->In(values) = value;
        }
    }
    Limit(values);
    return values;
}

} // namespace RaySettings
