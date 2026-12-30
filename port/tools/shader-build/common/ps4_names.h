// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "arico/device/stage_descriptors.h"
#include "arico/device/stage_terms.h"
#include "arico/formats/program_words.h"

/// The game owns the definitions of the console's data words. The translator knows them under these
/// names.
namespace Ps4Layout {
using Core::Program::FpDenormMode;
using Core::Program::FpRoundMode;
using Core::Program::GsOutputPrimitiveType;
using Core::Program::GsScenario;
using Core::Program::PrimitiveType;
using Core::Program::PixelStartValues;
using Core::Program::ShaderExportFormat;
using Core::Program::TessellationPartitioning;
using Core::Program::TessellationTopology;
using Core::Program::TessellationType;
} // namespace Ps4Layout
namespace VkbAmdGpu = Ps4Layout;
