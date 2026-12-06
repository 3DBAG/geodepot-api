// Shared helpers for the geodepot unit tests: SHA-256 digests, the directory
// content digest used by the corpus contract, a libarchive tar writer, a
// local fixture repository builder, and a loopback HTTP server.
#pragma once

#include <geodepot/geodepot.h>

#include <archive.h>
#include <archive_entry.h>
#include <nlohmann/json.hpp>
#include <openssl/sha.h>

#include <atomic>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using gd_socket_t = SOCKET;
constexpr gd_socket_t GD_INVALID_SOCKET = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
using gd_socket_t = int;
constexpr gd_socket_t GD_INVALID_SOCKET = -1;
#endif

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace gdtest {

// ---------------------------------------------------------------------------
// Digests

struct Digest {
  std::string hash;
  uint64_t size = 0;
};

namespace detail {
struct Hasher {
  SHA256_CTX ctx{};
  Hasher() { SHA256_Init(&ctx); }
  void add(const void* data, size_t n) { SHA256_Update(&ctx, data, n); }
  std::string done() {
    unsigned char d[SHA256_DIGEST_LENGTH];
    SHA256_Final(d, &ctx);
    static constexpr char x[] = "0123456789abcdef";
    std::string s(64, '0');
    for (int i = 0; i < 32; ++i) {
      s[i * 2] = x[d[i] >> 4];
      s[i * 2 + 1] = x[d[i] & 15];
    }
    return s;
  }
};
inline void add_u64be(Hasher& h, uint64_t v) {
  unsigned char b[8];
  for (int i = 7; i >= 0; --i) {
    b[i] = v & 255;
    v >>= 8;
  }
  h.add(b, 8);
}
}  // namespace detail

inline Digest sha256_bytes(std::string_view data) {
  detail::Hasher h;
  h.add(data.data(), data.size());
  return {h.done(), data.size()};
}

inline Digest sha256_file(const fs::path& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot read " + path.string());
  detail::Hasher h;
  std::string buf(65536, '\0');
  uint64_t n = 0;
  while (f.read(buf.data(), buf.size()) || f.gcount()) {
    auto k = static_cast<size_t>(f.gcount());
    h.add(buf.data(), k);
    n += k;
  }
  return {h.done(), n};
}

// Replicates the corpus directory digest: sorted UTF-8 relative POSIX paths,
// each prefixed by its 8-byte big-endian path length and followed by its
// 8-byte big-endian file size and file bytes. A regular file digests to its
// plain SHA-256.
inline Digest content_digest(const fs::path& path) {
  if (fs::is_regular_file(path)) return sha256_file(path);
  if (!fs::is_directory(path)) throw std::runtime_error("not a file or directory");
  std::vector<fs::path> files;
  for (auto& e : fs::recursive_directory_iterator(path)) {
    if (e.is_directory()) continue;
    if (e.is_symlink() || !e.is_regular_file())
      throw std::runtime_error("directory contains link or special file");
    files.push_back(e.path());
  }
  std::sort(files.begin(), files.end(), [&](auto& a, auto& b) {
    return a.lexically_relative(path).generic_string() <
           b.lexically_relative(path).generic_string();
  });
  detail::Hasher h;
  uint64_t total = 0;
  for (auto& f : files) {
    auto rel = f.lexically_relative(path).generic_string();
    auto d = sha256_file(f);
    detail::add_u64be(h, rel.size());
    h.add(rel.data(), rel.size());
    detail::add_u64be(h, d.size);
    std::ifstream in(f, std::ios::binary);
    std::string buf(65536, '\0');
    while (in.read(buf.data(), buf.size()) || in.gcount())
      h.add(buf.data(), in.gcount());
    total += d.size;
  }
  return {h.done(), total};
}

// ---------------------------------------------------------------------------
// RAII temporary directory

class TempDir {
 public:
  TempDir() {
    auto base = fs::temp_directory_path();
    static std::atomic<uint64_t> counter{0};
    std::string name = "geodepot-test-";
    name += std::to_string(static_cast<uint64_t>(
#if defined(_WIN32)
        GetCurrentProcessId()
#elif defined(__unix__) || defined(__APPLE__)
        ::getpid()
#else
        0
#endif
    ));
    path_ = base / (name + "-" + std::to_string(counter++));
    fs::create_directories(path_);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path_, ec);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  [[nodiscard]] const fs::path& path() const { return path_; }

 private:
  fs::path path_;
};

// ---------------------------------------------------------------------------
// Tar writer (libarchive write API)

class TarWriter {
 public:
  explicit TarWriter(const fs::path& path) : archive_(archive_write_new()) {
    if (!archive_) throw std::runtime_error("archive_write_new failed");
    archive_write_set_format_ustar(archive_);
    if (archive_write_open_filename(archive_, path.string().c_str()) != ARCHIVE_OK) {
      archive_write_free(archive_);
      archive_ = nullptr;
      throw std::runtime_error("cannot open " + path.string());
    }
  }
  ~TarWriter() {
    if (archive_) {
      archive_write_close(archive_);
      archive_write_free(archive_);
    }
  }
  TarWriter(const TarWriter&) = delete;
  TarWriter& operator=(const TarWriter&) = delete;

  void add_dir(const std::string& name) {
    archive_entry* e = archive_entry_new();
    archive_entry_set_pathname(e, name.c_str());
    archive_entry_set_filetype(e, AE_IFDIR);
    archive_entry_set_perm(e, 0755);
    archive_entry_set_size(e, 0);
    write_header(e);
    archive_entry_free(e);
  }
  void add_file(const std::string& name, std::string_view content) {
    archive_entry* e = archive_entry_new();
    archive_entry_set_pathname(e, name.c_str());
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_perm(e, 0644);
    archive_entry_set_size(e, content.size());
    write_header(e);
    if (archive_write_data(archive_, content.data(), content.size()) < 0)
      throw std::runtime_error(std::string("archive_write_data: ") +
                               archive_error_string(archive_));
    archive_entry_free(e);
  }
  void add_symlink(const std::string& name, const std::string& target) {
    archive_entry* e = archive_entry_new();
    archive_entry_set_pathname(e, name.c_str());
    archive_entry_set_filetype(e, AE_IFLNK);
    archive_entry_set_perm(e, 0777);
    archive_entry_set_symlink(e, target.c_str());
    archive_entry_set_size(e, 0);
    write_header(e);
    archive_entry_free(e);
  }
  void add_hardlink(const std::string& name, const std::string& target) {
    archive_entry* e = archive_entry_new();
    archive_entry_set_pathname(e, name.c_str());
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_perm(e, 0644);
    archive_entry_set_size(e, 0);
    archive_entry_set_hardlink(e, target.c_str());
    write_header(e);
    archive_entry_free(e);
  }
  void add_fifo(const std::string& name) {
    archive_entry* e = archive_entry_new();
    archive_entry_set_pathname(e, name.c_str());
    archive_entry_set_filetype(e, AE_IFIFO);
    archive_entry_set_perm(e, 0644);
    archive_entry_set_size(e, 0);
    write_header(e);
    archive_entry_free(e);
  }

 private:
  void write_header(archive_entry* e) {
    if (archive_write_header(archive_, e) != ARCHIVE_OK)
      throw std::runtime_error(std::string("archive_write_header: ") +
                               archive_error_string(archive_));
  }
  archive* archive_ = nullptr;
};

// ---------------------------------------------------------------------------
// Fixture repository

struct Payload {
  bool is_dir = false;
  std::string content;                      // file payload
  std::map<std::string, std::string> files;  // dir payload: relative POSIX path -> content
};

struct DataItem {
  std::string case_name;
  std::string data_name;
  Payload payload;
  [[nodiscard]] std::string key() const { return case_name + "/" + data_name; }
};

struct ArtProps {
  std::string data_sha256;
  std::string archive_sha256;
  uint64_t data_size = 0;
  uint64_t archive_size = 0;
};

class Fixture {
 public:
  fs::path root;
  std::string version;
  std::map<std::string, DataItem> items;
  std::map<std::string, std::vector<std::string>> suites;
  std::map<std::string, ArtProps> props;
  std::string index_sha256;

  [[nodiscard]] fs::path index_path() const { return root / ".geodepot" / "index.geojson"; }
  [[nodiscard]] fs::path release_path() const { return root / "release.json"; }
  [[nodiscard]] fs::path archive_path(const std::string& key) const {
    auto& item = items.at(key);
    return root / ".geodepot" / "cases" / item.case_name / (item.data_name + ".tar");
  }

  void write_lock(const fs::path& lock, const std::string& remote) const {
    json j = {{"version", version}, {"remote", remote}, {"index_sha256", index_sha256}};
    std::ofstream(lock) << j.dump(2) << '\n';
  }

  // Apply a mutation to the parsed index, then rewrite index.geojson,
  // recompute index_sha256 and refresh release.json. The lock must be
  // rewritten afterwards to pin the new digest.
  void mutate_index(const std::function<void(json&)>& fn) {
    json idx = json::parse(std::ifstream(index_path()));
    fn(idx);
    std::string bytes = idx.dump(2) + "\n";
    { std::ofstream out(index_path(), std::ios::binary); out << bytes; }
    index_sha256 = sha256_bytes(bytes).hash;
    write_release();
  }

  // Apply a mutation to release.json. The index digest is unaffected.
  void mutate_release(const std::function<void(json&)>& fn) {
    json rel = json::parse(std::ifstream(release_path()));
    fn(rel);
    std::ofstream(release_path()) << rel.dump(2) << '\n';
  }

  // Replace the archive of an item with a custom tar. When data_sha256 is
  // empty or data_size is zero the existing index values are kept.
  void replace_archive(const std::string& key,
                       const std::function<void(TarWriter&)>& build,
                       const std::string& data_sha256 = {},
                       uint64_t data_size = 0) {
    auto& p = props.at(key);
    if (!data_sha256.empty()) p.data_sha256 = data_sha256;
    if (data_size != 0) p.data_size = data_size;
    {
      TarWriter writer(archive_path(key));
      build(writer);
    }
    adopt_archive_file(key, archive_path(key));
  }

  // Point an item at an existing tar file on disk and refresh the index.
  void adopt_archive_file(const std::string& key, const fs::path& tar) {
    auto d = sha256_file(tar);
    auto& p = props.at(key);
    p.archive_sha256 = d.hash;
    p.archive_size = d.size;
    mutate_index([&](json& idx) {
      for (auto& f : idx["features"]) {
        auto& pr = f["properties"];
        if (pr["case_name"].get<std::string>() + "/" +
                pr["data_name"].get<std::string>() ==
            key) {
          pr["data_sha256"] = p.data_sha256;
          pr["data_size"] = p.data_size;
          pr["archive_sha256"] = p.archive_sha256;
          pr["archive_size"] = p.archive_size;
        }
      }
    });
  }

  void write_release() {
    json suites_json = json::object();
    for (auto& [name, keys] : suites)
      suites_json[name] = {{"casespecs", keys}};
    json cases_json = json::object();
    for (auto& [key, item] : items)
      cases_json[item.case_name] = {{"casespec", key}};
    json rel = {{"version", version},
                {"index", {{"path", ".geodepot/index.geojson"}, {"sha256", index_sha256}}},
                {"status", "complete"},
                {"cases", cases_json},
                {"suites", suites_json}};
    std::ofstream(release_path()) << rel.dump(2) << '\n';
  }
};

inline Fixture build_fixture(const fs::path& root, const std::string& version,
                             const std::vector<DataItem>& items,
                             const std::map<std::string, std::vector<std::string>>& suites) {
  Fixture f;
  f.root = root;
  f.version = version;
  f.suites = suites;
  fs::create_directories(root / ".geodepot" / "cases");

  for (auto& item : items) {
    f.items[item.key()] = item;
    fs::path case_dir = root / ".geodepot" / "cases" / item.case_name;
    fs::create_directories(case_dir);
    fs::path staging = case_dir / "staging";
    fs::create_directories(staging);
    fs::path payload_path = staging / item.data_name;
    if (item.payload.is_dir) {
      for (auto& [rel, content] : item.payload.files) {
        fs::path p = payload_path / fs::path(rel);
        fs::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary) << content;
      }
    } else {
      std::ofstream(payload_path, std::ios::binary) << item.payload.content;
    }
    auto data = content_digest(payload_path);
    {
      TarWriter writer(case_dir / (item.data_name + ".tar"));
      if (item.payload.is_dir) {
        writer.add_dir(item.data_name);
        for (auto& [rel, content] : item.payload.files)
          writer.add_file(item.data_name + "/" + rel, content);
      } else {
        writer.add_file(item.data_name, item.payload.content);
      }
    }
    fs::remove_all(staging);
    auto archive = sha256_file(case_dir / (item.data_name + ".tar"));
    f.props[item.key()] = ArtProps{data.hash, archive.hash, data.size, archive.size};
  }

  json idx = {{"type", "FeatureCollection"}, {"features", json::array()}};
  for (auto& item : items) {
    auto& p = f.props.at(item.key());
    idx["features"].push_back(
        {{"type", "Feature"},
         {"properties",
          {{"case_name", item.case_name},
           {"data_name", item.data_name},
           {"data_sha256", p.data_sha256},
           {"data_size", p.data_size},
           {"archive_sha256", p.archive_sha256},
           {"archive_size", p.archive_size}}}});
  }
  { std::ofstream out(f.index_path()); out << idx.dump(2) << '\n'; }
  f.index_sha256 = sha256_file(f.index_path()).hash;
  f.write_release();
  return f;
}

// ---------------------------------------------------------------------------
// Loopback HTTP server

class HttpServer {
 public:
  explicit HttpServer(fs::path docroot) : docroot_(std::move(docroot)) {
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
      throw std::runtime_error("WSAStartup failed");
#endif
    listen_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_ == GD_INVALID_SOCKET) throw std::runtime_error("socket failed");
    int one = 1;
    setsockopt(listen_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<char*>(&one), sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(listen_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(listen_, 16) != 0) {
      close_socket(listen_);
      throw std::runtime_error("cannot bind loopback server");
    }
    sockaddr_in bound{};
#ifdef _WIN32
    int len = sizeof(bound);
#else
    socklen_t len = sizeof(bound);
#endif
    getsockname(listen_, reinterpret_cast<sockaddr*>(&bound), &len);
    port_ = ntohs(bound.sin_port);
    thread_ = std::thread([this] { serve(); });
  }

  ~HttpServer() {
    // On POSIX, close() alone does not wake a thread blocked in accept();
    // shutdown() makes accept() fail so the serve loop can exit.
#ifndef _WIN32
    if (listen_ != GD_INVALID_SOCKET) ::shutdown(listen_, SHUT_RDWR);
#endif
    if (listen_ != GD_INVALID_SOCKET) close_socket(listen_);
    if (thread_.joinable()) thread_.join();
#ifdef _WIN32
    WSACleanup();
#endif
  }

  HttpServer(const HttpServer&) = delete;
  HttpServer& operator=(const HttpServer&) = delete;

  [[nodiscard]] std::string url() const {
    return "http://127.0.0.1:" + std::to_string(port_);
  }

  void set_redirect(std::string path, std::string location) {
    std::lock_guard<std::mutex> lock(mtx_);
    redirects_[std::move(path)] = std::move(location);
  }
  void set_status(std::string path, int status) {
    std::lock_guard<std::mutex> lock(mtx_);
    statuses_[std::move(path)] = status;
  }
  void set_body(std::string path, std::string body) {
    std::lock_guard<std::mutex> lock(mtx_);
    bodies_[std::move(path)] = std::move(body);
  }
  // The first GET of the path returns only the first `bytes` bytes of the
  // body (with the full Content-Length), simulating an interrupted download.
  void set_truncate_once(std::string path, uint64_t bytes) {
    std::lock_guard<std::mutex> lock(mtx_);
    truncates_[std::move(path)] = Truncate{bytes, false};
  }

 private:
  struct Truncate {
    uint64_t bytes = 0;
    bool done = false;
  };

  static void close_socket(gd_socket_t s) {
#ifdef _WIN32
    closesocket(s);
#else
    ::close(s);
#endif
  }

  void serve() {
    while (true) {
      gd_socket_t conn = accept(listen_, nullptr, nullptr);
      if (conn == GD_INVALID_SOCKET) break;
      handle(conn);
      close_socket(conn);
    }
  }

  static void set_recv_timeout(gd_socket_t conn) {
#ifdef _WIN32
    DWORD ms = 10000;
    setsockopt(conn, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&ms), sizeof(ms));
#else
    timeval tv{10, 0};
    setsockopt(conn, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
  }

  static bool send_all(gd_socket_t conn, std::string_view data) {
    size_t sent = 0;
    while (sent < data.size()) {
      auto n = send(conn, data.data() + sent, data.size() - sent, 0);
      if (n <= 0) return false;
      sent += static_cast<size_t>(n);
    }
    return true;
  }

  void respond(gd_socket_t conn, int status, const std::string& reason,
               std::string_view body, const std::string& extra_headers = {},
               size_t send_bytes = std::string::npos) {
    std::string header = "HTTP/1.1 " + std::to_string(status) + " " + reason +
                         "\r\nContent-Length: " + std::to_string(body.size()) +
                         "\r\nConnection: close\r\n" + extra_headers + "\r\n";
    if (!send_all(conn, header)) return;
    size_t n = send_bytes == std::string::npos ? body.size() : send_bytes;
    send_all(conn, body.substr(0, n));
  }

  void handle(gd_socket_t conn) {
    set_recv_timeout(conn);
    std::string request;
    char buf[4096];
    while (request.find("\r\n\r\n") == std::string::npos && request.size() < 16384) {
      auto n = recv(conn, buf, sizeof(buf), 0);
      if (n <= 0) return;
      request.append(buf, static_cast<size_t>(n));
    }
    std::istringstream line(request.substr(0, request.find("\r\n")));
    std::string method, target, version;
    line >> method >> target >> version;
    if (method != "GET" || target.empty()) {
      respond(conn, 400, "Bad Request", "");
      return;
    }
    auto query = target.find('?');
    if (query != std::string::npos) target = target.substr(0, query);

    std::string redirect, body_override;
    int status_override = 0;
    Truncate truncate{0, false};
    {
      std::lock_guard<std::mutex> lock(mtx_);
      if (auto it = redirects_.find(target); it != redirects_.end()) redirect = it->second;
      if (auto it = statuses_.find(target); it != statuses_.end()) status_override = it->second;
      if (auto it = bodies_.find(target); it != bodies_.end()) body_override = it->second;
      if (auto it = truncates_.find(target); it != truncates_.end()) {
        truncate = it->second;
        it->second.done = true;
      }
    }

    if (status_override != 0) {
      respond(conn, status_override, "Override", "");
      return;
    }
    if (!redirect.empty()) {
      respond(conn, 302, "Found", "", "Location: " + redirect + "\r\n");
      return;
    }
    if (!body_override.empty()) {
      respond(conn, 200, "OK", body_override);
      return;
    }
    fs::path full = docroot_ / fs::path(target).relative_path();
    if (!fs::is_regular_file(full)) {
      respond(conn, 404, "Not Found", "");
      return;
    }
    std::string body = [&] {
      std::ifstream in(full, std::ios::binary);
      std::ostringstream ss;
      ss << in.rdbuf();
      return ss.str();
    }();
    if (truncate.bytes != 0 && !truncate.done) {
      respond(conn, 200, "OK", body, {}, static_cast<size_t>(truncate.bytes));
    } else {
      respond(conn, 200, "OK", body);
    }
  }

  fs::path docroot_;
  std::thread thread_;
  std::mutex mtx_;
  std::map<std::string, std::string> redirects_;
  std::map<std::string, std::string> bodies_;
  std::map<std::string, int> statuses_;
  std::map<std::string, Truncate> truncates_;
  gd_socket_t listen_ = GD_INVALID_SOCKET;
  uint16_t port_ = 0;
};

// ---------------------------------------------------------------------------
// Test environment and assertions

struct TestEnv {
  TempDir tmp;
  fs::path docroot;
  fs::path cache;
  fs::path lock;
  Fixture fixture;
  std::unique_ptr<HttpServer> server;

  TestEnv(const std::vector<DataItem>& items,
          const std::map<std::string, std::vector<std::string>>& suites,
          const std::string& version = "1.2.0")
      : docroot(tmp.path() / "remote"), cache(tmp.path() / "cache"),
        lock(tmp.path() / "corpus.lock") {
    fixture = build_fixture(docroot, version, items, suites);
    server = std::make_unique<HttpServer>(docroot);
    write_lock();
  }

  void write_lock() const { fixture.write_lock(lock, server->url()); }

  [[nodiscard]] fs::path prepare(const std::string& suite, bool offline = false) const {
    return geodepot::prepare({lock, cache, suite, offline});
  }
};

// Runs fn, which must throw a geodepot::Error, and returns its code.
template <typename Fn>
geodepot::ErrorCode expect_error(Fn&& fn) {
  try {
    fn();
  } catch (const geodepot::Error& e) {
    return e.code();
  }
  throw std::runtime_error("expected a geodepot::Error");
}

inline Payload file_payload(std::string content) {
  Payload p;
  p.content = std::move(content);
  return p;
}

inline Payload dir_payload(std::map<std::string, std::string> files) {
  Payload p;
  p.is_dir = true;
  p.files = std::move(files);
  return p;
}

}  // namespace gdtest
