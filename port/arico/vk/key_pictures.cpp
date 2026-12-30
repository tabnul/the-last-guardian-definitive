// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/key_pictures.h"

namespace Core::Vk {

namespace {
KeyPictures no_pictures;
}
namespace Detail {
KeyPictures* key_pictures = &no_pictures;
}

void SetKeyPictures(KeyPictures* pictures) { Detail::key_pictures = pictures != nullptr ? pictures : &no_pictures; }

} // namespace Core::Vk
