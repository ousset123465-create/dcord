// ps5-discord - The videodec2 stage-1 probe on the console (logic: discord/vdec_probe.hpp).
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <memory>

namespace hui::vdec
{
class HwBackend;
}

namespace hui::ps5
{

// The app's hardware H.264 decoder (discord/vdec_hw.hpp) on this console's libSceVideodec2, for
// prefs video_hwdec (deliverables-33). Nothing is loaded or allocated until its open().
std::unique_ptr<vdec::HwBackend> make_hw_backend();

// Called once at app start. Reads the vdec_probe pref (/app0/dev/vdec_probe.pref, default 0);
// when it is 1, starts the probe on a detached thread of its own and returns at once. Never
// blocks the caller beyond reading that one small file. Results: vdec-probe.log (see the .cpp).
void vdec_probe_start_if_enabled();

} // namespace hui::ps5
