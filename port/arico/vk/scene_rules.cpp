// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/scene_rules.h"

namespace Core::Vk {

namespace {
SceneRules game_rules;
HdrPicture game_picture;
}
namespace Detail {
SceneRules* scene_rules = &game_rules;
HdrPicture* hdr_picture = &game_picture;
}

void SetSceneRules(SceneRules* rules) { Detail::scene_rules = rules != nullptr ? rules : &game_rules; }
void SetHdrPicture(HdrPicture* picture) { Detail::hdr_picture = picture != nullptr ? picture : &game_picture; }

} // namespace Core::Vk
