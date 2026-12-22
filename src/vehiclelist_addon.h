#pragma once

#include <cstdint>

namespace vehiclelist_addon {

// Called with the manager `this` pointer used by sub_5776A0.
// Returns true if the test ADDON row is installed or was already installed.
bool Ensure(void* vehicleManager);

} // namespace vehiclelist_addon
