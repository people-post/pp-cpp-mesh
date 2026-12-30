// The mesh's own sources hear a peer over a link, never at an address a caller states: the address-only NoteHeard
// forms (DhtRoutingTable's, DhtClient's, DhtServer's callback) are kept for consumers until the next major and called
// by nothing in the library (docs/DHT.md § 4.2 Diversity). This reads the library's sources, outside tests and fuzz
// targets, and fails on a call to any of them.

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

// The text with comments and string or character literals blanked (newlines kept, so offsets keep their lines).
std::string Code(const std::string& text) {
  std::string out = text;
  std::size_t i = 0;
  const std::size_t n = text.size();
  auto blank = [&](const std::size_t from, const std::size_t to) {
    for (std::size_t j = from; j < to && j < n; ++j) {
      if (out[j] != '\n') {
        out[j] = ' ';
      }
    }
  };
  while (i < n) {
    if (text.compare(i, 2, "//") == 0) {
      const std::size_t end = text.find('\n', i);
      blank(i, end == std::string::npos ? n : end);
      i = end == std::string::npos ? n : end;
    } else if (text.compare(i, 2, "/*") == 0) {
      const std::size_t end = text.find("*/", i + 2);
      const std::size_t stop = end == std::string::npos ? n : end + 2;
      blank(i, stop);
      i = stop;
    } else if (text.compare(i, 2, "R\"") == 0) {
      const std::size_t open = text.find('(', i + 2);
      // Built by appending: GCC 12 at -O2 and up warns falsely (-Wrestrict, inside the standard library) on ")" + a
      // temporary std::string.
      std::string close = ")";
      close += text.substr(i + 2, open - (i + 2));
      close += '"';
      const std::size_t end = open == std::string::npos ? std::string::npos : text.find(close, open);
      const std::size_t stop = end == std::string::npos ? n : end + close.size();
      blank(i, stop);
      i = stop;
    } else if (text[i] == '"' || text[i] == '\'') {
      const char quote = text[i];
      std::size_t j = i + 1;
      while (j < n && text[j] != quote && text[j] != '\n') {
        j += text[j] == '\\' ? 2 : 1;
      }
      blank(i, j + 1);
      i = j + 1;
    } else {
      ++i;
    }
  }
  return out;
}

// The top-level arguments of the call whose '(' is at `open`, trimmed.
std::vector<std::string> ArgsAt(const std::string& code, const std::size_t open) {
  std::vector<std::string> args;
  std::string current;
  int depth = 0;
  for (std::size_t i = open; i < code.size(); ++i) {
    const char c = code[i];
    if (c == '(' || c == '{' || c == '[') {
      if (depth++ == 0) {
        continue;
      }
    } else if (c == ')' || c == '}' || c == ']') {
      if (--depth == 0) {
        break;
      }
    } else if (c == ',' && depth == 1) {
      args.push_back(current);
      current.clear();
      continue;
    }
    current += c;
  }
  const auto trim = [](std::string s) {
    const std::size_t first = s.find_first_not_of(" \t\n");
    const std::size_t last = s.find_last_not_of(" \t\n");
    return first == std::string::npos ? std::string{} : s.substr(first, last - first + 1);
  };
  if (!trim(current).empty() || !args.empty()) {
    args.push_back(current);
  }
  for (std::string& arg : args) {
    arg = trim(arg);
  }
  return args;
}

bool IsIdentChar(const char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

// The receiver a call at `at` is made on (`table_` in `table_.NoteHeard(`), or "" for a call on `this`.
std::string ReceiverBefore(const std::string& code, std::size_t at) {
  std::size_t end = at;
  if (end >= 1 && code[end - 1] == '.') {
    end -= 1;
  } else if (end >= 2 && code.compare(end - 2, 2, "->") == 0) {
    end -= 2;
  } else {
    return {};
  }
  std::size_t begin = end;
  while (begin > 0 && (IsIdentChar(code[begin - 1]) || code[begin - 1] == ')' || code[begin - 1] == '(')) {
    --begin;
  }
  return code.substr(begin, end - begin);
}

// The word before `at`, skipping blanks: a type name there makes it a declaration, `::` a definition.
std::string WordBefore(const std::string& code, std::size_t at) {
  while (at > 0 && (code[at - 1] == ' ' || code[at - 1] == '\t' || code[at - 1] == '\n')) {
    --at;
  }
  if (at >= 2 && code.compare(at - 2, 2, "::") == 0) {
    return "::";
  }
  std::size_t begin = at;
  while (begin > 0 && IsIdentChar(code[begin - 1])) {
    --begin;
  }
  return code.substr(begin, at - begin);
}

struct Found {
  std::vector<std::string> address_only; // where, and what
  int link_calls = 0;
  int servers_built = 0;
};

void Scan(const fs::path& file, const std::string& relative, Found& found) {
  std::ifstream in(file, std::ios::binary);
  std::stringstream buffer;
  buffer << in.rdbuf();
  std::string text = buffer.str();
  text.erase(std::remove(text.begin(), text.end(), '\r'), text.end()); // a CRLF checkout reads as the LF one
  const std::string code = Code(text);
  const auto line_of = [&](const std::size_t at) {
    return relative + ":" + std::to_string(1 + std::count(code.begin(), code.begin() + static_cast<long>(at), '\n'));
  };

  const std::string call = "NoteHeard(";
  // An address-only form's own body may hand on to another address-only form (DhtClient's to the table's).
  std::size_t address_only_body_end = 0;
  for (std::size_t at = code.find(call); at != std::string::npos; at = code.find(call, at + 1)) {
    if (at > 0 && IsIdentChar(code[at - 1])) {
      continue; // another name ending in NoteHeard
    }
    const std::string before = WordBefore(code, at);
    const std::string receiver = ReceiverBefore(code, at);
    if (before == "::") {
      const std::size_t params = ArgsAt(code, at + call.size() - 1).size();
      const bool table = code.rfind("DhtRoutingTable::", at) == at - 17;
      if ((table && params == 3) || (!table && params == 2)) {
        std::size_t body = code.find('{', at);
        for (int depth = 0; body < code.size(); ++body) {
          depth += code[body] == '{' ? 1 : code[body] == '}' ? -1 : 0;
          if (depth == 0) {
            break;
          }
        }
        address_only_body_end = body;
      }
      continue; // a definition
    }
    if (receiver.empty() && !before.empty() && before != "return") {
      continue; // a declaration
    }
    if (at < address_only_body_end) {
      continue;
    }
    const std::size_t args = ArgsAt(code, at + call.size() - 1).size();
    const bool on_table = receiver.find("table") != std::string::npos || receiver.find("Table") != std::string::npos;
    if ((on_table && args == 3) || (!on_table && args == 2)) {
      found.address_only.push_back(line_of(at) + ": " + (receiver.empty() ? "" : receiver + ".") + "NoteHeard with " +
                                   std::to_string(args) + " arguments");
    } else {
      ++found.link_calls;
    }
  }

  // DhtServer's callback: the address-only type named, or a server built with anything but the link form.
  if (relative.find("serve/DhtServer.") != std::string::npos) {
    return;
  }
  const std::string type = "DhtServer::NoteHeard";
  for (std::size_t at = code.find(type); at != std::string::npos; at = code.find(type, at + 1)) {
    if (at + type.size() >= code.size() || !IsIdentChar(code[at + type.size()])) {
      found.address_only.push_back(line_of(at) + ": DhtServer::NoteHeard named");
    }
  }
  for (const std::string built : {"make_unique<DhtServer>(", "DhtServer>(", " DhtServer("}) {
    for (std::size_t at = code.find(built); at != std::string::npos; at = code.find(built, at + 1)) {
      if (built == "DhtServer>(" && at >= 12 && code.compare(at - 12, 12, "make_unique<") == 0) {
        continue; // counted as make_unique<DhtServer>(
      }
      const std::vector<std::string> args = ArgsAt(code, at + built.size() - 1);
      ++found.servers_built;
      if (args.size() < 4 || args[3].rfind("DhtServer::NoteHeardOnLink", 0) != 0) {
        found.address_only.push_back(line_of(at) + ": a DhtServer built without DhtServer::NoteHeardOnLink");
      }
    }
  }
}

TEST(DhtHeardCallersTest, NothingInTheLibraryHearsAPeerAtAnAddressItsCallerStates) {
  const fs::path root{PP_MESH_SOURCE_DIR};
  Found found;
  for (const char* top : {"src", "include"}) {
    for (auto it = fs::recursive_directory_iterator(root / top); it != fs::recursive_directory_iterator(); ++it) {
      const std::string name = it->path().filename().string();
      if (it->is_directory() && (name == "tests" || name == "fuzz")) {
        it.disable_recursion_pending();
        continue;
      }
      const std::string ext = it->path().extension().string();
      if (it->is_regular_file() && (ext == ".cpp" || ext == ".h")) {
        Scan(it->path(), fs::relative(it->path(), root).generic_string(), found);
      }
    }
  }
  for (const std::string& where : found.address_only) {
    ADD_FAILURE() << where;
  }
  // The reading found the calls it is meant to look at: the link form, and the server the mesh builds.
  EXPECT_GE(found.link_calls, 4);
  EXPECT_GE(found.servers_built, 1);
}

// A checkout with CRLF line endings (Windows) is read as the same code: a server built with the link form, a link-form
// call and an address-only call, each with a line break inside its arguments.
TEST(DhtHeardCallersTest, ACrlfCheckoutReadsAsTheSameCode) {
  // Built by appending: GCC 12 warns falsely (-Wrestrict) on a literal + a temporary std::string.
  std::string name = "dht_heard_callers_crlf_";
  name += std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
  const fs::path dir = fs::temp_directory_path() / name;
  fs::create_directories(dir);
  const fs::path file = dir / "Snippet.cpp";
  {
    std::ofstream out(file, std::ios::binary);
    out << "void F() {\r\n"
           "  auto server = std::make_unique<DhtServer>(a, b, c,\r\n"
           "      DhtServer::NoteHeardOnLink(x));\r\n"
           "  table_.NoteHeard(peer,\r\n"
           "      link, record, net);\r\n"
           "  client_.NoteHeard(peer,\r\n"
           "      address);\r\n"
           "}\r\n";
  }
  Found found;
  Scan(file, "Snippet.cpp", found);
  fs::remove_all(dir);
  EXPECT_EQ(found.servers_built, 1);
  EXPECT_EQ(found.link_calls, 1);
  ASSERT_EQ(found.address_only.size(), 1u);
  EXPECT_EQ(found.address_only[0], "Snippet.cpp:6: client_.NoteHeard with 2 arguments");
}

} // namespace
