cmake_minimum_required(VERSION 3.24)
project(pp-cpp-mesh VERSION 14.10.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Tests and the lab are this repository's own CI's: on when it is the top-level project, off inside another project's
# build (pp-specs cpp-source-layout CS014).
option(PP_MESH_BUILD_TESTS "Build pp-cpp-mesh tests" ${PROJECT_IS_TOP_LEVEL})
option(PP_MESH_BUILD_LAB "Build the lab node (tools/lab: the mesh's own lab)" ${PROJECT_IS_TOP_LEVEL})
# Compiler warnings fail the build at the top level (CI), and inside another project only when its root asks for it
# with the shared PP_WARNINGS_AS_ERRORS (pp-specs cpp-source-layout CS014, CS018).
if(DEFINED PP_WARNINGS_AS_ERRORS)
  set(_pp_mesh_werror_default ${PP_WARNINGS_AS_ERRORS})
else()
  set(_pp_mesh_werror_default ${PROJECT_IS_TOP_LEVEL})
endif()
option(PP_MESH_WARNINGS_AS_ERRORS "Treat compiler warnings as errors for pp-cpp-mesh targets" ${_pp_mesh_werror_default})

# Router mapping (projects/home-reach HR006): PCP and NAT-PMP (the mesh's own client) on desktop and server builds,
# and UPnP-IGD through the vendored miniupnpc there by default; Android and iOS build none of them. A host still turns
# mapping on (MeshHostConfig::router_mapping).
if(ANDROID OR IOS)
  set(_pp_mesh_upnp_default OFF)
else()
  set(_pp_mesh_upnp_default ON)
endif()
option(PP_MESH_WITH_UPNP "Map ports with UPnP-IGD too (vendored miniupnpc; not on Android / iOS)" ${_pp_mesh_upnp_default})

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
set(PP_MESH_SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/PpMesh.cmake")
# The dependencies this repository adds follow its choice (a plain variable in its own scope, not the consumer's).
set(PP_WARNINGS_AS_ERRORS ${PP_MESH_WARNINGS_AS_ERRORS})
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/PpMeshDeps.cmake")

if(PP_MESH_BUILD_TESTS)
  enable_testing()
  # googletest is pp-cpp-third-party's (CS020); a build that already has one keeps it (CS015).
  if(NOT TARGET GTest::gtest)
    pp_pin_make_available(pp-cpp-third-party)
  endif()
  include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/PpSpecs.cmake)
endif()

add_subdirectory(src)
if(PP_MESH_BUILD_TESTS)
  add_subdirectory(tests/public_headers)
  add_subdirectory(tests/fuzz)
endif()
if(PP_MESH_BUILD_LAB)
  add_subdirectory(tools/lab)
endif()

include(GNUInstallDirs)
# The installed headers: include/ alone. The mesh's internal headers (internal/) are its own code's, never installed.
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
