// Frozen vectors of a seat at a media relay (pp-specs contracts/media/MEDIA_FRAMES.md § Vector cases):
//
//  - vectors/media_relay_seat_vectors.json, written by the client's repository: a session's `name` at a relay, which
//    the relay derives too (an older seat names its session by its id), and a seat's `seat_key`, as bytes and as the
//    wire's base64url text;
//  - vectors/media_relay_key_id_vectors.json, written here: the `key_id` a relay keeps for each of those seat keys.
//
// PP_WRITE_MEDIA_RELAY_KEY_ID_VECTORS=<path> writes the key_id file from the seat keys of the first: only with a new
// case, never to make a changed key_id pass.

#include "mesh/l4/media_relay/MediaRelaySeat.h"

#include "common/ValueJson.h"
#include "crypto/SodiumUtil.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <fstream>
#include <span>
#include <sstream>
#include <string>
#include <vector>

namespace pp::mesh {
namespace {

using common::Object;
using common::Value;

Object ReadObject(const char* path) {
  std::ifstream file(path, std::ios::binary);
  std::stringstream text;
  text << file.rdbuf();
  auto root = common::TryParseObject(text.str());
  EXPECT_TRUE(root) << path;
  return root.value_or(Object{});
}

std::vector<Object> Rows(const Object& root, const char* key) {
  std::vector<Object> rows;
  const common::Array* array = root.getArray(key);
  EXPECT_NE(array, nullptr) << key;
  if (!array) {
    return rows;
  }
  for (const Value& row : array->elements) {
    const Object* object = common::asObject(row);
    EXPECT_NE(object, nullptr) << key;
    if (object) {
      rows.push_back(*object);
    }
  }
  return rows;
}

std::string Field(const Object& row, const char* key) {
  auto value = row.getString(key);
  EXPECT_TRUE(value) << key;
  return value.value_or(std::string());
}

template <size_t N>
std::string Hex(const std::array<uint8_t, N>& bytes) {
  return crypto::BytesToHex(crypto::ByteVector(bytes.begin(), bytes.end()));
}

std::string Hex(std::span<const uint8_t> bytes) {
  return crypto::BytesToHex(crypto::ByteVector(bytes.begin(), bytes.end()));
}

/** The key id of the seat key in `hex`; none when it is not 32 bytes of hex. */
std::string KeyIdHexOf(const std::string& hex) {
  auto bytes = crypto::HexToBytes(hex);
  EXPECT_TRUE(bytes) << hex;
  auto key = MediaRelaySeatKey::CopyOf(bytes ? *bytes : crypto::ByteVector{});
  EXPECT_TRUE(key) << hex;
  return key ? Hex(MediaRelayKeyIdOf(*key)) : std::string("<not a seat key>");
}

/** The key_id file as this build makes it from the seat keys of the client's file. */
Object BuildKeyIdVectors() {
  Object root;
  root.set("format", "pp media relay key id vectors v1");
  root.set("about",
           "The id a media relay keeps for a seat key, control v2 (contracts/media/MEDIA_FRAMES.md, Seats "
           "and keys): key_id = SHA-256(\"pp-mesh media-relay key id v2\" || seat_key), its first 16 bytes. "
           "The seat keys are those of media_relay_seat_vectors.json, row for row.");
  std::vector<Value> rows;
  for (const Object& seat : Rows(ReadObject(PP_MEDIA_RELAY_SEAT_VECTORS_PATH), "seat_keys")) {
    const std::string seat_key_hex = Field(seat, "seat_key_hex");
    Object row;
    row.set("name", Field(seat, "name"));
    row.set("seat_key_hex", seat_key_hex);
    row.set("key_id_hex", KeyIdHexOf(seat_key_hex));
    rows.push_back(common::ObjectValue(std::move(row)));
  }
  root.set("key_ids", common::ArrayValue(std::move(rows)));
  return root;
}

// The relay derives a v1 seat's name itself, so it must be the client's, byte for byte, and read back from the wire.
TEST(MediaRelaySeatVectorsTest, TheNamesAreTheClientsNames) {
  const auto rows = Rows(ReadObject(PP_MEDIA_RELAY_SEAT_VECTORS_PATH), "names");
  ASSERT_FALSE(rows.empty());
  for (const Object& row : rows) {
    SCOPED_TRACE(Field(row, "name"));
    auto name = MediaRelayNameAt(Field(row, "session_id"), Field(row, "peer"));
    ASSERT_TRUE(name);
    EXPECT_EQ(Hex(*name), Field(row, "session_name_hex"));
    EXPECT_EQ(MediaRelayNameText(*name), Field(row, "session_name_wire"));
    auto read = MediaRelayNameFromText(Field(row, "session_name_wire"));
    ASSERT_TRUE(read);
    EXPECT_EQ(*read, *name);
  }
}

TEST(MediaRelaySeatVectorsTest, TheSeatKeysReadFromTheirWireText) {
  const auto rows = Rows(ReadObject(PP_MEDIA_RELAY_SEAT_VECTORS_PATH), "seat_keys");
  ASSERT_FALSE(rows.empty());
  for (const Object& row : rows) {
    SCOPED_TRACE(Field(row, "name"));
    auto key = MediaRelaySeatKeyFromText(Field(row, "seat_key_wire"));
    ASSERT_TRUE(key);
    EXPECT_EQ(Hex(key->View()), Field(row, "seat_key_hex"));
    std::string text = MediaRelaySeatKeyText(*key);
    EXPECT_EQ(text, Field(row, "seat_key_wire"));
    crypto::WipeWhole(text);
  }
}

TEST(MediaRelaySeatVectorsTest, TheKeyIdFileIsWhatThisBuildMakes) {
  if (const char* out = std::getenv("PP_WRITE_MEDIA_RELAY_KEY_ID_VECTORS"); out && *out) {
    std::ofstream file(out, std::ios::binary);
    file << common::DumpJson(BuildKeyIdVectors(), 2) << "\n";
    ASSERT_TRUE(file.good()) << out;
    GTEST_SKIP() << "wrote " << out;
  }
  const Object root = ReadObject(PP_MEDIA_RELAY_KEY_ID_VECTORS_PATH);
  ASSERT_FALSE(Rows(root, "key_ids").empty());
  EXPECT_EQ(common::DumpJson(root, 2), common::DumpJson(BuildKeyIdVectors(), 2))
      << "a changed key_id is a new key id version, never a regenerated file";
}

} // namespace
} // namespace pp::mesh
