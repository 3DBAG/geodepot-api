// Unit tests for geodepot::prepare against a loopback HTTP fixture
// repository. Every test is hermetic: no external network access.
#include <catch2/catch_test_macros.hpp>

#include "test_util.hpp"

#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace gdtest;
using geodepot::ErrorCode;

namespace {

std::vector<DataItem> standard_items() {
  return {
      {"alpha", "points", file_payload("alpha points payload\n")},
      {"beta", "blocks",
       dir_payload({{"blocks.json", "{\"type\":\"CityJSON\"}\n"},
                    {"sub/inner.json", "inner payload\n"}})},
  };
}

std::map<std::string, std::vector<std::string>> standard_suites() {
  return {{"all", {"alpha/points", "beta/blocks"}},
          {"alpha", {"alpha/points"}}};
}

TestEnv standard_env() { return TestEnv(standard_items(), standard_suites()); }

std::string read(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void write_text(const fs::path& p, const std::string& s) {
  std::ofstream(p, std::ios::binary) << s;
}

std::vector<fs::path> part_files(const fs::path& root) {
  std::vector<fs::path> out;
  if (!fs::exists(root)) return out;
  for (auto& e : fs::recursive_directory_iterator(root))
    if (e.is_regular_file() && e.path().extension() == ".part")
      out.push_back(e.path());
  return out;
}

fs::path expected_root(const TestEnv& env) {
  return env.cache / sha256_bytes(env.server->url()).hash / env.fixture.index_sha256 /
         "root";
}

}  // namespace

TEST_CASE("prepare materializes the pinned suite under the cache root",
          "[geodepot]") {
  TestEnv env = standard_env();
  fs::path root = env.prepare("all");

  REQUIRE(root == expected_root(env));
  REQUIRE(read(root / "alpha" / "points") == "alpha points payload\n");
  REQUIRE(read(root / "beta" / "blocks" / "blocks.json") ==
          "{\"type\":\"CityJSON\"}\n");
  REQUIRE(read(root / "beta" / "blocks" / "sub" / "inner.json") ==
          "inner payload\n");
  REQUIRE(part_files(env.cache).empty());

  SECTION("a second prepare is cached and idempotent") {
    fs::path again = env.prepare("all");
    REQUIRE(again == root);
    REQUIRE(read(root / "alpha" / "points") == "alpha points payload\n");
  }

  SECTION("a corrupted cached item is repaired on the next prepare") {
    write_text(root / "alpha" / "points", "tampered\n");
    fs::path repaired = env.prepare("all");
    REQUIRE(repaired == root);
    REQUIRE(read(root / "alpha" / "points") == "alpha points payload\n");
  }

  SECTION("a subset suite only materializes its own cases") {
    TestEnv fresh = standard_env();
    fs::path sub = fresh.prepare("alpha");
    REQUIRE(sub == expected_root(fresh));
    REQUIRE(fs::exists(sub / "alpha" / "points"));
    REQUIRE_FALSE(fs::exists(sub / "beta"));
  }
}

TEST_CASE("offline mode reads the cache and reports misses as network errors",
          "[geodepot]") {
  SECTION("cold cache") {
    TestEnv env = standard_env();
    REQUIRE(expect_error([&] { env.prepare("all", true); }) ==
            ErrorCode::network);
  }

  SECTION("warm cache") {
    TestEnv env = standard_env();
    fs::path root = env.prepare("all");
    fs::path offline_root = env.prepare("all", true);
    REQUIRE(offline_root == root);
    REQUIRE(read(offline_root / "alpha" / "points") == "alpha points payload\n");
  }
}

TEST_CASE("the pinned index digest rejects a mutated remote index",
          "[geodepot][integrity]") {
  TestEnv env = standard_env();
  // Rewrite the served index with different bytes (same JSON, different
  // formatting) without touching the lock.
  json idx = json::parse(std::ifstream(env.fixture.index_path()));
  write_text(env.fixture.index_path(), idx.dump());
  REQUIRE(expect_error([&] { env.prepare("all"); }) == ErrorCode::integrity);
}

TEST_CASE("release metadata must match the lock", "[geodepot][metadata]") {
  SECTION("version mismatch") {
    TestEnv env = standard_env();
    env.fixture.mutate_release([](json& rel) { rel["version"] = "9.9.9"; });
    REQUIRE(expect_error([&] { env.prepare("all"); }) == ErrorCode::metadata);
  }

  SECTION("index digest mismatch") {
    TestEnv env = standard_env();
    env.fixture.mutate_release(
        [](json& rel) { rel["index_sha256"] = std::string(64, '0'); });
    REQUIRE(expect_error([&] { env.prepare("all"); }) == ErrorCode::metadata);
  }

  SECTION("incomplete release status") {
    TestEnv env = standard_env();
    env.fixture.mutate_release([](json& rel) { rel["status"] = "partial"; });
    REQUIRE(expect_error([&] { env.prepare("all"); }) == ErrorCode::metadata);
  }

  SECTION("index feature without data_size") {
    TestEnv env = standard_env();
    env.fixture.mutate_index([](json& idx) {
      idx["features"][0]["properties"].erase("data_size");
    });
    env.write_lock();
    REQUIRE(expect_error([&] { env.prepare("all"); }) == ErrorCode::metadata);
  }

  SECTION("suite entry absent from the index") {
    TestEnv env = standard_env();
    env.fixture.mutate_release([](json& rel) {
      rel["suites"]["all"]["casespecs"].push_back("ghost/none");
    });
    REQUIRE(expect_error([&] { env.prepare("all"); }) == ErrorCode::metadata);
  }
}

TEST_CASE("corrupted archives are rejected", "[geodepot][integrity]") {
  SECTION("archive content does not match the pinned data digest") {
    TestEnv env = standard_env();
    env.fixture.replace_archive("alpha/points", [](TarWriter& w) {
      w.add_file("points", "not the promised content\n");
    });
    env.write_lock();
    REQUIRE(expect_error([&] { env.prepare("all"); }) == ErrorCode::integrity);
  }

  SECTION("truncated archive") {
    TestEnv env = standard_env();
    fs::path tar = env.fixture.archive_path("alpha/points");
    std::string bytes = read(tar);
    fs::path stump = env.tmp.path() / "stump.tar";
    write_text(stump, bytes.substr(0, bytes.size() / 2));
    env.fixture.adopt_archive_file("alpha/points", stump);
    env.write_lock();
    REQUIRE(expect_error([&] { env.prepare("all"); }) == ErrorCode::integrity);
  }

  SECTION("download larger than the pinned archive size") {
    TestEnv env = standard_env();
    env.fixture.mutate_index([](json& idx) {
      idx["features"][0]["properties"]["archive_size"] = 8;
    });
    env.write_lock();
    REQUIRE(expect_error([&] { env.prepare("all"); }) == ErrorCode::integrity);
  }
}

TEST_CASE("an interrupted download is retried and leaves no partial files",
          "[geodepot]") {
  TestEnv env = standard_env();
  env.server->set_truncate_once("/.geodepot/cases/alpha/points.tar", 16);
  fs::path root = env.prepare("all");
  REQUIRE(read(root / "alpha" / "points") == "alpha points payload\n");
  REQUIRE(part_files(env.cache).empty());
}

TEST_CASE("concurrent prepares against the same cache all succeed",
          "[geodepot]") {
  TestEnv env = standard_env();
  fs::path root = expected_root(env);
  std::vector<fs::path> results(4);
  std::vector<std::thread> threads;
  for (int i = 0; i < 4; ++i)
    threads.emplace_back([&, i] { results[i] = env.prepare("all"); });
  for (auto& t : threads) t.join();
  for (auto& r : results) REQUIRE(r == root);
  REQUIRE(read(root / "alpha" / "points") == "alpha points payload\n");
  REQUIRE(read(root / "beta" / "blocks" / "sub" / "inner.json") ==
          "inner payload\n");
  REQUIRE(part_files(env.cache).empty());
}

TEST_CASE("invalid options and lock files report cli errors", "[geodepot][cli]") {
  TestEnv env = standard_env();

  SECTION("missing lock file") {
    REQUIRE(expect_error([&] {
      geodepot::prepare({env.tmp.path() / "absent.lock", env.cache, "all"});
    }) == ErrorCode::cli);
  }

  SECTION("lock file is not valid JSON") {
    fs::path bad = env.tmp.path() / "bad.lock";
    write_text(bad, "not json");
    REQUIRE(expect_error([&] {
      geodepot::prepare({bad, env.cache, "all"});
    }) == ErrorCode::cli);
  }

  SECTION("non-HTTP remote") {
    fs::path lock = env.tmp.path() / "ftp.lock";
    json j = json::parse(std::ifstream(env.lock));
    j["remote"] = "ftp://example.invalid/corpus";
    write_text(lock, j.dump(2));
    REQUIRE(expect_error([&] {
      geodepot::prepare({lock, env.cache, "all"});
    }) == ErrorCode::cli);
  }

  SECTION("malformed index digest in the lock") {
    fs::path lock = env.tmp.path() / "digest.lock";
    json j = json::parse(std::ifstream(env.lock));
    j["index_sha256"] = "not-a-digest";
    write_text(lock, j.dump(2));
    REQUIRE(expect_error([&] {
      geodepot::prepare({lock, env.cache, "all"});
    }) == ErrorCode::cli);
  }

  SECTION("empty suite name") {
    REQUIRE(expect_error([&] { env.prepare(""); }) == ErrorCode::cli);
  }
}

TEST_CASE("absent remote resources report missing errors", "[geodepot][missing]") {
  SECTION("unknown suite") {
    TestEnv env = standard_env();
    REQUIRE(expect_error([&] { env.prepare("ghost"); }) == ErrorCode::missing);
  }

  SECTION("release.json returns 404") {
    TestEnv env = standard_env();
    env.server->set_status("/release.json", 404);
    REQUIRE(expect_error([&] { env.prepare("all"); }) == ErrorCode::missing);
  }

  SECTION("case archive returns 404") {
    TestEnv env = standard_env();
    env.server->set_status("/.geodepot/cases/alpha/points.tar", 404);
    REQUIRE(expect_error([&] { env.prepare("all"); }) == ErrorCode::missing);
  }
}

TEST_CASE("unreachable or failing remotes report network errors",
          "[geodepot][network]") {
  SECTION("connection refused") {
    TestEnv env = standard_env();
    fs::path lock = env.tmp.path() / "dead.lock";
    json j = json::parse(std::ifstream(env.lock));
    j["remote"] = "http://127.0.0.1:1";
    write_text(lock, j.dump(2));
    REQUIRE(expect_error([&] {
      geodepot::prepare({lock, env.cache, "all"});
    }) == ErrorCode::network);
  }

  SECTION("HTTP 500 on the index") {
    TestEnv env = standard_env();
    env.server->set_status("/.geodepot/index.geojson", 500);
    REQUIRE(expect_error([&] { env.prepare("all"); }) == ErrorCode::network);
  }
}

TEST_CASE("an unusable cache location reports a cache error", "[geodepot][cache]") {
  TestEnv env = standard_env();
  fs::path file_cache = env.tmp.path() / "file-cache";
  write_text(file_cache, "occupied");
  REQUIRE(expect_error([&] {
    geodepot::prepare({env.lock, file_cache, "all"});
  }) == ErrorCode::cache);
}

TEST_CASE("redirect handling", "[geodepot][network]") {
  SECTION("a same-server redirect is followed") {
    TestEnv env = standard_env();
    fs::copy(env.fixture.release_path(), env.docroot / "release-alt.json");
    env.server->set_redirect("/release.json", "/release-alt.json");
    fs::path root = env.prepare("all");
    REQUIRE(read(root / "alpha" / "points") == "alpha points payload\n");
  }

  SECTION("a cross-scheme redirect is refused") {
    TestEnv env = standard_env();
    env.server->set_redirect("/release.json", "ftp://127.0.0.1/evil");
    REQUIRE(expect_error([&] { env.prepare("all"); }) == ErrorCode::network);
  }

  SECTION("a redirect loop terminates with a network error") {
    TestEnv env = standard_env();
    env.server->set_redirect("/release.json", "/release.json");
    REQUIRE(expect_error([&] { env.prepare("all"); }) == ErrorCode::network);
  }
}
