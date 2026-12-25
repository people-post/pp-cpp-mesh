#include "mesh/reach/relays/LastGoodRelayStore.h"
#include "mesh/reach/relays/MeshNodeReputation.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <string>
#include <vector>

namespace pp::mesh {
namespace {

// Written before these files were the mesh's, by the code that moved here (schema version 1, pp-specs DG010 step 5):
// a device that kept them reads and writes them here as before.
const std::filesystem::path kWritten = std::filesystem::path(PP_MESH_REACH_TEST_DATA_DIR) / "relay-files-v1";

std::string ReadAll(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

class RelayFilesCompatTest : public ::testing::Test {
protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() /
           ("pp_mesh_relay_files_" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()) + "_" +
            std::to_string(reinterpret_cast<uintptr_t>(this)));
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
  }
  void TearDown() override { std::filesystem::remove_all(dir_); }

  std::filesystem::path dir_;
};

TEST_F(RelayFilesCompatTest, TheLastGoodRelaysFileReadsAndSavesTheSameBytes) {
  const std::filesystem::path path = dir_ / "mesh_last_good_relays.json";
  std::filesystem::copy_file(kWritten / "mesh_last_good_relays.json", path);
  LastGoodRelayStore store(path.string());
  store.Load();
  EXPECT_EQ(store.Relays(), (std::vector<std::string>{"12D3KooWRelayNew", "12D3KooWRelayMid", "12D3KooWRelayOld"}));
  std::filesystem::remove(path);
  store.Save();
  EXPECT_EQ(ReadAll(path), ReadAll(kWritten / "mesh_last_good_relays.json"));
}

TEST_F(RelayFilesCompatTest, TheReputationFileReadsAndTheSameHistoryWritesTheSameBytes) {
  const int64_t t0 = 1767225600000; // the history the file was written from
  const int64_t second = t0 + MeshNodeReputation::kFirstDemotionMs;
  const int64_t until = second + 2 * MeshNodeReputation::kFirstDemotionMs;

  const std::filesystem::path path = dir_ / "mesh_node_reputation.json";
  std::filesystem::copy_file(kWritten / "mesh_node_reputation.json", path);
  MeshNodeReputation read;
  read.SetPersistPath(path.string());
  read.Load();
  EXPECT_EQ(read.Strikes("12D3KooWLiar"), 2);
  EXPECT_TRUE(read.IsDemoted("12D3KooWLiar", "", until - 1));
  EXPECT_FALSE(read.IsDemoted("12D3KooWLiar", "", until));
  EXPECT_TRUE(read.IsDemoted("12D3KooWOther", "account:liar", until - 1)) << "its operator too";

  const std::filesystem::path again = dir_ / "again.json";
  MeshNodeReputation written;
  written.SetPersistPath(again.string());
  written.NoteContradiction("12D3KooWLiar", "account:liar", t0);
  written.NoteContradiction("12D3KooWLiar", "account:liar", second);
  EXPECT_EQ(ReadAll(again), ReadAll(kWritten / "mesh_node_reputation.json"));
}

} // namespace
} // namespace pp::mesh
