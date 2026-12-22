#pragma once

namespace rollout_trace {

// Diagnostic-only hooks for the two functions that rebuild RolloutManager's
// available_vehicle_mask. They read state before/after the original routines.
void Init();

} // namespace rollout_trace
