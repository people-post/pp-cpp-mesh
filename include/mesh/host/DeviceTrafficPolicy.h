#pragma once

#include "amp/L3/TrafficClass.h"

#include <string>

namespace pp::mesh {

/**
 * What the device is under now, as its host sees it (pp-specs traffic-classes TC013, phase 6): the inputs of the
 * device's traffic policy. The host reads them from its platform (the network's cost, the operating system's low-power
 * mode, the app's lifecycle) and tells the mesh on each change. Whether a call runs needs no input: a call's classes
 * (Audio, Interactive, LiveVideo) carry traffic only while one does, and the policy never holds them.
 */
struct MeshDeviceConditions {
  /** The network costs (metered, or the system's low-data mode). */
  bool metered = false;
  /** The operating system's low-power mode (iOS Low Power Mode, Android Battery Saver). */
  bool low_power = false;
  /** The app is in the background. */
  bool background = false;
  /** The person asked to stay connected in the background (Android's foreground service): it counts as the foreground. */
  bool stay_connected = false;

  bool operator==(const MeshDeviceConditions&) const = default;
};

/**
 * The classes the device holds under `conditions` (TC013, as amended 2026-12-10):
 * - in the background (not staying connected), transfers, relaying for others and Background work wait: with no call
 *   only Control and Messages carry anything, and a call's audio, video and interactive data go on with it;
 * - otherwise (the foreground, or staying connected), Background waits on a metered network, in low-power mode, or
 *   staying connected in the background; nothing waits else.
 */
pp::amp::TrafficPolicy DecideDeviceTrafficPolicy(const MeshDeviceConditions& conditions);

/** For logs: "metered low_power background stay_connected", those that hold ("-" for none). */
std::string DescribeDeviceConditions(const MeshDeviceConditions& conditions);

} // namespace pp::mesh
