pp_mesh_add_folder_library(host
  SOURCES
    AmpLinkConfig.cpp
    LocalNetworkChange.cpp
    MeshClientSetup.cpp
    LocalNetworkGate.cpp
    DeviceTrafficPolicy.cpp
    MeshHost.cpp
    MeshIdentityConfig.cpp
    MeshLinkEventLog.cpp
    MeshOperatorMetrics.cpp
    MeshParties.cpp
    DisclosureGatedPeerLinks.cpp
    MeshPorts.cpp
    MeshRegistration.cpp
    MeshBootstrap.cpp
    UdpSocketProbe.cpp
  DEPS reachability dht discovery circuit media_relay shared)

if(PP_MESH_BUILD_TESTS)
  add_subdirectory(tests)
endif()
