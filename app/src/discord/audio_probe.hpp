// SPDX-License-Identifier: AGPL-3.0-or-later
// What the app's audio port probe found (platform/ps5/voice_audio.cpp probe_audio_devices, logged as
// "[HUI] audio probe out ..."), for the Call output list (discord/call_devices.hpp). Written once by
// the mic thread, read by the UI thread.
#pragma once

#include <atomic>

namespace discord
{

enum ProbeResult { probe_unknown = -1, probe_unavailable = 0, probe_available = 1 };

// sceAudioOut PADSPK (Call output "Controller speaker only"). ovl19/ovl20 on a PS5 asked for a stereo
// port and got rc=0x80260007 (INVALID_FORMAT): the port is mono. The probe now asks for mono, and the
// choice is hidden only if that fails too; unknown (host, not yet probed) keeps it listed.
inline std::atomic<int> pad_speaker_probe{probe_unknown};

} // namespace discord
