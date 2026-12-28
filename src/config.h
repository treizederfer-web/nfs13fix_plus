#pragma once
#include <windows.h>

// NFS13Fix.ini next to the asi. written with the defaults when it does not exist.
namespace config {

struct Settings {
    int frameRate = 0;      // 0 = monitor refresh rate, 60 = stock
    bool borderless = true;
    bool sdlInput = true;
    bool quickSteer = false; // optional game-side steering response hook; not a device polling change
    int steeringLinearity = 25; // 1..99, 50 = neutral; lower values increasingly soften partial input
    int steeringSmoothing = 160; // time constant in milliseconds, 10..300
    bool modLoader = true;
    bool soloMP = true; // speedlists alone in friends-only / invite-only games
    int standInCar = 1399539; // replaces a car without a bundle (ford focus st), 0 = off
    int upscaler = 1;       // 0 off, 1 dlss, 2 fsr
    int upscaleQuality = 0; // 0 native aa, 1 quality, 2 balanced, 3 performance, 4 ultra performance
    int sharpness = 0;      // fsr sharpening, percent
    int dlssPreset = 0;     // ngx render preset hint, 0 = the dlss default
    bool log = false;       // NFS13Fix.log and NFS13Upscaler.log
    bool addonDiagnostics = false; // broad ADDON reverse-engineering hooks; requires Log=1
    bool carSelectTrace = false; // lightweight one-shot Car Select builder trace; requires Log=1
    bool addonNOnlineFallback = false; // experimental: use donor nOnline stat for ADDON in Solo catalog
    bool resourceDescriptorLookupTrace = false; // narrow resource-key lookup trace; requires Log=1
    bool vehicleContextTrace = false; // focused vehicle request/resource callback/scheduler/context trace; requires Log=1
    bool addonLoadPerformanceTrace = false; // low-noise ADDON load timing; requires Log=1
    bool rolloutTrace = false; // diagnostic RolloutManager availability-mask hooks
    bool carSwapCandidateBuildTrace = false; // bounded sub_73B440 argument/row trace; requires Log=1
};

const Settings& Load(HMODULE self);

// writes one [Fix] key back to the ini
void Save(const char* key, int value);

} // namespace config
