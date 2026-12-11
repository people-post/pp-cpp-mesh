#include "mesh/host/DeviceTrafficPolicy.h"

namespace pp::mesh {

using pp::amp::TrafficClass;
using pp::amp::TrafficPolicy;

TrafficPolicy DecideDeviceTrafficPolicy(const MeshDeviceConditions& conditions) {
  TrafficPolicy policy;
  if (conditions.background && !conditions.stay_connected) {
    // What goes on in the background: signalling, a message just sent, and a call while one runs (its classes carry
    // traffic only then, so they are never held: a call answered in the background goes on at once).
    policy.Hold(TrafficClass::ForegroundTransfer).Hold(TrafficClass::Forwarded).Hold(TrafficClass::Background);
    return policy;
  }
  if (conditions.metered || conditions.low_power || conditions.background) {
    policy.Hold(TrafficClass::Background); // waits for an unmetered network, for power, for the foreground
  }
  return policy;
}

std::string DescribeDeviceConditions(const MeshDeviceConditions& conditions) {
  std::string out;
  const auto add = [&out](const bool on, const char* name) {
    if (on) {
      out += out.empty() ? "" : " ";
      out += name;
    }
  };
  add(conditions.metered, "metered");
  add(conditions.low_power, "low_power");
  add(conditions.background, "background");
  add(conditions.stay_connected, "stay_connected");
  return out.empty() ? "-" : out;
}

} // namespace pp::mesh
