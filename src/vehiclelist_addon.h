#pragma once

#include <cstdint>

namespace vehiclelist_addon {

// Called with the manager `this` pointer used by sub_5776A0.
// Returns true if the test ADDON row is installed or was already installed.
// Install the hook on the VehicleList resource-load state machine.
void Init(bool enableDiagnostics, bool enableDescriptorLookupTrace, bool enableVehicleContextTrace, bool enableLoadPerformanceTrace, bool enableAddonNOnlineFallback);

bool Ensure(void* vehicleManager);

} // namespace vehiclelist_addon
