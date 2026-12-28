#include <windows.h>

#include "borderless.h"
#include "config.h"
#include "framerate.h"
#include "httpretry.h"
#include "input.h"
#include "log.h"
#include "modloader.h"
#include "speedlist.h"
#include "steering.h"
#include "standin.h"
#include "upscaling.h"
#include "volume.h"
#include "vehiclelist_addon.h"
#include "vehicle_resource_insert_trace.h"
#include "vehiclelist_membership_trace.h"
#include "rollout_trace.h"
#include "carselect_trace.h"

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        const config::Settings& cfg = config::Load(module);
        fixlog::Init(module, cfg.log);
        LOGF("=== NFS13Fix ===");
        LOGF("[ini] FrameRate=%d Borderless=%d SDLInput=%d QuickSteer=%d SteeringLinearity=%d SteeringSmoothing=%d ModLoader=%d Upscaler=%d UpscaleQuality=%d Sharpness=%d DLSSPreset=%d Log=%d AddonDiagnostics=%d CarSelectTrace=%d AddonNOnlineFallback=%d ResourceDescriptorLookupTrace=%d VehicleContextTrace=%d AddonLoadPerformanceTrace=%d RolloutTrace=%d CarSwapCandidateBuildTrace=%d",
             cfg.frameRate, cfg.borderless, cfg.sdlInput, cfg.quickSteer, cfg.steeringLinearity, cfg.steeringSmoothing, cfg.modLoader, cfg.upscaler, cfg.upscaleQuality, cfg.sharpness, cfg.dlssPreset, cfg.log, cfg.addonDiagnostics, cfg.carSelectTrace, cfg.addonNOnlineFallback, cfg.resourceDescriptorLookupTrace, cfg.vehicleContextTrace, cfg.addonLoadPerformanceTrace, cfg.rolloutTrace, cfg.carSwapCandidateBuildTrace);
        if (cfg.modLoader) {
            modloader::Init();
            const bool addonDiagnostics = cfg.log && cfg.addonDiagnostics;
            vehiclelist_addon::Init(addonDiagnostics, cfg.log && cfg.resourceDescriptorLookupTrace, cfg.log && cfg.vehicleContextTrace, cfg.log && cfg.addonLoadPerformanceTrace, cfg.addonNOnlineFallback, cfg.log && cfg.carSwapCandidateBuildTrace);
            if (addonDiagnostics) {
                vehicle_resource_insert_trace::Init();
                vehiclelist_membership_trace::Init();
            }
        }
        if (cfg.modLoader && cfg.carSelectTrace && cfg.log)
            carselect_trace::Init();
        if (cfg.rolloutTrace && cfg.log)
            rollout_trace::Init();
        if (cfg.borderless)
            borderless::Init();
        if (cfg.sdlInput)
            input::Init();
        steering::Init(cfg.quickSteer, cfg.steeringLinearity, cfg.steeringSmoothing);
        framerate::Init(cfg.frameRate);
        volume::Init();
        httpretry::Init();
        if (cfg.soloMP)
            speedlist::Init();
        if (cfg.standInCar > 0)
            standin::Init(static_cast<uint32_t>(cfg.standInCar));
        upscaling::Init(module, cfg.upscaler, cfg.upscaleQuality, cfg.sharpness / 100.0f, cfg.dlssPreset, cfg.log);
    }
    return TRUE;
}
