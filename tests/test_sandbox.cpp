// Hostile-archive tests: every malformed or malicious tar that the corpus
// could serve must be rejected with an integrity error, and nothing may be
// written outside the extraction sandbox.
#include <catch2/catch_test_macros.hpp>

#include "test_util.hpp"

#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace gdtest;
using geodepot::ErrorCode;

namespace {

std::string read(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void write_text(const fs::path& p, const std::string& s) {
  std::ofstream(p, std::ios::binary) << s;
}

// A one-item fixture whose single case is {"evil", "data"}.
TestEnv evil_env() {
  return TestEnv({{"evil", "data", file_payload("legitimate\n")}},
                 {{"all", {"evil/data"}}});
}

// Replaces the served archive with a hostile one, re-pins the lock, and
// asserts that prepare fails with the given code.
void require_rejected(TestEnv& env, const std::function<void(TarWriter&)>& build,
                       ErrorCode code = ErrorCode::integrity) {
  env.fixture.replace_archive("evil/data", build);
  env.write_lock();
  REQUIRE(expect_error([&] { env.prepare("all"); }) == code);
}

}  // namespace

TEST_CASE("path traversal entries are rejected", "[sandbox]") {
  TestEnv env = evil_env();
  fs::path escape = env.tmp.path() / "escape.txt";
  require_rejected(env, [&](TarWriter& w) {
    w.add_file("../escape.txt", "pwned\n");
  });
  REQUIRE_FALSE(fs::exists(escape));
}

TEST_CASE("absolute path entries are rejected", "[sandbox]") {
  TestEnv env = evil_env();
  fs::path target = env.tmp.path() / "geodepot-absolute-evil";
  require_rejected(env, [&](TarWriter& w) {
    w.add_file(target.string(), "pwned\n");
  });
  REQUIRE_FALSE(fs::exists(target));
}

TEST_CASE("backslash path entries are rejected", "[sandbox]") {
  TestEnv env = evil_env();
  require_rejected(env, [&](TarWriter& w) {
    w.add_file("data\\evil", "pwned\n");
  });
}

TEST_CASE("symlink entries are rejected", "[sandbox]") {
  SECTION("symlink as the data item") {
    TestEnv env = evil_env();
    require_rejected(env, [&](TarWriter& w) {
      w.add_symlink("data", "/etc/passwd");
    });
  }

  SECTION("symlink inside a directory payload") {
    TestEnv env = evil_env();
    require_rejected(env, [&](TarWriter& w) {
      w.add_dir("data");
      w.add_file("data/real.txt", "legitimate\n");
      w.add_symlink("data/link", "/etc/passwd");
    });
  }
}

TEST_CASE("hardlink entries are rejected", "[sandbox]") {
  TestEnv env = evil_env();
  require_rejected(env, [&](TarWriter& w) {
    w.add_hardlink("data", "/etc/passwd");
  });
}

TEST_CASE("special file entries are rejected", "[sandbox]") {
  TestEnv env = evil_env();
  require_rejected(env, [&](TarWriter& w) {
    w.add_fifo("data");
  });
}

TEST_CASE("an unexpected top-level member is rejected", "[sandbox]") {
  TestEnv env = evil_env();
  require_rejected(env, [&](TarWriter& w) {
    w.add_file("other", "surprise\n");
  });
}

TEST_CASE("an archive that expands beyond the pinned data size is rejected",
          "[sandbox]") {
  TestEnv env = evil_env();
  require_rejected(env,
                   [&](TarWriter& w) {
                     w.add_file("data", std::string(5 * 1024 * 1024, 'A'));
                   },
                   ErrorCode::integrity);
  // The 5 MiB member must not have been written out under the claim that
  // the data item is tiny.
  REQUIRE(env.fixture.props.at("evil/data").data_size < 1024 * 1024);
}

TEST_CASE("a truncated archive is rejected", "[sandbox]") {
  TestEnv env = evil_env();
  fs::path tar = env.fixture.archive_path("evil/data");
  std::string bytes = read(tar);
  fs::path stump = env.tmp.path() / "stump.tar";
  write_text(stump, bytes.substr(0, 512));  // header block only, no payload
  env.fixture.adopt_archive_file("evil/data", stump);
  env.write_lock();
  REQUIRE(expect_error([&] { env.prepare("all"); }) == ErrorCode::integrity);
}

TEST_CASE("nothing is written outside the cache root", "[sandbox]") {
  TestEnv env = evil_env();
  require_rejected(env, [&](TarWriter& w) {
    w.add_file("data", "legitimate\n");
    w.add_file("data/../../escape.txt", "pwned\n");
  });
  REQUIRE_FALSE(fs::exists(env.tmp.path() / "escape.txt"));
  REQUIRE_FALSE(fs::exists(env.tmp.path() / "cache" / "escape.txt"));
}
