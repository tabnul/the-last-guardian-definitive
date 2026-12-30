// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"
#include "arico/device/native_desc.h"

/// The description of an image a draw samples, from the engine's own objects: the texture as it was created and the view of it (`native_device.h`).
namespace Core::NativeImageDesc {

/// The view's own copy of the console's descriptor is only read for the padded rows and the limited level count. False when the object or its format is not known.
[[nodiscard]] bool DeriveDesc(u64 resource_id, u64 view_id, NativeDesc::ImageDesc& out);

} // namespace Core::NativeImageDesc
