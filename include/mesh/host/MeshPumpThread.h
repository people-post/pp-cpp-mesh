#pragma once

#include "amp/link/DriverThread.h"

namespace pp::mesh {

/**
 * The old name of the mesh's pump thread, which moved into Amp (pp-cpp-amp v7.2: DriverThread under AmpDriver;
 * pp-dude CR031 step 3e). MeshHost drives with Amp's AmpDriver; this alias leaves at v12.
 */
using MeshPumpThread = pp::amp::DriverThread;

} // namespace pp::mesh
