#pragma once

#include "common.h"

namespace tml::audio {

constexpr int kMaxChannels = 8;
constexpr float kMaxVolume = 3.0f;

bool Play(
    int channel,
    const std::string& path,
    bool loop,
    double fadeMs,
    double volume,
    double loopStartMs = -1.0,
    double loopEndMs = -1.0);

bool Stop(int channel, double fadeMs = 0.0);
bool Pause(int channel, double fadeMs = 0.0);
bool Resume(int channel, double fadeMs = 0.0);
bool SetVolume(int channel, double volume, double fadeMs = 0.0);
bool IsPlaying(int channel);

// Safe to call from ModWorkerProc on F5 hot-reload / Enabled=0 (outside DllMain).
// Immediately stops all channels and synchronously uninits/closes all open decoders.
void StopAllForReload();

// Loader-lock-safe notification called from ShutdownWorker (may run in DllMain).
// ONLY flips atomic shutdown flag to silence output; NEVER calls ma_device_uninit(),
// COM teardown, or thread joins under the Windows loader lock.
void BeginShutdownFromDllMain();

} // namespace tml::audio
