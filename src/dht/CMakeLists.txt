pp_mesh_add_folder_library(dht
  SOURCES
    DhtClocks.cpp
    DhtRecordCodec.cpp
    MeshDeviceSigner.cpp
    DhtRecordStore.cpp
    DhtKey.cpp
    DhtNetwork.cpp
    DhtRateLimiter.cpp
    DhtRoutingTable.cpp
    AmpDhtProtocol.cpp
    serve/DhtServer.cpp
    serve/DhtHelpLimiter.cpp
    client/DhtClient.cpp
    client/DhtLookup.cpp
    client/DhtHelpers.cpp
  DEPS shared)

if(PP_MESH_BUILD_TESTS)
  add_subdirectory(tests)
endif()
