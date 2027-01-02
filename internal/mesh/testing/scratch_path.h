#pragma once

#include <filesystem>
#include <string>
#include <string_view>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace pp::mesh::test {

/**
 * A path under the system's temp folder that is this process's alone: `prefix`, the process id, then `suffix` (".json"
 * for a file). ctest runs each test as its own process, several at once, and two test trees can run on one machine
 * together: a name that differs by neither (a time-based seed, an address that repeats from one process to the next)
 * can be the same in two of them, and then one test's files are another's. Within a process the tests run one at a
 * time: a test that uses one name (a fixture's folder) makes it afresh and removes it after.
 */
inline std::filesystem::path ScratchPath(const std::string_view prefix, const std::string_view suffix = {}) {
  std::string name(prefix);
  name += "_";
#ifdef _WIN32
  name += std::to_string(::_getpid());
#else
  name += std::to_string(::getpid());
#endif
  name += suffix;
  return std::filesystem::temp_directory_path() / name;
}

} // namespace pp::mesh::test
