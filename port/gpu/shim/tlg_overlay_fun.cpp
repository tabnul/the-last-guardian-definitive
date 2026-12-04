// SPDX-License-Identifier: GPL-2.0-or-later
// In-game menu: the Tricks tab, the move bar (F12) and the Extras (Fun) tab.
#include "tlg_overlay_ui.h"

namespace TlgOverlay::detail {

// tlg: Extras tab: jump to any start point of the story (as the game's QA menu does, without
// turning it on) and extra Tricos. Commands run at the game's next settings tick.
// The move bar: all moves of TlgFun::Actions as icons (TlgFunIcons, same order) with the name under
// each and as a tooltip, one group at a time behind coloured group buttons (user 2026-11-15).
// Favourites come first: right-click a move to star it (at most 16, tlg.ini trico_favourites).
// Extras tab and F12.
void MakeMoveIcons() {
    static bool tried = false;
    if (tried) {
        return;
    }
    tried = true;
    TlgPng::Image atlas;
    if (!TlgPng::DecodeRgba(TlgFunIcons::Png, sizeof(TlgFunIcons::Png), atlas) || atlas.rgba.empty()) {
        std::printf("Fun: move icons did not decode\n");
        return;
    }
    move_icons = IM_NEW(ImTextureData)();
    move_icons->Create(ImTextureFormat_RGBA32, atlas.width, atlas.height);
    std::memcpy(move_icons->GetPixels(), atlas.rgba.data(), atlas.rgba.size());
    ImGui::RegisterUserTexture(move_icons);
}

struct MoveGroup {
    const char* name;
    std::vector<int> moves; // indexes into TlgFun::Actions
    ImVec4 color;
};

constexpr int MaxFavourites = 16;

// The icon of a move: its place among the moves (headers do not count).
int MoveIcon(int action) {
    int icon = 0;
    for (int i = 0; i < action; ++i) {
        icon += TlgFun::Actions[i].command ? 1 : 0;
    }
    return icon;
}

// The groups in TlgFun::Actions order, coloured like their icons (tools/fun-icons/make_icons.py GROUPS).
const std::vector<MoveGroup>& MoveGroups() {
    static std::vector<MoveGroup> groups;
    if (!groups.empty()) {
        return groups;
    }
    const ImVec4 colors[] = {
        ImVec4(214 / 255.f, 120 / 255.f, 230 / 255.f, 1), // Sealed and unique features
        ImVec4(222 / 255.f, 168 / 255.f, 72 / 255.f, 1), // Sounds and moods
        ImVec4(70 / 255.f, 190 / 255.f, 180 / 255.f, 1), // Body
        ImVec4(235 / 255.f, 120 / 255.f, 110 / 255.f, 1), // Play
        ImVec4(150 / 255.f, 200 / 255.f, 80 / 255.f, 1), // Tummy
        ImVec4(120 / 255.f, 130 / 255.f, 235 / 255.f, 1), // Rest
        ImVec4(150 / 255.f, 150 / 255.f, 160 / 255.f, 1), // May not work
    };
    for (int i = 0; i < int(std::size(TlgFun::Actions)); ++i) {
        const auto& a = TlgFun::Actions[i];
        if (!a.command) {
            const ImVec4 color = groups.size() < std::size(colors) ? colors[groups.size()] : colors[std::size(colors) - 1];
            groups.push_back({a.name, {}, color});
        } else if (!groups.empty()) {
            groups.back().moves.push_back(i);
        }
    }
    return groups;
}

// The favourites (indexes into TlgFun::Actions) from tlg.ini trico_favourites, in the saved order.
std::vector<int>& Favourites() {
    static std::vector<int> list;
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        std::istringstream stream{TlgSettings::Get().trico_favourites};
        std::string name;
        while (std::getline(stream, name, ',') && int(list.size()) < MaxFavourites) {
            for (int i = 0; i < int(std::size(TlgFun::Actions)); ++i) {
                const char* command = TlgFun::Actions[i].command;
                if (command && name == command && std::find(list.begin(), list.end(), i) == list.end()) {
                    list.push_back(i);
                }
            }
        }
    }
    return list;
}

void ToggleFavourite(int action) {
    auto& list = Favourites();
    const auto found = std::find(list.begin(), list.end(), action);
    if (found != list.end()) {
        list.erase(found);
    } else if (int(list.size()) < MaxFavourites) {
        list.push_back(action);
    } else {
        return;
    }
    std::string text;
    for (const int i : list) {
        text += (text.empty() ? "" : ",") + std::string(TlgFun::Actions[i].command);
    }
    TlgSettings::Get().trico_favourites = text;
    TlgSettings::Save();
}

// A small gold star in the top right corner of the last item.
void DrawFavouriteStar() {
    const ImVec2 corner = ImGui::GetItemRectMax();
    const float r = ImGui::GetItemRectSize().x * 0.13f;
    const ImVec2 c(corner.x - r * 1.1f, ImGui::GetItemRectMin().y + r * 1.1f);
    ImVec2 points[10];
    for (int i = 0; i < 10; ++i) {
        const float angle = -IM_PI / 2 + float(i) * IM_PI / 5;
        const float len = i % 2 ? r * 0.45f : r;
        points[i] = ImVec2(c.x + std::cos(angle) * len, c.y + std::sin(angle) * len);
    }
    ImDrawList* draw = ImGui::GetWindowDrawList();
    for (int i = 0; i < 10; i += 2) {
        draw->AddTriangleFilled(points[(i + 9) % 10], points[i], points[i + 1], IM_COL32(255, 210, 80, 255));
    }
    ImVec2 inner[5];
    for (int i = 0; i < 5; ++i) {
        inner[i] = points[i * 2 + 1];
    }
    draw->AddConvexPolyFilled(inner, 5, IM_COL32(255, 210, 80, 255));
    draw->AddPolyline(points, 10, IM_COL32(60, 35, 0, 220), ImDrawFlags_Closed, 1.0f);
}

void MoveButton(int action, float slot) {
    const auto& a = TlgFun::Actions[action];
    const int icon = MoveIcon(action);
    const float label_h = ImGui::GetTextLineHeight() * 0.8f * 3.0f; // "Roll on the ground" needs 3 lines
    ImGui::PushID(action);
    ImGui::BeginGroup();
    bool pressed;
    if (move_icons && icon < TlgFunIcons::Count) {
        const float u = float(TlgFunIcons::Size) / float(move_icons->Width);
        const float v = float(TlgFunIcons::Size) / float(move_icons->Height);
        const float x = float(icon % TlgFunIcons::Columns) * u, y = float(icon / TlgFunIcons::Columns) * v;
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(2, 2));
        pressed = ImGui::ImageButton("##move", move_icons->GetTexRef(), ImVec2(slot, slot), ImVec2(x, y),
                                     ImVec2(x + u, y + v));
        ImGui::PopStyleVar();
    } else {
        pressed = ImGui::Button("##move", ImVec2(slot + 4, slot + 4));
    }
    const bool hovered = ImGui::IsItemHovered();
    const auto& favourites = Favourites();
    const bool favourite = std::find(favourites.begin(), favourites.end(), action) != favourites.end();
    // Right mouse button, or Square / X on a controller in the menu.
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right) ||
        (ImGui::IsItemFocused() && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceLeft, false))) {
        ToggleFavourite(action);
    }
    if (favourite) {
        DrawFavouriteStar();
    }
    if (hovered) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.0f); // the sealed moves' story line wraps
        ImGui::TextUnformatted(a.name);
        for (int i = 0; a.help && i < int(std::size(TlgFun::SealedHelp)); ++i) {
            if (a.help == TlgFun::SealedHelp[i]) {
                ImGui::TextUnformatted(TR(TlgFun::SealedHelp[i]));
            }
        }
        for (int i = 0; a.help && i < int(std::size(TlgFun::UniqueHelp)); ++i) {
            if (a.help == TlgFun::UniqueHelp[i]) {
                ImGui::TextUnformatted(TR(TlgFun::UniqueHelp[i]));
            }
        }
        ImGui::TextUnformatted(favourite ? TR("Right-click: remove from favourites")
                               : int(favourites.size()) < MaxFavourites ? TR("Right-click: add to favourites")
                                                                        : TR("Favourites are full (16)"));
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
    if (pressed) {
        TlgFun::Act(a.command);
    }
    // The name under the icon, up to the bracket ("Roll on the ground (needs room)").
    const char* end = std::strstr(a.name, " (");
    const std::string label = end ? std::string(a.name, end) : std::string(a.name);
    ImGui::BeginChild("##label", ImVec2(slot + 4, label_h), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoBackground);
    ImGui::SetWindowFontScale(0.8f);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(hovered ? ImVec4(1.0f, 0.86f, 0.5f, 1.0f) : ImVec4(0.92f, 0.92f, 0.92f, 1.0f), "%s",
                       label.c_str());
    ImGui::PopTextWrapPos();
    ImGui::EndChild();
    ImGui::EndGroup();
    ImGui::PopID();
}

// Group buttons (Favourites first, then the groups in their icon colours), then the moves of the
// picked group, per_row icons a row. The picked group is kept in tlg.ini trico_bar_group.
void MoveBar(float slot, int per_row) {
    const auto& groups = MoveGroups();
    auto& setting = TlgSettings::Get().trico_bar_group;
    const int current = std::clamp(setting.load(), 0, int(groups.size()));
    for (int g = 0; g <= int(groups.size()); ++g) {
        const bool picked = g == current;
        const ImVec4 color = g == 0 ? ImVec4(1.0f, 0.82f, 0.3f, 1.0f) : groups[g - 1].color;
        const auto shade = [&](float k, float alpha) { return ImVec4(color.x * k, color.y * k, color.z * k, alpha); };
        ImGui::PushStyleColor(ImGuiCol_Button, picked ? shade(0.85f, 1.0f) : shade(0.45f, 0.75f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, shade(1.0f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, shade(1.0f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, picked ? ImVec4(0.08f, 0.06f, 0.04f, 1.0f) : ImVec4(0.95f, 0.95f, 0.95f, 1.0f));
        if (g > 0) {
            ImGui::SameLine();
        }
        ImGui::PushID(g);
        if (ImGui::Button(g == 0 ? TR("Favourites") : groups[g - 1].name)) {
            setting = g;
            TlgSettings::Save();
        }
        ImGui::PopID();
        ImGui::PopStyleColor(4);
    }
    const std::vector<int> moves = current == 0 ? Favourites() : groups[current - 1].moves;
    if (moves.empty()) {
        ImGui::TextDisabled("%s", TR("No favourites yet. Right-click a move in another group to add it here."));
        return;
    }
    for (int i = 0; i < int(moves.size()); ++i) {
        if (i % per_row != 0) {
            ImGui::SameLine();
        }
        MoveButton(moves[i], slot);
    }
}

void MoveBarWindow() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y - 16.0f * base_scale),
                            ImGuiCond_Always, ImVec2(0.5f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.55f);
    ImGui::Begin("##move_bar", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::TextDisabled("%s", TR("Trico's moves (F12 hides). Right-click a move to add it to your favourites."));
    MoveBar(48.0f * base_scale, 12);
    ImGui::End();
}

// tlg: Trico Tricks, Trico's moves on their own tab (user 2026-11-05: moves out of the Extras tab).
void TricksTab() {
    ImGui::TextDisabled("%s", TR("Click a move (also as a bar in the game: F12). Right-click a move to add it to your favourites."));
    MoveBar(44.0f * base_scale, 12);
    Help(TR("Asks the story's Trico to do it, as the game itself does. He first gets into the pose the move needs (stands up, sits or lies down). When the move does not start, he is reset to standing and asked once more, but never during a story event, a jump or a climb. His own mind can still win, and some moves need room (a roll can push the boy off a ledge). \"May not work\": not seen working in our tests."));
}

void FunTab() {
    static int stage = 0, point = 0;
    std::vector<const char*> stages;
    for (const auto& p : TlgFun::Points) {
        if (stages.empty() || std::strcmp(stages.back(), p.stage) != 0) {
            stages.push_back(p.stage);
        }
    }
    stage = std::clamp(stage, 0, int(stages.size()) - 1);
    std::vector<int> points;
    for (int i = 0; i < int(std::size(TlgFun::Points)); ++i) {
        if (std::strcmp(TlgFun::Points[i].stage, stages[stage]) == 0) {
            points.push_back(i);
        }
    }
    point = std::clamp(point, 0, int(points.size()) - 1);
    ImGui::SeparatorText(TR("Jump to a place"));
    if (BeginRows("##jump")) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(TR("Stage"));
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##stage", stages[stage])) {
            for (int i = 0; i < int(stages.size()); ++i) {
                if (ImGui::Selectable(stages[i], i == stage)) {
                    stage = i;
                    point = 0;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(TR("Start point"));
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##point", TlgFun::Points[points[point]].area)) {
            for (int i = 0; i < int(points.size()); ++i) {
                if (ImGui::Selectable(TlgFun::Points[points[i]].area, i == point)) {
                    point = i;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndTable();
    }
    if (ImGui::Button(TR("Jump there"))) {
        const auto& p = TlgFun::Points[points[point]];
        TlgFun::Jump(p.stage, p.area);
        SetOpen(false);
    }
    Help(TR("Starts the stage at this point, as the game's own level select does. The story continues from there, and the game can save there at its next checkpoint: keep a copy of your save (launcher: Saves folder) if you want to go back."));

    ImGui::SeparatorText(TR("Extra Tricos"));
    // The count comes from the game; ask again every 2 seconds while this tab shows.
    static auto asked = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    if (now - asked > std::chrono::seconds(2)) {
        asked = now;
        TlgFun::CountTricos();
    }
    const int tricos = TlgFun::Tricos();
    char text[64];
    std::snprintf(text, sizeof(text), "%s / %d", tricos < 0 ? "?" : std::to_string(tricos).c_str(), TlgFun::MaxTricos);
    if (BeginRows("##tricos")) {
        InfoRow(TR("Extra Tricos here"), text);
        ImGui::EndTable();
    }
    ImGui::BeginDisabled(tricos >= TlgFun::MaxTricos);
    if (ImGui::Button(TR("Add a Trico"))) {
        TlgFun::AddTrico();
    }
    ImGui::SameLine();
    if (ImGui::Button("Add an enemy Trico")) {
        TlgFun::AddEnemyTrico();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(tricos == 0);
    if (ImGui::Button(TR("Remove extra Tricos"))) {
        TlgFun::RemoveTricos();
    }
    ImGui::EndDisabled();
    Help(TR("A new Trico appears next to the boy. At most 8 extra: with more, the game's physics runs out of room and the game crashes. For fun only: they do not follow the story and can block the way. A jump or another stage ends them."));
    Help("An enemy Trico is the armoured one from later in the story. It appears a bit further away from the boy. It counts to the same limit of 8.");

    ImGui::SeparatorText("Trico's size");
    float size = TlgFun::SizeNow();
    ImGui::SetNextItemWidth(260);
    if (ImGui::SliderFloat("##size", &size, TlgFun::SizeMin, TlgFun::SizeMax, "%.2fx")) {
        TlgFun::Size(size);
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(size == 1.0f);
    if (ImGui::Button("Normal size")) {
        TlgFun::Size(1.0f);
    }
    ImGui::EndDisabled();
    Help("Makes the story's Trico bigger or smaller, the whole of him. A big Trico may not fit through narrow spots, so make him normal again to pass. A jump or a new stage brings back his normal size.");

    ImGui::SeparatorText("Free camera");
    bool free_cam = TlgFun::FreeCameraOn();
    ImGui::BeginDisabled(TlgFun::PhotoModeOn());
    if (ImGui::Checkbox("Free camera##freecam", &free_cam)) {
        TlgFun::FreeCamera(free_cam);
    }
    ImGui::EndDisabled();
    Help("The developers' own camera: it lets go of the normal camera that follows the boy. Turn it off to get the normal camera back. A jump or a new stage turns it off.");

    ImGui::SeparatorText(TR("Photo mode"));
    bool photo = TlgFun::PhotoModeOn();
    if (ImGui::Checkbox(TR("Photo mode##photo"), &photo)) {
        TlgFun::PhotoMode(photo);
        if (photo) SetOpen(false);
    }
    Help(TR("The world stands still and you fly the camera to take a picture. Left stick: fly. Right stick: look around. The other buttons are set on the Controls tab and shown on screen in photo mode. Print Screen also saves a screenshot to user/screenshots. F9 (or this menu) turns it on and off. A jump turns it off."));
    ImGui::BeginDisabled(photo);
    int freeze = int(TlgFun::PhotoModeFreeze());
    const char* freeze_names[] = {TR(TlgFun::PhotoFreezeNames[0]), TR(TlgFun::PhotoFreezeNames[1])};
    ImGui::SetNextItemWidth(200.0f);
    if (ImGui::Combo(TR("Freeze##photofreeze"), &freeze, freeze_names, 2)) {
        TlgFun::PhotoModeFreeze(TlgFun::PhotoFreeze(freeze));
    }
    Help(TR("How the world is frozen. Pause the game: the game's own pause, everything stops. Stop time: the game's own slow motion, turned down until nothing moves; try it if the camera does not move with the first one."));
    ImGui::EndDisabled();
    bool photo_hdr = TlgSettings::Get().photo_hdr;
    Store(TlgSettings::Get().photo_hdr, photo_hdr,
          ImGui::Checkbox(TR("Also save an HDR picture##photohdr"), &photo_hdr));
    Help(TR("With HDR on, every photo is saved twice: a normal picture that looks right everywhere, and an HDR picture (name ending in -hdr.png) for HDR screens; Chrome and Edge show it in HDR. Off: only the normal picture. With HDR off there is only the normal picture."));

    ImGui::SeparatorText("Tricopilot");
    const bool pilot = TlgFun::TricopilotOn();
    ImGui::BeginDisabled(pilot);
    if (ImGui::Button(TR("Start Tricopilot"))) {
        TlgFun::Tricopilot(true);
        SetOpen(false);
    }
    Help(TR(TlgFun::TricopilotHelp));
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!pilot);
    if (ImGui::Button(TR("Stop Tricopilot"))) {
        TlgFun::Tricopilot(false);
    }
    Help(TR("Gives Trico and the camera back to you. He stops where he stands, and the normal camera follows the boy again."));
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextDisabled("%s", pilot ? TR("driving") : TR("off"));

    int cam = int(TlgFun::TricopilotCamera());
    const char* cam_names[] = {TR(TlgFun::PilotCamNames[0]),
                               TR(TlgFun::PilotCamNames[1]),
                               TR(TlgFun::PilotCamNames[2]),
                               TR(TlgFun::PilotCamNames[3])};
    ImGui::SetNextItemWidth(180.0f);
    if (ImGui::Combo(TR("Camera##pilotcam"), &cam, cam_names, 4)) {
        TlgFun::TricopilotCamera(TlgFun::PilotCam(cam));
    }
    Help(TR(TlgFun::TricopilotCamHelp));

    ImGui::SeparatorText(TR("Trico's eyes"));
    bool disco = TlgFun::DiscoOn();
    if (ImGui::Checkbox(TR("Disco eyes"), &disco)) {
        TlgFun::Disco(disco);
    }
    static float colour[3] = {1.0f, 0.08f, 0.08f};
    if (ImGui::ColorEdit3(TR("Eye colour"), colour, ImGuiColorEditFlags_NoInputs)) {
        TlgFun::EyeColour(int(colour[0] * 255 + 0.5f), int(colour[1] * 255 + 0.5f), int(colour[2] * 255 + 0.5f));
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!TlgFun::EyeCustom());
    if (ImGui::Button(TR("Normal colours"))) {
        TlgFun::EyeNormal();
    }
    ImGui::EndDisabled();
    Help(TR("Trico's eyes keep changing to random colours: the game's own hidden effect, normally only seen in a few story moments. Turning it off brings the normal colours back. A jump turns it off."));

    ImGui::SeparatorText("Trico's coat");
    if (BeginRows("##coat")) {
        SliderRow(TR("Trico fur and feather density"), TlgSettings::Get().trico_fur, 0, 500, "%d%%",
                  TR("How thick Trico's coat of fur and feathers is. Default 100% is as shipped (recommended); higher gives a fluffier Trico. Just for fun."), 100);
        ImGui::EndTable();
    }

    ImGui::SeparatorText("Trico's drool");
    if (BeginRows("##drool")) {
        static const char* const drool_labels[] = {"Off (as released)", "Always", "As the developers planned"};
        static const int drool_values[] = {0, 1, 2};
        ChoiceRow("Drool", TlgSettings::Get().trico_drool, drool_labels, drool_values, 3, TlgFun::DroolHelp, 0);
        ImGui::EndTable();
    }

    // Trico's helmet (tlg_lua.cpp Helmet; also on the launcher's Extras page).
    ImGui::SeparatorText(TR("Trico's helmet"));
    if (BeginRows("##helmet")) {
        static const char* const helmet_labels[] = {TR("As in the story (default)"), TR("Armour helmet"),
                                                    TR("Broken helmet"), TR("The other Trico's mask"),
                                                    TR("No helmet")};
        static const int helmet_values[] = {0, 1, 2, 3, 4};
        ChoiceRow(TR("Helmet"), TlgSettings::Get().trico_helmet, helmet_labels, helmet_values, 5,
                  TR(TlgFun::HelmetHelp), 0);
        ImGui::EndTable();
    }

    // Mods (also on the launcher's Extras page; tlg_lua.cpp Treasures / Horns).
    ImGui::SeparatorText(TR("Mods"));
    if (BeginRows("##mods")) {
        CheckRow(TR("All treasures"), TlgSettings::Get().mod_treasures,
                 TR("Unlocks every treasure (outfits, Trico's feathers) and the Treasures entry in the options menu, "
                    "with the developers' own unlock. Stored in your save: turning it off does not take them back. "
                    "Your saves are backed up before the first unlock (the launcher's save manager can restore them). "
                    "Select them in the game's pause menu, under Items."),
                 false);
        // The horn models only exist after the launcher built them (Extras page); the game mounts
        // them at start (runtime_file.c), so check once: without them the checkmark does nothing.
        // models_version: the launcher's stamp next to the archive (tlg_run.py MODELS_VERSION):
        // 0 = nothing built, 1 = an old archive with the horns only, 2 = horns + foxtail toy.
        static const int models_version = [] {
            const char* ini = std::getenv("TLG_CONFIG");
            std::string dir = ini && ini[0] ? ini : "tlg.ini";
            const size_t slash = dir.find_last_of("/\\");
            dir = slash == std::string::npos ? std::string(".") : dir.substr(0, slash);
            FILE* file = std::fopen((dir + "/mods-builtin/trico_other.psarc").c_str(), "rb");
            if (!file) return 0;
            std::fclose(file);
            int version = 1;
            if (FILE* stamp = std::fopen((dir + "/mods-builtin/trico_other.txt").c_str(), "rb")) {
                if (std::fscanf(stamp, "%d", &version) != 1) version = 1;
                std::fclose(stamp);
            }
            return version;
        }();
        const bool horns_built = models_version >= 1;
        const bool foxtail_built = models_version >= 2;
        ImGui::BeginDisabled(!horns_built);
        CheckRow(TR("ICO horns"), TlgSettings::Get().mod_horns,
                 TR("The boy wears horns, a nod to Ico. "
                    "Can be combined with the game's own Ico outfit (one of the treasures). "
                    "Turn it on in the launcher once first: the launcher builds the horn models on your PC."),
                 false);
        ImGui::EndDisabled();
        if (!horns_built) {
            Row("");
            ImGui::TextDisabled("%s", TR("Turn on ICO horns in the launcher (Extras page) once first."));
            ImGui::PopID();
        }
        ImGui::BeginDisabled(!foxtail_built);
        CheckRow(TR("Foxtail toy"), TlgSettings::Get().mod_foxtail,
                 TR("Unique to this port, recreated by us: the boy's foxtail toy, cut by the developers before release "
                    "(Trico's pounce for it stayed in the game). Foxtail grass is nekojarashi (猫じゃらし) in Japanese: "
                    "\"cat teaser\". Two Trico Tricks buttons use it: Foxtail (the boy holds it until you press it again) and "
                    "Foxtail play (he waves it and claps, Trico pounces). Our own model of a foxtail grass stalk. "
                    "Turn it on in the launcher once first: the launcher builds the model on your PC."),
                 false);
        ImGui::EndDisabled();
        if (!foxtail_built) {
            Row("");
            ImGui::TextDisabled("%s", TR("Turn on Foxtail toy in the launcher (Extras page) once first."));
            ImGui::PopID();
        }
        CheckRow(TR("Trico plays"), TlgSettings::Get().mod_plays,
                 TR("A Trico behaviour the developers built and then sealed \"for now\": now and then he sniffs the boy and paws at him. It only happens where his cheek rubs can happen too, with the boy clear of ledges."), true);
        static const char* const throw_labels[] = {TR("Off (as released)"), TR("As the developers designed")};
        static const int throw_values[] = {0, 1};
        ChoiceRow(TR("Trico throws up"), TlgSettings::Get().mod_throw_up, throw_labels, throw_values, 2,
                  TR("The developers sealed Trico throwing up \"by order\" in 2016. As the developers designed: when his stomach is full of barrels, he throws up the way they planned. The Throw up button in Trico Tricks works either way."), 0);
        CheckRow(TR("Cut narrator hints"), TlgSettings::Get().mod_hints,
                 TR("The 23 narrator hints the developers cut in September 2016. On: when you seem stuck, the narrator helps again, where they first placed his lines. They give puzzle solutions away."), true);
        static const char* const leaf_labels[] = {TR("Off"), TR("Low"), TR("Medium"), TR("High"), TR("Extreme")};
        static const int leaf_values[] = {0, 1, 2, 3, 4};
        ChoiceRow(TR("Realistic tree shade"), TlgSettings::Get().leaf_ao, leaf_labels, leaf_values, 5,
                  TR("Tree crowns look flat and too bright: the light inside them has no shadow between the layers of leaves. This darkens the light inside the crowns."), 0, 0);
        CheckRow(TR("Restored trophy"), TlgSettings::Get().mod_mischief,
                 TR("A trophy the developers cut before release, with their own rule: put three things on Trico while he sleeps or lies down, and let them stay there. "
                    "It shows in its own section of the Trophies tab and does not count toward the 24."),
                 false);
        static const char* const trust_labels[] = {TR("Off"), TR("Always"), TR("Only in the pause menu")};
        static const int trust_values[] = {0, 1, 2};
        ChoiceRow(TR("Trust meter"), TlgSettings::Get().trust_meter, trust_labels, trust_values, 3,
                  TR("Shows how much Trico trusts the boy, bottom left: always, or only while the game's pause menu is open. The game keeps this value and raises it chapter by chapter (1 to 16): the more he trusts the boy, the closer the boy can come when Trico is upset."),
                  0);
        ImGui::EndTable();
    }
}

} // namespace TlgOverlay::detail
