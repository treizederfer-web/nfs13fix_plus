#pragma once

namespace steering {

// Optional QuickSteer response shaping. This does not change SDL/XInput polling.
void Init(bool enabled, int linearity, int smoothingMs);

} // namespace steering
