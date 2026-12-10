# Each installed header (include/mesh/…) compiles alone, on what a consumer has: the public include paths of pp_mesh
# and pp_mesh_testing, never the mesh's internal/ (v12; CR031 step 9). A header that includes an internal one (the
# chat port, the host's pointers), or leans on an include it does not make, fails the build here.
file(GLOB_RECURSE _pp_mesh_public_headers CONFIGURE_DEPENDS RELATIVE "${PP_MESH_SOURCE_ROOT}/include"
     "${PP_MESH_SOURCE_ROOT}/include/mesh/*.h")
set(_pp_mesh_public_header_sources "")
foreach(header IN LISTS _pp_mesh_public_headers)
  string(MAKE_C_IDENTIFIER "${header}" _id)
  set(_source "${CMAKE_CURRENT_BINARY_DIR}/${_id}.cpp")
  file(CONFIGURE OUTPUT "${_source}" CONTENT "#include \"${header}\"\n")
  list(APPEND _pp_mesh_public_header_sources "${_source}")
endforeach()
add_library(pp_mesh_public_headers OBJECT ${_pp_mesh_public_header_sources})
target_link_libraries(pp_mesh_public_headers PRIVATE pp_mesh pp_mesh_testing)
pp_mesh_apply_warnings(pp_mesh_public_headers)

# The include edges and the internal rule (scripts/check_layers.sh: an installed header never includes an internal one).
if(NOT WIN32)
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_FOUND)
    add_test(NAME pp_mesh_include_layers COMMAND bash "${PP_MESH_SOURCE_ROOT}/scripts/check_layers.sh")
  endif()
endif()
