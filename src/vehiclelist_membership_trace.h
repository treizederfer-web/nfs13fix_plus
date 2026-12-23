#pragma once

namespace vehiclelist_membership_trace {

// Installs a read-only trace around the EasyDrive candidate-key selector.
// It reports whether the donor and temporary ADDON IDs occur in the
// context-local sorted vehicle table used by sub_28EA10.
void Init();

} // namespace vehiclelist_membership_trace
