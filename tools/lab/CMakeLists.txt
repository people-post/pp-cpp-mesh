# The mesh's lab node (tools/lab/README.md). Built with PP_MESH_BUILD_LAB; the lab's container runs it in network
# namespaces.
add_executable(pp-mesh-lab-node LabNode.cpp)
target_link_libraries(pp-mesh-lab-node PRIVATE pp_mesh)
pp_mesh_use_internal_headers(pp-mesh-lab-node) # the mesh's own tool: its host's internals
pp_mesh_apply_warnings(pp-mesh-lab-node)
