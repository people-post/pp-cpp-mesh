# pp-specs (people-post/pp-specs, public): the frozen vectors of the contracts more than one repository implements,
# which this library's tests read at the pinned tag instead of keeping copies. Files only, fetched only with the tests,
# at its pin (cmake/PpPins.cmake). -DPP_SPECS_SOURCE_DIR=<checkout> reads a local one; -DPP_SPECS_GIT_TAG=<tag> tries
# another tag. Sets PP_SPECS_VECTORS_DIR. A new case starts here: this library's test writes the file
# (PP_WRITE_<NAME>_VECTORS=<path>), a pp-specs pull request adds it, and the pin moves to that release.

pp_pin_make_available(pp-specs FILES_ONLY)
pp_pin_source_dir(pp-specs _pp_specs_src)

set(PP_SPECS_VECTORS_DIR "${_pp_specs_src}/vectors")
if(NOT EXISTS "${PP_SPECS_VECTORS_DIR}/manifest.json")
  message(FATAL_ERROR "pp-specs at ${_pp_specs_src} has no vectors/manifest.json: not a pp-specs checkout?")
endif()
