# The mesh's lab node (pp-dude capability-repos CR031, NETWORK_LAYERS § The mesh's own lab). Built with
# PP_MESH_BUILD_LAB; the lab's container runs it in network namespaces (tools/lab/README.md).
add_executable(pp-mesh-lab-node LabNode.cpp)
target_link_libraries(pp-mesh-lab-node PRIVATE pp_mesh)
pp_mesh_apply_warnings(pp-mesh-lab-node)
