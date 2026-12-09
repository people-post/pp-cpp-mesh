# A call's paths (pp-dude capability-repos CR031 step 8): the path table, migration, liveness — the mechanics comms'
# LiveLinkCoordinator held — on the mesh's port. Above connectivity (its MeshPort reaches the peer), beside media_plane.
pp_mesh_add_folder_library(live
  SOURCES
    LivePathLogic.cpp
    LivePathMessages.cpp
    LivePathPort.cpp
    LivePaths.cpp
  DEPS connectivity reach host shared)

if(PP_MESH_BUILD_TESTS)
  add_subdirectory(tests)
endif()
