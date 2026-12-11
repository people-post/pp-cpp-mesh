# pp-cpp-common, pp-cpp-crypto, pp-cpp-mesh-types and pp-cpp-amp at the pins in cmake/PpPins.cmake, or local checkouts
# (PP_CPP_<NAME>_SOURCE_DIR, PP_SIBLINGS_DIR). A build that already has a target keeps its own, and a build that pinned
# a repository first keeps its tag (pp-specs cpp-source-layout CS016). There is no implicit sibling fallback: a stale
# ../<repo> must not build silently.

# By path: a consumer's own PpPins on the module path is not this one.
include("${PP_MESH_SOURCE_ROOT}/cmake/PpPins.cmake")

# Order matters: pp-cpp-mesh-types and pp-cpp-amp take pp_common / pp_crypto from here when they already exist.
foreach(_dep IN ITEMS "pp-cpp-common:pp_common" "pp-cpp-crypto:pp_crypto" "pp-cpp-mesh-types:pp_mesh_types"
                      "pp-cpp-amp:pp_amp_link")
  string(REPLACE ":" ";" _dep "${_dep}")
  list(GET _dep 0 _repo)
  list(GET _dep 1 _target)
  if(NOT TARGET ${_target})
    pp_pin_make_available(${_repo})
  endif()
  if(NOT TARGET ${_target})
    message(FATAL_ERROR "pp-cpp-mesh requires target ${_target} from ${_repo}")
  endif()
endforeach()

# miniupnpc (vendored, UPnP port mapping): added once, under its standard name (CS015) — a build that already has
# miniupnpc::miniupnpc keeps its own. Its options are plain variables, which its option() honours (CS018).
if(PP_MESH_WITH_UPNP AND NOT (ANDROID OR IOS) AND NOT TARGET miniupnpc::miniupnpc)
  set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
  set(UPNPC_BUILD_SHARED OFF)
  set(UPNPC_BUILD_STATIC ON)
  set(UPNPC_BUILD_TESTS OFF)
  set(UPNPC_BUILD_SAMPLE OFF)
  set(UPNPC_NO_INSTALL ON)
  add_subdirectory("${PP_MESH_SOURCE_ROOT}/third_party/miniupnpc" "${CMAKE_CURRENT_BINARY_DIR}/third_party/miniupnpc"
                   EXCLUDE_FROM_ALL)
endif()
