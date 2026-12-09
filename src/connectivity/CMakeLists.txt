pp_mesh_add_folder_library(connectivity
  SOURCES
    MeshConnectivity.cpp
    MeshPort.cpp
  DEPS reach host reachability)

if(PP_MESH_BUILD_TESTS)
  add_subdirectory(tests)
endif()
