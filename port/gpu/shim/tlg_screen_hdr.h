// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/// Is the screen a window is on really in HDR? -1 = not known (then the driver's list of formats decides, as before), 0 = no, 1 = yes.
/// The driver's HDR10 format alone does not say it: Windows 11 lists it also for an SDR screen with automatic colour management on ("wide colour"), and
/// HDR10 frames then show wrong on the SDR screen. Other systems: -1 (their compositors list the format only while it can be shown).
int TlgScreenHdr(void* window_handle);
