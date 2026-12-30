pp_mesh_add_folder_library(reach
  SOURCES
    AmpCircuitHopReach.cpp
    PeerReachCoordinator.cpp
    PeerReachRecord.cpp
    PunchIntroducerWalk.cpp
    CircuitRendezvousCoordinator.cpp
    DialCut.cpp
    relays/CircuitHopList.cpp
    relays/LastGoodRelayStore.cpp
    relays/MeshNodeReputation.cpp
    relays/RelaySetRules.cpp
  DEPS host reachability circuit shared)

if(PP_MESH_BUILD_TESTS)
  add_subdirectory(tests)
endif()
