# A call's paths: the path table, migration, liveness — the mechanics the call layer's coordinator held — on
# the mesh's port. Above connectivity (its MeshPort reaches the peer), beside media_plane.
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
