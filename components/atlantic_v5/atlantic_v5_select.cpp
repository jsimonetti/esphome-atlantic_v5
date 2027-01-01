#include "atlantic_v5_select.h"

#ifdef USE_SELECT

#include "types.h"

namespace esphome {
namespace atlantic_v5_component {

// Options are declared in select.py in ControlMode enum order (PASSTHROUGH=0
// .. FORCE_TEMPERATURE=5, per docs/protocol.md "Control surface"), so the index IS the
// ControlMode value - no string lookup needed on the control path.
//
// Read from the policy: an on_boot automation may have selected a mode before this runs.
void AtlanticV5Select::setup() { this->publish_state(static_cast<size_t>(this->parent_->control_mode())); }

void AtlanticV5Select::control(size_t index) {
  this->publish_state(index);
  this->parent_->set_control_mode(static_cast<::atlantic_v5::ControlMode>(index));
}

}  // namespace atlantic_v5_component
}  // namespace esphome

#endif  // USE_SELECT
