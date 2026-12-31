// Copyright (c) 2026 QuanuX
// SPDX-License-Identifier: AGPL-3.0-only
#include "s3_http.hpp"
#include <curl/curl.h>
#include <libxml/parser.h>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <fcntl.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

#ifdef HIVEDB_S3_FAULT_TEST
namespace hivedb::testing {
void s3_step(std::string_view);
#ifdef HIVEDB_S3_REMOTE_TEST
extern thread_local bool s3_deny;
#endif
} // namespace hivedb::testing
#endif

namespace hivedb::lake::s3::detail {
namespace {
using Path = std::filesystem::path;
using U = std::uint64_t;
using Text = std::string_view;
constexpr U mib = 1ULL << 20, max_part = 5120 * mib;
constexpr std::size_t xml_limit = 64 * 1024;

void require(bool value, Errc code, const char *message) {
  if (!value)
    throw Error(code, message);
}
bool digit(char c) { return c >= '0' && c <= '9'; }
bool lower(char c) { return c >= 'a' && c <= 'z'; }
bool unreserved(char c) {
  return lower(c) || digit(c) || (c >= 'A' && c <= 'Z') || c == '.' || c == '-' || c == '_' ||
         c == '~';
}
bool printable(Text s, std::size_t limit) {
  return !s.empty() && s.size() <= limit &&
         std::ranges::all_of(s, [](unsigned char c) { return c >= 33 && c <= 126; });
}
bool dns_name(Text name) {
  if (name.empty() || name.size() > 253 || name.back() == '.')
    return false;
  while (!name.empty()) {
    const auto dot = name.find('.');
    const auto label = name.substr(0, dot);
    if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-' ||
        !std::ranges::all_of(label, [](char c) { return lower(c) || digit(c) || c == '-'; }))
      return false;
    if (dot == Text::npos)
      break;
    name.remove_prefix(dot + 1);
  }
  return true;
}

void validate(const Config &c) {
  const Text endpoint(c.endpoint);
#if defined(HIVEDB_S3_LOOPBACK_TEST_ONLY) || defined(HIVEDB_S3_FAULT_TEST)
  // Only the disposable service harness can issue a plaintext request.
  // It cannot be pointed at DNS, a cloud endpoint or a session credential.
  require(endpoint.starts_with("http://127.0.0.1:") && c.session_token.empty(),
          Errc::invalid_input, "expected a numeric S3 loopback test port without a session token");
  const auto host = endpoint.substr(7);
#else
  require(endpoint.starts_with("https://"), Errc::invalid_input, "S3 requires HTTPS");
  const auto host = endpoint.substr(8);
#endif
  const auto colon = host.find(':');
  require(dns_name(host.substr(0, colon)), Errc::invalid_input, "invalid S3 endpoint");
  if (colon != Text::npos) {
    const auto port = host.substr(colon + 1);
    unsigned value{};
    const auto end = port.data() + port.size();
    const auto parsed = std::from_chars(port.data(), end, value);
    require(parsed.ec == std::errc{} && parsed.ptr == end && value && value <= 65535 &&
                port.front() != '0',
            Errc::invalid_input, "invalid S3 endpoint port");
  }
  require(c.bucket.size() >= 3 && c.bucket.size() <= 63 && dns_name(c.bucket) &&
              !(c.bucket.find('.') != std::string::npos &&
                std::ranges::all_of(c.bucket, [](char ch) { return digit(ch) || ch == '.'; })),
          Errc::invalid_input, "invalid S3 bucket");
  require(!c.region.empty() && c.region.size() <= 32 &&
              std::ranges::all_of(c.region,
                                  [](char ch) { return lower(ch) || digit(ch) || ch == '-'; }),
          Errc::invalid_input, "invalid S3 signing region");
  require(!c.access_key.empty() && c.access_key.size() <= 128 &&
              std::ranges::all_of(c.access_key, unreserved) && printable(c.secret_key, 1024) &&
              (c.session_token.empty() || printable(c.session_token, 16384)),
          Errc::invalid_input, "invalid S3 credential configuration");
  require(c.max_parallel_gets >= 1 && c.max_parallel_gets <= 16, Errc::invalid_input,
          "expected 1 to 16 concurrent S3 downloads");
  require(c.part_bytes >= 5 * mib && c.part_bytes <= max_part, Errc::invalid_input,
          "S3 part size outside 5 MiB to 5 GiB");
}

std::string object_url(const Config &c, Text key) {
  require(!key.empty() && key.size() <= 1024 && key.back() != '/', Errc::invalid_input,
          "invalid S3 key");
  for (auto rest = key; !rest.empty();) {
    const auto slash = rest.find('/');
    const auto part = rest.substr(0, slash);
    require(!part.empty() && part != ".." && part != "." && std::ranges::all_of(part, unreserved),
            Errc::invalid_input, "invalid S3 path component");
    if (slash == Text::npos)
      break;
    rest.remove_prefix(slash + 1);
  }
  return c.endpoint + "/" + c.bucket + "/" + std::string(key);
}

struct File {
  int fd;
  explicit File(const Path &p, int flags) {
    require(p.has_filename() && p.native().find('\0') == std::string::npos, Errc::invalid_input,
            "invalid S3 transfer path");
    fd = ::open(p.c_str(), flags | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    require(fd >= 0, Errc::io, "cannot open S3 transfer file");
  }
  File(const File &) = delete;
  ~File() {
    if (fd >= 0)
      ::close(fd);
  }
  U size() const {
    struct stat s{};
    require(!::fstat(fd, &s) && S_ISREG(s.st_mode) && s.st_nlink == 1 && s.st_size >= 0, Errc::io,
            "invalid S3 transfer file");
    return static_cast<U>(s.st_size);
  }
};

struct Upload {
  int fd;
  U offset, remaining;
  static std::size_t read(char *out, std::size_t size, std::size_t count, void *userdata) noexcept {
    auto &body = *static_cast<Upload *>(userdata);
    const auto want = std::min<U>(size * count, body.remaining);
    if (!want)
      return 0;
    ssize_t n;
    do {
      n = ::pread(body.fd, out, want, static_cast<off_t>(body.offset));
    } while (n < 0 && errno == EINTR);
    if (n <= 0)
      return CURL_READFUNC_ABORT;
    body.offset += n;
    body.remaining -= n;
    return static_cast<std::size_t>(n);
  }
};

// Sign the exact byte range that will be streamed, using a duplicate cursor.
std::string sha256(const Upload *source, Text xml) {
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> h(EVP_MD_CTX_new(), EVP_MD_CTX_free);
  require(h && EVP_DigestInit_ex(h.get(), EVP_sha256(), nullptr), Errc::io, "SHA-256 init failed");
  if (source) {
    auto body = *source;
    std::array<char, 65536> buf;
    while (body.remaining) {
      auto n = Upload::read(buf.data(), 1, buf.size(), &body);
      require(n && n <= buf.size() && EVP_DigestUpdate(h.get(), buf.data(), n), Errc::io,
              "cannot hash S3 upload range");
    }
  } else if (!xml.empty()) {
    require(EVP_DigestUpdate(h.get(), xml.data(), xml.size()), Errc::io, "cannot hash S3 body");
  }
  Digest result;
  unsigned n{};
  require(EVP_DigestFinal_ex(h.get(), result.data(), &n) && n == result.size(), Errc::io,
          "SHA-256 finalization failed");
  return hex(result);
}

struct Reply {
  long status{};
  std::string xml, etag;
  int output = -1;
  bool http_error{};
  U remaining{};

  static std::size_t write(char *p, std::size_t size, std::size_t count, void *user) noexcept {
    auto &r = *static_cast<Reply *>(user);
    const auto bytes = size * count;
    if (r.output == -1 || r.http_error) {
      if (bytes > xml_limit - r.xml.size())
        return 0;
      try {
        r.xml.append(p, bytes);
      } catch (...) {
        return 0;
      }
    } else {
      if (bytes > r.remaining)
        return 0;
      for (std::size_t pos = 0; pos < bytes;) {
        auto n = ::write(r.output, p + pos, bytes - pos);
        if (n < 0 && errno == EINTR)
          continue;
        if (n <= 0)
          return 0;
        pos += static_cast<std::size_t>(n);
      }
      r.remaining -= bytes;
    }
    return bytes;
  }
  static std::size_t header(char *p, std::size_t size, std::size_t count, void *user) noexcept {
    const auto bytes = size * count;
    Text line(p, bytes);
    if (line.starts_with("HTTP/")) {
      auto &r = *static_cast<Reply *>(user);
      const auto space = line.find(' ');
      r.http_error = space == Text::npos || line.substr(space + 1, 3) != "200";
      r.etag.clear();
    }
    if (line.size() >= 5 && curl_strnequal(p, "ETag:", 5)) {
      auto &etag = static_cast<Reply *>(user)->etag;
      line.remove_prefix(5);
      while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
        line.remove_prefix(1);
      while (!line.empty() && Text(" \t\r\n").find(line.back()) != Text::npos)
        line.remove_suffix(1);
      if (!etag.empty() || !printable(line, 256))
        return 0;
      try {
        etag = line;
      } catch (...) {
        return 0;
      }
    }
    return bytes;
  }
};

struct Headers {
  curl_slist *head{};
  void add(const std::string &line) {
    auto *next = curl_slist_append(head, line.c_str());
    require(next, Errc::io, "cannot allocate S3 request headers");
    head = next;
  }
  ~Headers() { curl_slist_free_all(head); }
};

Reply request(const Config &c, const std::string &url, Text method, Upload *body = nullptr,
              Text xml = {}, bool exclusive = false, int output = -1, U limit = 0) {
  Headers headers;
  std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> easy(curl_easy_init(), curl_easy_cleanup);
  require(bool(easy), Errc::io, "cannot initialize S3 request");
  auto set = [&](CURLoption key, auto value) {
    require(curl_easy_setopt(easy.get(), key, value) == CURLE_OK, Errc::io,
            "cannot configure S3 request");
  };
  Reply reply;
  reply.output = output;
  reply.remaining = limit;
  headers.add("Host: " + c.endpoint.substr(c.endpoint.find("://") + 3));
  headers.add("Expect:");
  headers.add("x-amz-content-sha256: " + sha256(body, xml));
  if (!c.session_token.empty())
    headers.add("x-amz-security-token: " + c.session_token);
  if (exclusive)
    headers.add("If-None-Match: *");
  const auto signing = "aws:amz:" + c.region + ":s3";
  set(CURLOPT_URL, url.c_str());
  set(CURLOPT_PROXY, "");
  set(CURLOPT_FOLLOWLOCATION, 0L);
  set(CURLOPT_REDIR_PROTOCOLS_STR, "https");
#if defined(HIVEDB_S3_LOOPBACK_TEST_ONLY) || defined(HIVEDB_S3_FAULT_TEST)
  set(CURLOPT_PROTOCOLS_STR, "http");
#else
  set(CURLOPT_PROTOCOLS_STR, "https");
#endif
  set(CURLOPT_SSL_VERIFYPEER, 1L);
  set(CURLOPT_SSL_VERIFYHOST, 2L);
  set(CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2));
  set(CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1));
  set(CURLOPT_NOSIGNAL, 1L);
  set(CURLOPT_CONNECTTIMEOUT, 15L);
  set(CURLOPT_TIMEOUT, 600L);
  set(CURLOPT_USERNAME, c.access_key.c_str());
  set(CURLOPT_PASSWORD, c.secret_key.c_str());
#ifdef HIVEDB_S3_REMOTE_TEST
  // Force the disposable service to reject a read after the Store is warm.
  if (testing::s3_deny && method == "GET")
    set(CURLOPT_PASSWORD, "invalid-test-secret");
#endif
  set(CURLOPT_AWS_SIGV4, signing.c_str());
  set(CURLOPT_HEADERFUNCTION, &Reply::header);
  set(CURLOPT_HEADERDATA, &reply);
  set(CURLOPT_WRITEFUNCTION, &Reply::write);
  set(CURLOPT_WRITEDATA, &reply);
  if (method == "PUT") {
    headers.add("Content-Type: application/octet-stream");
    set(CURLOPT_UPLOAD, 1L);
    set(CURLOPT_READFUNCTION, &Upload::read);
    set(CURLOPT_READDATA, body);
    set(CURLOPT_INFILESIZE_LARGE, static_cast<curl_off_t>(body->remaining));
  } else if (method == "POST") {
    headers.add("Content-Type: application/xml");
    set(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(xml.size()));
    set(CURLOPT_POSTFIELDS, xml.empty() ? "" : xml.data());
  } else if (method == "DELETE") {
    set(CURLOPT_CUSTOMREQUEST, "DELETE");
  }
  set(CURLOPT_HTTPHEADER, headers.head);
  const auto result = curl_easy_perform(easy.get());
  const auto failure = method == "GET" ? Errc::io : Errc::outcome_unknown;
  require(result == CURLE_OK &&
              curl_easy_getinfo(easy.get(), CURLINFO_RESPONSE_CODE, &reply.status) == CURLE_OK,
          failure, "S3 transfer failed or exceeded its bound");
  if (reply.status != 200 && !(method == "GET" && reply.status == 404) &&
      !(exclusive && reply.status == 412) && !(method == "DELETE" && reply.status == 204))
    throw Error(failure, "S3 request returned HTTP " + std::to_string(reply.status));
  if (body && reply.status == 200)
    require(!body->remaining, Errc::outcome_unknown, "incomplete S3 upload");
  return reply;
}

// Parse only bounded UTF-8 S3 control documents. Reject DTDs and entity
// declarations before parsing. Never return service text in diagnostics.
std::string field(const Reply &reply, const char *expected, const char *name) {
  constexpr auto failure = Errc::outcome_unknown;
  // Multipart completion can send whitespace while the final result is pending.
  Text xml(reply.xml);
  const auto start = xml.find_first_not_of(" \t\r\n");
  require(start != Text::npos, failure, "missing S3 control document");
  xml.remove_prefix(start);
  require(!xml.empty() && xml.size() <= xml_limit && xml.find("<!") == Text::npos &&
              xml.find('\0') == Text::npos,
          failure, "unexpected S3 control document");
  constexpr auto flags = XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING;
  std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> doc(
      xmlReadMemory(xml.data(), static_cast<int>(xml.size()), nullptr, "UTF-8", flags), xmlFreeDoc);
  auto *root = doc ? xmlDocGetRootElement(doc.get()) : nullptr;
  // CompleteMultipartUpload may return <Error> inside a 200 response.
  require(root && xmlStrEqual(root->name, BAD_CAST expected) && !doc->intSubset && !doc->extSubset,
          failure, "unexpected S3 response or embedded error");
  std::string value;
  for (auto *child = root->children; child; child = child->next) {
    if (child->type != XML_ELEMENT_NODE)
      continue;
    require(!xmlStrEqual(child->name, BAD_CAST "Error"), failure, "S3 embedded error");
    if (!xmlStrEqual(child->name, BAD_CAST name))
      continue;
    auto *text = child->children;
    require(value.empty() && text && text->type == XML_TEXT_NODE && !text->next && text->content,
            failure, "ambiguous S3 response field");
    value = reinterpret_cast<const char *>(text->content);
    require(printable(value, 2048), failure, "invalid S3 response field");
  }
  require(!value.empty(), failure, "missing S3 response field");
  return value;
}

std::string query_escape(Text value) {
  constexpr char digits[] = "0123456789ABCDEF";
  std::string encoded;
  for (unsigned char c : value) {
    if (unreserved(static_cast<char>(c))) {
      encoded += static_cast<char>(c);
    } else {
      encoded += '%';
      encoded += digits[c >> 4];
      encoded += digits[c & 15];
    }
  }
  return encoded;
}

bool multipart(const Config &c, const std::string &url, int fd, U total) {
  require((total - 1) / c.part_bytes < 10000, Errc::capacity, "S3 multipart limit exceeded");
  const auto opened = request(c, url + "?uploads=", "POST");
  const auto upload =
      "uploadId=" + query_escape(field(opened, "InitiateMultipartUploadResult", "UploadId"));
  const auto control = url + "?" + upload;
  try {
    std::string xml = "<CompleteMultipartUpload xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\">";
    U part = 0;
    for (U at = 0; at < total; at += c.part_bytes) {
      const auto number = std::to_string(++part);
      Upload body{fd, at, std::min(c.part_bytes, total - at)};
      const auto reply = request(c, url + "?partNumber=" + number + "&" + upload, "PUT", &body);
      // ETag is XML character data, never markup.
      require(reply.xml.find_first_not_of(" \t\r\n") == std::string::npos && !reply.etag.empty() &&
                  reply.etag.find_first_of("<>&") == std::string::npos,
              Errc::io, "missing or invalid S3 part ETag");
#ifdef HIVEDB_S3_FAULT_TEST
      if (part == 1)
        testing::s3_step("part");
#endif
      xml += "<Part><PartNumber>" + number + "</PartNumber><ETag>" + reply.etag + "</ETag></Part>";
    }
    xml += "</CompleteMultipartUpload>";
    const auto result = request(c, control, "POST", nullptr, xml, true);
    if (result.status == 200) {
      (void)field(result, "CompleteMultipartUploadResult", "ETag");
      return true;
    }
  } catch (...) {
    try {
      (void)request(c, control, "DELETE");
    } catch (...) {
      throw Error(Errc::outcome_unknown, "S3 multipart failed and abort was not confirmed");
    }
    throw;
  }
  // Conditional completion lost a race. Abort only our pending upload.
  (void)request(c, control, "DELETE");
  return false;
}
} // namespace

Http::Http(const Config &config) : config_(config) {
  validate(config_);
  static const auto initialized = curl_global_init(CURL_GLOBAL_DEFAULT);
  require(initialized == CURLE_OK && curl_version_info(CURLVERSION_NOW)->version_num >= 0x080500,
          Errc::unsupported_feature, "S3 signing requires libcurl 8.5 or later");
}

bool Http::fetch(Text key, const Path &new_file, U max_bytes) const {
  const auto url = object_url(config_, key);
  require(max_bytes != 0, Errc::invalid_input, "zero S3 download bound");
  File out(new_file, O_WRONLY | O_CREAT | O_EXCL);
  // Only remove the file we exclusively created. Never remove a replacement.
  struct Cleanup {
    const File &out;
    const Path &path;
    struct stat held{};
    bool keep = false;
    bool named() const {
      struct stat entry{};
      return !::lstat(path.c_str(), &entry) && held.st_dev == entry.st_dev &&
             held.st_ino == entry.st_ino;
    }
    ~Cleanup() {
      if (!keep && (out.fd < 0 || !::fstat(out.fd, &held)) && named())
        (void)::unlink(path.c_str());
    }
  } cleanup{out, new_file};
  const auto reply = request(config_, url, "GET", nullptr, {}, false, out.fd, max_bytes);
  if (reply.status == 404)
    return false;
  require(out.size() == max_bytes - reply.remaining && !::fstat(out.fd, &cleanup.held), Errc::io,
          "S3 download length changed");
  // The caller owns publication and syncs the staged tree when restoring.
  require(!::close(std::exchange(out.fd, -1)) && cleanup.named(), Errc::io,
          "S3 download close or identity check failed");
  cleanup.keep = true;
  return true;
}

void Http::get(Text key, const Path &new_file, U max_bytes) const {
  require(fetch(key, new_file, max_bytes), Errc::io, "missing S3 object");
}

bool Http::put(Text key, const Path &path, bool allow_multipart) {
  const auto url = object_url(config_, key);
  File file(path, O_RDONLY);
  const auto size = file.size();
  if (allow_multipart && size > config_.part_bytes)
    return multipart(config_, url, file.fd, size);
  require(size <= max_part, Errc::capacity, "single S3 upload too large");
  Upload body{file.fd, 0, size};
  const auto reply = request(config_, url, "PUT", &body, {}, true);
  if (reply.status == 412)
    return false;
  require(reply.xml.find_first_not_of(" \t\r\n") == std::string::npos, Errc::outcome_unknown,
          "unexpected S3 PUT response");
  return true;
}
} // namespace hivedb::lake::s3::detail
