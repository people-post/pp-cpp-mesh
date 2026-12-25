pp_mesh_add_tests(pp_mesh_media_relay LINK_LIBS pp_mesh_testing)
# Frozen vector files, in pp-specs (cmake/PpSpecs.cmake); PP_WRITE_MEDIA_RELAY_KEY_ID_VECTORS=<path> writes a fresh
# key_id file, for a pp-specs pull request (media_relay_seat_vectors_test.cpp).
target_compile_definitions(pp_mesh_media_relay_test PRIVATE
  PP_MEDIA_RELAY_SEAT_VECTORS_PATH="${PP_SPECS_VECTORS_DIR}/media_relay_seat_vectors.json"
  PP_MEDIA_RELAY_KEY_ID_VECTORS_PATH="${PP_SPECS_VECTORS_DIR}/media_relay_key_id_vectors.json")
