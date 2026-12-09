// Logos package downloader — multi-repository client.
//
// This file implements:
//   • `lgpd::RepositoryRegistry` — manages the hardcoded default repo plus
//     a user-managed list persisted as JSON. Fetches `logos-repo.json`
//     from each entry at refresh time to resolve canonical metadata.
//   • `lgpd::PackageDownloaderLib` — merges every enabled repo's
//     `index.json` into one catalog, downloads `.lgx` files by their URL,
//     and performs semver-aware cross-repo dependency resolution.
//
// The `logos-repo.json` and `index.json` shapes consumed here are
// specified in logos-modules-release-tool's docs/catalog-format.md:
// https://github.com/logos-co/logos-modules-release-tool/blob/main/docs/catalog-format.md
// The client-side repository config (`{ defaultDisabled, defaultRemoved,
// followIncludes, downloadSource, logosNames, repositories: [{ url, enabled }] }`)
// is described in RepositoryRegistry::Impl below.

#include "package_downloader_lib.h"
#include "progress_throttle.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#ifdef _WIN32
#include <process.h>
#else
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <lgx.h>   // lgx_load / lgx_get_manifest_json / lgx_verify_signature
#include <logos/semver.hpp>   // the shared semver implementation (also from logos-package)

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace lgpd {

const char* kDefaultRepositoryUrl =
    "https://raw.githubusercontent.com/logos-co/logos-modules-release/refs/heads/main/logos-repo.json";

std::string downloadSourceName(DownloadSource source) {
    switch (source) {
        case DownloadSource::Logos: return "logos";
        case DownloadSource::Http:  return "http";
        case DownloadSource::Any:   break;
    }
    return "any";
}

std::optional<DownloadSource> parseDownloadSource(const std::string& name) {
    if (name == "any")   return DownloadSource::Any;
    if (name == "logos") return DownloadSource::Logos;
    if (name == "http")  return DownloadSource::Http;
    return std::nullopt;
}

namespace {

// ─── Small string utilities ──────────────────────────────────────────────────

std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return s;
}

// nlohmann::json::value(key, default) returns `default` only when the key is
// absent; if the key is present with a `null` value, value() returns the null
// itself and any chained .value() call on it throws json::type_error 306
// ("cannot use value() with null"). The catalog has `manifest: null` rows in
// practice (an `index.json` produced by an early action run), so chains like
//   v.value("manifest", json::object()).value("version", "")
// will crash on those rows.
//
// objOrEmpty returns a reference to either the child JSON object or a static
// empty object — never a null. Use it at the top of any chain that descends
// into an optional nested object.
const json& objOrEmpty(const json& parent, const char* key) {
    static const json kEmpty = json::object();
    if (!parent.is_object()) return kEmpty;
    auto it = parent.find(key);
    if (it == parent.end() || !it->is_object()) return kEmpty;
    return *it;
}

// Whether release `v` can be `packageName`'s. A release installs under its
// manifest's name, and its root hash covers the content, not the manifest, so
// an entry listed under one package whose manifest names another could share
// a version and root hash with the real release. One with no manifest name
// passes: the downloaded file is still held to the name (verifyDownloadAgainstIndex).
bool releaseNamesPackage(const json& v, const std::string& packageName) {
    const json& manifest = objOrEmpty(v, "manifest");
    return !manifest.contains("name") || manifest.at("name") == json(packageName);
}

// ASCII only: the process locale mustn't change how a URL compares.
std::string asciiLower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

// Whether `s` is UTF-8, which saving it as JSON needs.
bool isUtf8(const std::string& s) {
    try {
        (void)json(s).dump();
        return true;
    } catch (const json::exception&) {
        return false;
    }
}

// `url` as sameRepositoryUrl() compares it: the scheme and host lowercased,
// https's :443 or an empty port dropped, and the fragment (never sent)
// dropped. The user part, path and query stay as they are: a server may serve
// `/a` and `/a/` differently.
std::string repositoryUrlKey(const std::string& url) {
    const auto first = url.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    std::string s = url.substr(first, url.find_last_not_of(" \t\r\n") - first + 1);
    s = s.substr(0, s.find('#'));
    const auto schemeEnd = s.find("://");
    if (schemeEnd == std::string::npos) return s;
    const auto authorityStart = schemeEnd + 3;
    const auto pathStart = std::min(s.find_first_of("/?", authorityStart), s.size());
    const std::string scheme = asciiLower(s.substr(0, schemeEnd));
    const std::string authority = s.substr(authorityStart, pathStart - authorityStart);
    const auto at = authority.rfind('@');
    const std::string user = at == std::string::npos ? std::string() : authority.substr(0, at + 1);
    std::string host = asciiLower(at == std::string::npos ? authority : authority.substr(at + 1));
    if (scheme == "https" && host.size() > 4 && host.compare(host.size() - 4, 4, ":443") == 0)
        host.resize(host.size() - 4);
    else if (!host.empty() && host.back() == ':')
        host.pop_back();
    return scheme + "://" + user + host + s.substr(pathStart);
}

bool isLogosCatalogUrl(const std::string& url) {
    return sameRepositoryUrl(url, kDefaultRepositoryUrl);
}

// The names Logos's index `body` lists: each package with a release that is
// its own (releaseNamesPackage()), and the backend (`<name>_backend`) of each
// app (a release's manifest says ui_qml).
std::vector<std::string> logosNamesInIndex(const std::string& body) {
    std::vector<std::string> names;
    json idx;
    try {
        idx = json::parse(body);
    } catch (...) {
        return names;
    }
    if (!idx.is_object() || !idx.contains("packages") || !idx["packages"].is_array()) return names;
    for (const auto& pkg : idx["packages"]) {
        if (!pkg.is_object() || !pkg.contains("name") || !pkg["name"].is_string()) continue;
        const std::string name = pkg["name"].get<std::string>();
        const auto versions = pkg.find("versions");
        if (name.empty() || versions == pkg.end() || !versions->is_array()) continue;
        bool listed = false, app = false;
        for (const auto& v : *versions) {
            if (!v.is_object() || !releaseNamesPackage(v, name)) continue;
            listed = true;
            const json& manifest = objOrEmpty(v, "manifest");
            const auto type = manifest.find("type");
            app = app || (type != manifest.end() && *type == json("ui_qml"));
        }
        if (!listed) continue;
        names.push_back(name);
        if (app) names.push_back(name + "_backend");
    }
    return names;
}

// ─── Download source ─────────────────────────────────────────────────────────

// The transports a version is published on, read from `url` and `urls`.
struct VersionSources {
    bool logos = false;
    bool http = false;
};

VersionSources sourcesOf(const json& v) {
    VersionSources s;
    const auto classify = [&s](const json& u) {
        if (!u.is_string()) return;
        const std::string url = u.get<std::string>();
        if (url.rfind("logos:", 0) == 0) {
            s.logos = true;
        } else if (url.rfind("https://", 0) == 0 || url.rfind("http://", 0) == 0) {
            s.http = true;
        }
    };
    if (!v.is_object()) return s;
    if (v.contains("url")) classify(v["url"]);
    if (v.contains("urls") && v["urls"].is_array()) {
        for (const auto& u : v["urls"]) classify(u);
    }
    return s;
}

// Why `source` cannot download a version published on `s`; empty when it can.
std::string sourceUnavailableReason(DownloadSource source, const VersionSources& s) {
    if (source == DownloadSource::Logos && !s.logos)
        return "Not on Logos Storage (download source: Logos only)";
    if (source == DownloadSource::Http && !s.http)
        return "Not available over HTTP (download source: HTTP only)";
    return {};
}

// True when the storage node is on the same network as one of the
// version's `urls`. `url` is skipped: a download never fetches it over storage.
bool storageCanFetch(const json& v, const std::string& network) {
    if (network.empty()) {
        return false;
    }

    const std::string prefix = "logos:" + network + ":";

    for (const auto& u : v.value("urls", json::array())) {
        if (!u.is_string()) {
            continue;
        }

        const std::string url = u.get<std::string>();

        if (url.rfind(prefix, 0) == 0) {
            return true;
        }
    }

    return false;
}

// Adds `sources` (published on), `allowedSources` (those `source` lets a
// download use), `usableSources` (those allowed; "logos" only on the storage
// node's network) and `sourceAvailable`; when false, also `requiredSource`
// and a readable `sourceUnavailableReason`.
void annotateSources(json& v, DownloadSource source, const std::string& storageNetwork) {
    const VersionSources s = sourcesOf(v);
    json published = json::array();
    json allowed = json::array();
    json usable = json::array();
    if (s.logos) {
        published.push_back("logos");

        if (source != DownloadSource::Http) {
            allowed.push_back("logos");
            if (storageCanFetch(v, storageNetwork)) {
                usable.push_back("logos");
            }
        }
    }
    if (s.http) {
        published.push_back("http");
        if (source != DownloadSource::Logos) {
            allowed.push_back("http");
            usable.push_back("http");
        }
    }
    v["sources"] = std::move(published);
    v["allowedSources"] = std::move(allowed);
    v["usableSources"] = std::move(usable);

    const std::string reason = sourceUnavailableReason(source, s);
    v["sourceAvailable"] = reason.empty();
    if (!reason.empty()) {
        v["requiredSource"] = downloadSourceName(source);
        v["sourceUnavailableReason"] = reason;
    }
}

// ─── Repository source ───────────────────────────────────────────────────────
//
// Where a repository came from, parsed out of its logos-repo.json URL — the
// one field the user supplied and no remote controls. Reported as plain
// facts (`sourceOwner` / `sourceRepo` / `sourceHost`), NOT as a display
// string: how and when to show them is a UI decision, and formatting them
// here would freeze the wording in a library with no translation and put a
// QML-level tweak behind a module rebuild.
//
// A repo's `displayName` is whatever its manifest says, so two repos can
// claim the same one — a fork of the official repo in the wild does. These
// fields are what a UI disambiguates with.

struct UrlParts {
    std::string host;
    std::vector<std::string> segments;
};

UrlParts splitUrl(const std::string& url) {
    UrlParts out;
    std::string rest = url;
    const auto scheme = rest.find("://");
    if (scheme != std::string::npos) rest = rest.substr(scheme + 3);
    const auto slash = rest.find('/');
    if (slash == std::string::npos) { out.host = rest; return out; }
    out.host = rest.substr(0, slash);
    std::string path = rest.substr(slash + 1);
    const auto q = path.find_first_of("?#");
    if (q != std::string::npos) path = path.substr(0, q);
    for (size_t pos = 0; pos <= path.size(); ) {
        const auto next = path.find('/', pos);
        const auto len = (next == std::string::npos) ? std::string::npos : next - pos;
        std::string seg = path.substr(pos, len);
        if (!seg.empty()) out.segments.push_back(std::move(seg));
        if (next == std::string::npos) break;
        pos = next + 1;
    }
    return out;
}

struct RepoSource {
    std::string owner;
    std::string repo;
    std::string host;
};

RepoSource repoSource(const std::string& url) {
    const UrlParts p = splitUrl(url);
    RepoSource s;
    s.host = p.host.empty() ? url : p.host;
    if (p.host == "raw.githubusercontent.com" || p.host == "github.com") {
        if (p.segments.size() >= 1) s.owner = p.segments[0];
        if (p.segments.size() >= 2) s.repo  = p.segments[1];
    }
    return s;
}

// ─── Semver ───────────────────────────────────────────────────────────────────
//
// Parsing, precedence and range matching all come from the shared
// implementation in logos-package (include/logos/semver.hpp) — the same code
// lgx, lgpm and the package-manager UI now use.
//
// What used to live here was a hand-rolled parser that compared the entire
// pre-release tag as one ASCII string, so `1.0.0-rc.11` sorted BELOW
// `1.0.0-rc.2`; and its ranges had no pre-release rule at all, so `^1.0.0`
// matched `2.0.0-alpha` — an unreleased alpha of the next major satisfying a
// caret range on 1.x.

bool semverRangeMatches(const std::string& range, const std::string& version) {
    return logos::semver::satisfies(version, range);
}

// ─── libcurl fetcher ──────────────────────────────────────────────────────────

class CurlGlobalInit {
public:
    CurlGlobalInit()  { curl_global_init(CURL_GLOBAL_DEFAULT); }
    ~CurlGlobalInit() { curl_global_cleanup(); }
};

CurlGlobalInit& curlInit() {
    static CurlGlobalInit g;
    return g;
}

size_t curlWriteMem(void* contents, size_t size, size_t nmemb, void* userp) {
    auto* out = static_cast<std::string*>(userp);
    out->append(static_cast<char*>(contents), size * nmemb);
    return size * nmemb;
}

size_t curlWriteFile(void* contents, size_t size, size_t nmemb, void* userp) {
    auto* file = static_cast<std::ofstream*>(userp);
    file->write(static_cast<const char*>(contents),
                static_cast<std::streamsize>(size * nmemb));
    return file->good() ? size * nmemb : 0;
}

// Monotonic ms for rate limiting. Steady, not system, clock: a wall-clock
// adjustment mid-download must not stall or spam progress.
std::uint64_t monotonicNowMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool cancellationRequested(const CancelFn& isCancelled) noexcept {
    if (!isCancelled) return false;
    try {
        return isCancelled();
    } catch (...) {
        // An exception must not cross a libcurl callback's C boundary.
        return true;
    }
}

struct CurlTransferCallbacks {
    const ProgressFn& onProgress;
    const CancelFn& isCancelled;
    bool cancelled = false;
};

// libcurl's transfer callback runs even when no progress listener is set.
// Its cancellation result aborts the transfer; a throwing progress listener
// still costs only that sample.
int curlXferInfo(void* userp, curl_off_t dltotal, curl_off_t dlnow,
                 curl_off_t /*ultotal*/, curl_off_t /*ulnow*/) {
    auto& callbacks = *static_cast<CurlTransferCallbacks*>(userp);
    if (cancellationRequested(callbacks.isCancelled)) {
        callbacks.cancelled = true;
        return 1;
    }
    if (callbacks.onProgress && dlnow >= 0 && dltotal >= 0) {
        // This is a C boundary: letting an exception unwind through libcurl's
        // frames is undefined behaviour. A sink that throws — bad_alloc while
        // marshalling an event, say — must cost a progress sample, not the
        // process.
        try {
            callbacks.onProgress(static_cast<std::uint64_t>(dlnow),
                                 static_cast<std::uint64_t>(dltotal));
        } catch (...) {
        }
    }
    if (cancellationRequested(callbacks.isCancelled)) {
        callbacks.cancelled = true;
        return 1;
    }
    return 0;
}

// Append a unique cache-busting query param.
//
// The metadata we GET (logos-repo.json from raw.githubusercontent.com,
// index.json from a GitHub release asset) is mutable but sits behind
// Fastly. After a catalog rebuild the edge can keep serving the OLD
// body for a window even with `Cache-Control: no-cache` (that means
// "revalidate", and the release-download 302 itself is edge-cached).
// A unique query string changes the cache key → guaranteed origin
// fetch → the client never shows a removed/renamed module just
// because it reloaded too soon after an upstream change. Unbounded
// freshness matters more than CDN offload for these tiny JSON files;
// the actual `.lgx` blobs (getToFile) are immutable per version and
// are intentionally left cacheable.
std::string cacheBustedUrl(const std::string& url) {
    static std::atomic<unsigned long long> seq{0};
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count();
    const unsigned long long n = seq.fetch_add(1, std::memory_order_relaxed);
    const char sep = (url.find('?') == std::string::npos) ? '?' : '&';
    return url + sep + "_lgpd_cb=" +
           std::to_string(static_cast<unsigned long long>(ns)) + "-" +
           std::to_string(n);
}

// Upper bound on a single connection attempt. Without it libcurl gives the
// first address a host resolves to a large share of CURLOPT_TIMEOUT before
// trying the next, so one address that silently drops connections (one of
// a CDN's several) stalled each catalog fetch ~30 s and a package download
// for minutes (logos-package-downloader-module#23). With this cap the same
// fault costs ~5 s, and the transfer still succeeds via the next address.
constexpr long kConnectTimeoutSec = 10;

// Point libcurl at a CA-certificate bundle from the host system.
//
// nixpkgs builds curl against OpenSSL whose only built-in trust anchor is
// a /nix store path (ultimately /nix/var/nix/profiles/default/etc/ssl/
// certs/ca-bundle.crt) that exists ONLY when Nix is installed. A portable
// build copied to a machine without Nix therefore has no trust store, and
// every HTTPS fetch fails certificate verification (CURLE_SSL_CACERT) —
// which is exactly why installing Nix "fixes" the download with no rebuild.
// To stay self-contained we honor the standard env overrides first, then
// probe the well-known per-distro/OS CA locations and pin them explicitly.
// Resolved once and shared by every transfer (the lgpd CLI and the
// in-process package_downloader module both reach here).
void applyCaBundle(CURL* c) {
#ifdef _WIN32
    // libcurl uses Schannel here (nix/default.nix): Windows verifies the chain
    // and fetches a root it lacks, as a fresh install must for ISRG Root X1.
    // REVOKE_BEST_EFFORT: an unreachable CRL server doesn't fail the fetch.
    curl_easy_setopt(c, CURLOPT_SSL_OPTIONS,
                     (long)(CURLSSLOPT_NATIVE_CA | CURLSSLOPT_REVOKE_BEST_EFFORT));
    return;
#else
    // { CAINFO file, CAPATH dir }. Both empty ⇒ nothing usable found, so
    // leave curl on its compiled-in default rather than break a working host.
    static const std::pair<std::string, std::string> ca = [] {
        auto fileOk = [](const char* p) {
            std::error_code ec; return p && *p && fs::is_regular_file(p, ec);
        };
        auto dirOk = [](const char* p) {
            std::error_code ec; return p && *p && fs::is_directory(p, ec);
        };
        // 1) Explicit env overrides. libcurl/OpenSSL honor some of these
        //    natively; setting them ourselves keeps behavior identical across
        //    SSL backends. Guarded by existence so a stale path (e.g. an
        //    inherited NIX_SSL_CERT_FILE pointing at a vanished store path)
        //    doesn't shadow the system probe below.
        for (const char* var : {"CURL_CA_BUNDLE", "SSL_CERT_FILE", "NIX_SSL_CERT_FILE"}) {
            const char* v = std::getenv(var);
            if (fileOk(v)) return std::make_pair(std::string(v), std::string());
        }
        if (const char* d = std::getenv("SSL_CERT_DIR"); dirOk(d))
            return std::make_pair(std::string(), std::string(d));
        // 2) Well-known system CA bundle files (first existing wins).
        for (const char* p : {
                 "/etc/ssl/certs/ca-certificates.crt",                 // Debian/Ubuntu/Arch/Gentoo, NixOS
                 "/etc/pki/tls/certs/ca-bundle.crt",                   // Fedora/RHEL/CentOS
                 "/etc/ssl/ca-bundle.pem",                             // openSUSE
                 "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",  // CentOS/RHEL 7+
                 "/etc/ssl/cert.pem",                                  // macOS, Alpine, FreeBSD
             }) {
            if (fileOk(p)) return std::make_pair(std::string(p), std::string());
        }
        // 3) Well-known hashed-symlink CA directories.
        for (const char* p : {"/etc/ssl/certs", "/etc/pki/tls/certs"}) {
            if (dirOk(p)) return std::make_pair(std::string(), std::string(p));
        }
        return std::make_pair(std::string(), std::string());
    }();

    if (!ca.first.empty())  curl_easy_setopt(c, CURLOPT_CAINFO, ca.first.c_str());
    if (!ca.second.empty()) curl_easy_setopt(c, CURLOPT_CAPATH, ca.second.c_str());
#endif  // _WIN32
}

// Compact reason a libcurl transfer failed: the libcurl error string (with
// its numeric code) when the request never completed, else the non-2xx HTTP
// status. Carried in FetchResult::error so an opaque "fetch failed"
// becomes diagnosable — e.g. a host with no usable CA bundle reports
// "SSL peer certificate or SSH remote key was not OK" instead of nothing.
std::string curlFailDetail(CURLcode res, long httpCode) {
    if (res != CURLE_OK)
        return std::string(curl_easy_strerror(res)) +
               " (curl error " + std::to_string(static_cast<int>(res)) + ")";
    return "HTTP status " + std::to_string(httpCode);
}

class HttpsFetcher : public Fetcher {
public:
    bool canHandle(const std::string& url) const override {
        return url.rfind("https://", 0) == 0;
    }

    FetchResult get(const std::string& url, std::string& out) override {
        curlInit();
        CURL* c = curl_easy_init();
        if (!c) return {false, "curl_easy_init failed"};
        applyCaBundle(c);
        out.clear();
        // Cache-buster + no-cache headers so a reload right after an
        // upstream catalog change never re-serves a stale edge copy.
        const std::string busted = cacheBustedUrl(url);
        struct curl_slist* hdrs = nullptr;
        hdrs = curl_slist_append(hdrs, "Cache-Control: no-cache, no-store, max-age=0");
        hdrs = curl_slist_append(hdrs, "Pragma: no-cache");
        curl_easy_setopt(c, CURLOPT_URL, busted.c_str());
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curlWriteMem);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &out);
        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, kConnectTimeoutSec);
        // Several of these run at once on different threads; without
        // NOSIGNAL libcurl may use SIGALRM to time out name resolution,
        // which is not thread-safe.
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(c, CURLOPT_USERAGENT, "lgpd/2.0");
        CURLcode res = curl_easy_perform(c);
        long code = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
        curl_slist_free_all(hdrs);
        curl_easy_cleanup(c);
        if (res != CURLE_OK || code < 200 || code >= 300)
            return {false, curlFailDetail(res, code)};
        return {true, {}};
    }

    FetchResult getToFile(const std::string& url, const std::string& path) override {
        return getToFile(url, path, ProgressFn{});
    }

    FetchResult getToFile(const std::string& url, const std::string& path,
                          const ProgressFn& onProgress) override {
        return getToFile(url, path, onProgress, CancelFn{});
    }

    FetchResult getToFile(const std::string& url, const std::string& path,
                          const ProgressFn& onProgress,
                          const CancelFn& isCancelled) override {
        if (cancellationRequested(isCancelled)) return {false, "download cancelled"};
        curlInit();
        std::error_code ec;
        fs::create_directories(fs::path(path).parent_path(), ec);
        std::ofstream f(path, std::ios::binary);
        if (!f.is_open()) {
            return {false, "cannot open " + path + " for writing"};
        }

        // Remove the destination on any failure so a half-written or
        // empty file is never left behind for a later step (or the
        // user) to mistake for a good download. The body may already
        // have been partially streamed to disk by curlWriteFile before
        // a non-2xx status or transfer error is known.
        auto fail = [&](std::string why) -> FetchResult {
            f.close();
            std::error_code rmEc;
            fs::remove(path, rmEc);
            return {false, std::move(why)};
        };

        CURL* c = curl_easy_init();
        if (!c) {
            return fail("curl_easy_init failed");
        }

        applyCaBundle(c);
        curl_easy_setopt(c, CURLOPT_URL, url.c_str());
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curlWriteFile);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &f);
        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 600L);
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, kConnectTimeoutSec);
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(c, CURLOPT_USERAGENT, "lgpd/2.0");
        // Reports the FINAL response's size, after FOLLOWLOCATION has chased
        // redirects — needed for GitHub release assets, where only the
        // redirect target carries a Content-Length. `dltotal` is 0 until the
        // headers land, and stays 0 for a chunked response.
        CurlTransferCallbacks callbacks{onProgress, isCancelled};
        if (onProgress || isCancelled) {
            curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, curlXferInfo);
            curl_easy_setopt(c, CURLOPT_XFERINFODATA, &callbacks);
            curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        }
        CURLcode res = curl_easy_perform(c);
        long code = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
        curl_easy_cleanup(c);
        f.close();

        if (callbacks.cancelled || cancellationRequested(isCancelled)) {
            return fail("download cancelled");
        }
        if (res != CURLE_OK || code < 200 || code >= 300) {
            return fail(curlFailDetail(res, code));
        }

        return {true, {}};
    }
};

// At most this many fetches run at once. With includes a refresh can touch a
// few dozen catalogs; a fixed bound keeps the threads, curl handles and TLS
// connections in check while still overlapping the waits.
constexpr size_t kMaxConcurrentFetches = 8;

// Run fn(0..n-1) on up to kMaxConcurrentFetches threads, the calling thread
// included, each taking the next index until none are left; returns once all
// are done. A refresh then costs roughly the slowest fetch per batch instead
// of the sum of all of them.
//
// After an exception from fn, no further items are started, and the first
// exception is rethrown once every thread has joined, so the caller sees the
// failure a serial loop would have raised. If a helper thread cannot be
// created, the threads already started are still joined and the calling
// thread works through what is left, so a starved system degrades to the old
// serial loop instead of terminating.
//
// Not reentrant by design: fn must not call forEachConcurrently itself, so
// the bound holds for the whole process.
void forEachConcurrently(size_t n, const std::function<void(size_t)>& fn) {
    if (n == 0) return;
    if (n == 1) { fn(0); return; }

    std::atomic<size_t> next{0};
    std::atomic<bool> failed{false};
    std::mutex errMu;
    std::exception_ptr firstError;
    auto work = [&] {
        while (!failed.load()) {
            const size_t i = next.fetch_add(1);
            if (i >= n) return;
            try {
                fn(i);
            } catch (...) {
                std::lock_guard<std::mutex> lock(errMu);
                if (!firstError) firstError = std::current_exception();
                failed = true;
            }
        }
    };

    std::vector<std::thread> helpers;
    const size_t wanted = std::min(n, kMaxConcurrentFetches) - 1;
    try {
        helpers.reserve(wanted);
        for (size_t t = 0; t < wanted; ++t) helpers.emplace_back(work);
    } catch (const std::exception&) {
        // std::system_error from thread creation, or bad_alloc: carry on
        // with the helpers that did start, plus this thread.
    }
    work();
    for (auto& t : helpers) t.join();
    if (firstError) std::rethrow_exception(firstError);
}

// ─── logos-repo.json + index.json parsers ─────────────────────────────────────

// ─── the includes document ────────────────────────────────────────────────────
//
// `logos-repo.json` carries an `includesUrl`; the document it points at holds
// the list. Split for the same reason `indexUrl` is separate: the identity card
// is hand-edited and near-static, while what a catalog composes from moves on
// its own cadence and can be generated and served from somewhere else entirely.
//
// A malformed entry is a warning, never a parse failure. The catalog's own
// packages are still good, and refusing them over a typo in a purely additive
// list would take a working catalog offline. The complaints land in
// `includeWarnings` and are reported; they are not swallowed.
void parseIncludes(const json& arr, Repository& dst) {
    for (const auto& inc : arr) {
        if (!inc.is_object()) {
            dst.includeWarnings.push_back("includes[]: entry is not an object — skipped");
            continue;
        }
        if (!inc.contains("repo") || !inc["repo"].is_string()) {
            dst.includeWarnings.push_back("includes[]: entry has no string 'repo' — skipped");
            continue;
        }
        IncludeSpec spec;
        spec.repoUrl = inc["repo"].get<std::string>();
        if (spec.repoUrl.rfind("https://", 0) != 0) {
            dst.includeWarnings.push_back("includes[]: '" + spec.repoUrl +
                                          "' is not an https URL — skipped");
            continue;
        }
        if (!inc.contains("packages")) {
            // No filter: take the whole catalog.
            dst.includes.push_back(std::move(spec));
            continue;
        }
        if (!inc["packages"].is_array()) {
            dst.includeWarnings.push_back("includes[]: '" + spec.repoUrl +
                                          "' has a non-array 'packages' — skipped");
            continue;
        }
        spec.allPackages = false;
        for (const auto& sel : inc["packages"]) {
            PackageSelector ps;
            if (sel.is_string()) {
                // Shorthand: a bare name means every version of that package.
                ps.name = sel.get<std::string>();
            } else if (sel.is_object() && sel.contains("name") && sel["name"].is_string()) {
                ps.name         = sel["name"].get<std::string>();
                ps.versionRange = sel.value("version", "");
                ps.rootHash     = sel.value("rootHash", "");
            } else {
                dst.includeWarnings.push_back("includes[] for '" + spec.repoUrl +
                                              "': selector is neither a name nor "
                                              "an object with a string 'name' — skipped");
                continue;
            }
            if (ps.name.empty()) {
                dst.includeWarnings.push_back("includes[] for '" + spec.repoUrl +
                                              "': selector has an empty name — skipped");
                continue;
            }
            spec.packages.push_back(std::move(ps));
        }
        if (spec.packages.empty()) {
            // An explicit `"packages": []` selects nothing. Following the
            // include would cost two round-trips to contribute zero entries.
            dst.includeWarnings.push_back("includes[]: '" + spec.repoUrl +
                                          "' selects no package — skipped");
            continue;
        }
        dst.includes.push_back(std::move(spec));
    }
}

// Parse the document `includesUrl` points at:
//   { "schemaVersion": 1, "includes": [ { repo, packages? }, ... ] }
//
// `schemaVersion` is advisory here, exactly as it is in logos-repo.json and
// index.json — no client in this format gates on one, and starting here would
// make this document the odd one out.
void parseIncludesDoc(const std::string& body, Repository& dst) {
    json j;
    try {
        j = json::parse(body);
    } catch (const json::exception& e) {
        dst.includeWarnings.push_back(
            std::string("includes document is not valid JSON: ") + e.what());
        return;
    }
    if (!j.is_object()) {
        // A bare array is the specific mistake worth naming: it is the shape
        // the list has inside the document, so it is what a hand-written file
        // ends up being when the wrapper is forgotten.
        dst.includeWarnings.push_back(
            j.is_array()
                ? "includes document is a bare array; it must be an object "
                  "carrying the 'includes' array"
                : "includes document is not a JSON object");
        return;
    }
    if (!j.contains("includes") || !j["includes"].is_array()) {
        dst.includeWarnings.push_back("includes document has no 'includes' array");
        return;
    }
    parseIncludes(j["includes"], dst);
}

bool parseLogosRepoJson(const std::string& body, Repository& dst, std::string& err) {
    try {
        auto j = json::parse(body);
        if (!j.is_object()) { err = "logos-repo.json is not a JSON object"; return false; }
        auto must = [&](const char* k, bool isString = true) {
            if (!j.contains(k)) { err = std::string("missing field '") + k + "'"; return false; }
            if (isString && !j[k].is_string()) { err = std::string("field '") + k + "' is not a string"; return false; }
            return true;
        };
        if (!must("name")) return false;
        if (!must("displayName")) return false;
        if (!must("indexUrl")) return false;
        dst.name        = j["name"].get<std::string>();
        dst.displayName = j["displayName"].get<std::string>();
        dst.description = j.value("description", "");
        dst.homepage    = j.value("homepage", "");
        dst.indexUrl    = j["indexUrl"].get<std::string>();
        dst.trustedSignerDids.clear();
        if (j.contains("trustedSigners") && j["trustedSigners"].is_array()) {
            for (const auto& s : j["trustedSigners"]) {
                if (s.is_object() && s.contains("did") && s["did"].is_string()) {
                    dst.trustedSignerDids.push_back(s["did"].get<std::string>());
                }
            }
        }
        dst.includes.clear();
        dst.includeWarnings.clear();
        dst.includesUrl.clear();
        dst.indexUrls.clear();
        if (j.contains("indexUrls") && j["indexUrls"].is_array()) {
            for (const auto& u : j["indexUrls"]) {
                if (u.is_string()) {
                    dst.indexUrls.push_back(u.get<std::string>());
                }
            }
        }
        if (j.contains("includesUrl")) {
            // Checked before value(): a non-string here would throw out of the
            // whole parse and drop a repository that is otherwise fine.
            if (j["includesUrl"].is_string())
                dst.includesUrl = j["includesUrl"].get<std::string>();
            else
                dst.includeWarnings.push_back("'includesUrl' is not a string — ignored");
        }
        return true;
    } catch (const json::exception& e) {
        err = std::string("JSON parse error: ") + e.what();
        return false;
    }
}

bool isHttpsUrl(const std::string& url) {
    return url.rfind("https://", 0) == 0;
}

// Order `index.json#packages[].versions[]` newest-first, by SemVer precedence.
//
// This is the ordering every client ultimately sees: getCatalogJson re-sorts on
// read, so it OVERRIDES whatever order the catalog file was written in, and the
// package-manager UI reads versions[0] as "latest".
//
// It used to sort on `releasedAt` alone, which is a publish time, not a version:
// a `2.0.0-alpha` cut after `1.9.0`, or a `1.2.1` backported after `2.0.0`,
// took the top slot and was shown to users as the newest release. The date now
// only breaks ties between entries sharing a version (the same version
// republished with a different rootHash).
//
// Null entries in versions[] would crash value() with type_error 306 — fall
// back to empty strings, which sort last (an unparseable version ranks below
// every real one).
struct VersionPrecedenceDesc {
    bool operator()(const json& a, const json& b) const {
        const auto versionOf = [](const json& v) {
            return v.is_object() ? objOrEmpty(v, "manifest").value("version", "") : std::string();
        };
        const auto dateOf = [](const json& v) {
            return v.is_object() ? v.value("releasedAt", "") : std::string();
        };
        const int cmp = logos::semver::compare(versionOf(a), versionOf(b));
        if (cmp != 0) return cmp > 0;
        return dateOf(a) > dateOf(b);
    }
};

} // namespace

bool sameRepositoryUrl(const std::string& a, const std::string& b) {
    const std::string key = repositoryUrlKey(a);
    return !key.empty() && key == repositoryUrlKey(b);
}

std::shared_ptr<Fetcher> makeHttpsFetcher() {
    return std::make_shared<HttpsFetcher>();
}

// ─── RepositoryRegistry::Impl ─────────────────────────────────────────────────

struct RepositoryRegistry::Impl {
    std::string configPath;
    bool persistent = false;
    // Two independent flags for the default repo:
    //   defaultDisabled — soft state; row stays in list() with enabled=false
    //                     so Settings can render a toggled-off entry.
    //   defaultRemoved  — hard state; list() omits the default entirely.
    //                     User must re-add by URL. Independent so a re-add
    //                     restores the disabled state deterministically.
    bool defaultDisabled = false;
    bool defaultRemoved  = false;
    std::vector<Repository> userRepos;        // persisted (url + enabled only)
    Repository defaultRepo;                   // always present
    // Repositories reached by following includes[]. Rebuilt from scratch by
    // every refresh(); never persisted, never offered to add/remove/setEnabled.
    std::vector<Repository> derivedRepos;
    bool followIncludes = true;
    DownloadSource downloadSource = DownloadSource::Any;
    std::vector<std::string> logosNames;      // persisted, only grows
    bool logosNamesUnsaved = false;
    IndexReader indexReader;                  // reads Logos's index before its catalog goes
    std::shared_ptr<Fetcher> fetcher;
    mutable std::mutex mu;
    // Held by add, remove and enable calls, before `mu` and across change()'s
    // read, so a change made during the read lands after it. Never by reads:
    // the one change() makes learns names through them.
    std::mutex changeMu;

    // Bounds on the include walk. A catalog is third-party input, so the graph
    // it describes has to be assumed hostile or simply wrong: without a cap, a
    // deep chain turns one `repo add` into an unbounded fan-out of round-trips
    // behind a caller that has its own deadline.
    static constexpr int kMaxIncludeDepth = 4;
    static constexpr size_t kMaxIncludeNodesPerRoot = 32;

    Impl() {
        defaultRepo.url = kDefaultRepositoryUrl;
        defaultRepo.isDefault = true;
        defaultRepo.enabled = true;
        fetcher = makeHttpsFetcher();
    }

    void load() {
        if (!persistent) return;
        std::ifstream f(configPath);
        if (!f.is_open()) return;
        try {
            json j; f >> j;
            // First: a field of the wrong type below throws.
            logosNames.clear();
            addNamesLocked(namesIn(j));
            defaultDisabled = j.value("defaultDisabled", false);
            defaultRemoved  = j.value("defaultRemoved",  false);
            followIncludes  = j.value("followIncludes",  true);
            // An unknown value keeps Any rather than dropping the whole config.
            if (j.contains("downloadSource") && j["downloadSource"].is_string()) {
                if (auto s = parseDownloadSource(j["downloadSource"].get<std::string>()))
                    downloadSource = *s;
            }
            userRepos.clear();
            if (j.contains("repositories") && j["repositories"].is_array()) {
                for (const auto& r : j["repositories"]) {
                    if (!r.is_object() || !r.contains("url") || !r["url"].is_string()) continue;
                    Repository repo;
                    repo.url = r["url"].get<std::string>();
                    repo.enabled = r.value("enabled", true);
                    userRepos.push_back(std::move(repo));
                }
            }
        } catch (...) {
            // Ignore parse errors; treat as empty config.
        }
    }

    std::string save() {
        if (!persistent) return "registry is in-memory only (pass --config <path>)";
        // Names another instance saved meanwhile: they only grow.
        if (auto saved = readConfig()) addNamesLocked(namesIn(*saved));
        json j;
        j["schemaVersion"] = 1;
        j["defaultDisabled"] = defaultDisabled;
        j["defaultRemoved"]  = defaultRemoved;
        j["followIncludes"]  = followIncludes;
        j["downloadSource"]  = downloadSourceName(downloadSource);
        j["logosNames"]      = logosNames;
        json arr = json::array();
        for (const auto& r : userRepos) {
            json e;
            e["url"] = r.url;
            e["enabled"] = r.enabled;
            arr.push_back(std::move(e));
        }
        j["repositories"] = std::move(arr);
        const std::string err = writeConfig(j);
        if (err.empty()) logosNamesUnsaved = false;
        return err;
    }

    std::string writeConfig(const json& j) const {
        // Before the file is emptied: dump() throws on a string that isn't
        // UTF-8.
        const std::string text = j.dump(2);
        std::error_code ec;
        fs::create_directories(fs::path(configPath).parent_path(), ec);
        std::ofstream f(configPath);
        if (!f.is_open()) return "cannot write config file: " + configPath;
        f << text;
        return f.good() ? std::string() : ("write failed: " + configPath);
    }

    // The config file as saved, when it holds a JSON object.
    std::optional<json> readConfig() const {
        std::ifstream f(configPath);
        if (!f.is_open()) return std::nullopt;
        try {
            json j;
            f >> j;
            if (j.is_object()) return j;
        } catch (...) {
        }
        return std::nullopt;
    }

    // The names config `j` holds: the non-empty strings under `logosNames`.
    static std::vector<std::string> namesIn(const json& j) {
        std::vector<std::string> names;
        const auto it = j.find("logosNames");
        if (it == j.end() || !it->is_array()) return names;
        for (const auto& n : *it)
            if (n.is_string() && !n.get<std::string>().empty()) names.push_back(n.get<std::string>());
        return names;
    }

    // Adds `names` to logosNames, each once (case-insensitively); one that
    // isn't UTF-8 couldn't be saved. Needs `mu`.
    bool addNamesLocked(const std::vector<std::string>& names) {
        std::unordered_set<std::string> seen;
        for (const auto& n : logosNames) seen.insert(asciiLower(n));
        bool added = false;
        for (const auto& n : names) {
            if (n.empty() || !isUtf8(n) || !seen.insert(asciiLower(n)).second) continue;
            logosNames.push_back(n);
            added = true;
        }
        return added;
    }

    // Writes logosNames into the config file and nothing else: a catalog read
    // changed nothing else, so neither a setting only this run holds nor an
    // older copy of another instance's is saved. A file that is there but
    // can't be read is left as it is. Needs `mu`.
    std::string saveLogosNamesLocked() {
        json j = {{"schemaVersion", 1}};
        std::error_code ec;
        if (fs::exists(configPath, ec)) {
            auto saved = readConfig();
            if (!saved) return "config file unreadable, names not saved: " + configPath;
            j = std::move(*saved);
            addNamesLocked(namesIn(j));
        }
        j["logosNames"] = logosNames;
        return writeConfig(j);
    }

    // Adds `names` to logosNames and saves them when that changed anything or
    // an earlier save failed. Needs `mu`.
    std::string learnLocked(const std::vector<std::string>& names) {
        const bool added = addNamesLocked(names);
        if (!persistent || !(added || logosNamesUnsaved)) return {};
        const std::string err = saveLogosNamesLocked();
        logosNamesUnsaved = !err.empty();
        return err;
    }

    // Whether `url` names the default: exactly its URL, or another spelling
    // of it that no user repository matches (configs saved before URLs
    // matched leniently can hold one spelled like it). Needs `mu`.
    bool namesDefaultLocked(const std::string& url) const {
        if (url == defaultRepo.url) return true;
        return sameRepositoryUrl(url, defaultRepo.url)
            && std::none_of(userRepos.begin(), userRepos.end(),
                            [&](const Repository& r) { return sameRepositoryUrl(r.url, url); });
    }

    // The user repository `url` names: the one stored under exactly that
    // spelling, else the first under another. Needs `mu`.
    std::vector<Repository>::iterator findUserRepoLocked(const std::string& url) {
        auto it = std::find_if(userRepos.begin(), userRepos.end(),
                               [&](const Repository& r) { return r.url == url; });
        if (it != userRepos.end()) return it;
        return std::find_if(userRepos.begin(), userRepos.end(),
                            [&](const Repository& r) { return sameRepositoryUrl(r.url, url); });
    }

    // Whether `r` is a user repository through which Logos's catalog is on:
    // enabled, under a spelling of Logos's URL (older clients saved one as a
    // row of its own) that can be fetched. One with spaces or an upper-case
    // scheme never resolves.
    static bool servesLogosCatalog(const Repository& r) {
        return r.enabled && isHttpsUrl(r.url)
            && r.url.find_first_of(" \t\r\n") == std::string::npos
            && isLogosCatalogUrl(r.url);
    }

    // Whether Logos's catalog is on: the default, or a user repository that
    // serves it. Needs `mu`.
    bool logosCatalogOnLocked() const {
        return (!defaultRemoved && !defaultDisabled)
            || std::any_of(userRepos.begin(), userRepos.end(), servesLogosCatalog);
    }

    // Logos's names, when none are known yet, read from Logos's URL (not the
    // spelling a row has) through `indexReader`, as every index is. A read
    // that fails changes nothing.
    void readLogosNames() {
        std::shared_ptr<Fetcher> f;
        IndexReader read;
        Repository logos;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (!indexReader || !logosNames.empty()) return;
            f = fetcher;
            read = indexReader;
            logos = defaultRepo;
        }
        try {
            // Only its index is needed, not its includes document.
            if (logos.indexUrl.empty()) refreshOne(*f, logos, false);
            if (logos.indexUrl.empty()) return;
            const auto names = logosNamesInIndex(read(logos));
            std::lock_guard<std::mutex> lock(mu);
            learnLocked(names);
        } catch (...) {
        }
    }

    // Removes what `url` names, or turns it on or off; empty or why it
    // can't. Needs `mu`.
    std::string changeLocked(const std::string& url, bool remove, bool enabled) {
        if (namesDefaultLocked(url)) {
            if (defaultRemoved) return "not registered: " + url;
            if (remove) defaultRemoved = true;
            else defaultDisabled = !enabled;
            return {};
        }
        auto it = findUserRepoLocked(url);
        if (it == userRepos.end()) return "not registered: " + url;
        if (remove) userRepos.erase(it);
        else it->enabled = enabled;
        return {};
    }

    // Whether that change, made now, would turn Logos's catalog off. Tries it
    // and puts everything back. Needs `mu`.
    bool wouldTurnLogosOffLocked(const std::string& url, bool remove, bool enabled) {
        if (!logosCatalogOnLocked()) return false;
        const bool removed = defaultRemoved;
        const bool disabled = defaultDisabled;
        const std::vector<Repository> rows = userRepos;
        const bool off = changeLocked(url, remove, enabled).empty() && !logosCatalogOnLocked();
        defaultRemoved = removed;
        defaultDisabled = disabled;
        userRepos = rows;
        return off;
    }

    // removeRepository() and setEnabled(). Nothing reads Logos's catalog until
    // something needs it, so turning it off unread would leave its names
    // unknown for good. A change that would turn it off with none known reads
    // them first, and is made after: a call stopped during the read leaves
    // the catalog on, to be read another time. Any other change is made under
    // `mu` with that check, so no call at the same moment can make it the
    // last way to go. Changes made meanwhile wait (`changeMu`), so one that
    // has returned isn't undone by an older one still reading.
    std::string change(const std::string& url, bool remove, bool enabled) {
        const std::lock_guard<std::mutex> turn(changeMu);
        {
            std::lock_guard<std::mutex> lock(mu);
            if (!persistent) return "no config file (pass --config <path>)";
            if (!indexReader || !logosNames.empty()
                || !wouldTurnLogosOffLocked(url, remove, enabled)) {
                const std::string err = changeLocked(url, remove, enabled);
                return err.empty() ? save() : err;
            }
        }
        readLogosNames();
        std::lock_guard<std::mutex> lock(mu);
        const std::string err = changeLocked(url, remove, enabled);
        return err.empty() ? save() : err;
    }

    // Resolve one repository's logos-repo.json (and its includes document,
    // unless `withIncludes` is false) through `f`. Static and lock-free so
    // refresh() can run it for several repositories at once with `mu`
    // released; the fetcher is passed in because setFetcher may swap the
    // member while a refresh is in flight.
    static void refreshOne(Fetcher& f, Repository& r, bool withIncludes = true) {
        r.resolveError.clear();
        // Stale includes from a previous resolve must not survive a failed
        // one, or an unreachable catalog keeps pulling in the catalogs it
        // named the last time it answered.
        r.includesUrl.clear();
        r.includes.clear();
        r.includeWarnings.clear();
        if (!isHttpsUrl(r.url)) {
            r.resolveError = "unsupported URL scheme (https required in v1)";
            return;
        }
        std::string body;
        const FetchResult result = f.get(r.url, body);
        if (!result.ok) {
            r.resolveError = "fetch failed: " + r.url;
            if (!result.error.empty())  {
                r.resolveError += " — " + result.error;
            }

            return;
        }
        std::string err;
        Repository parsed = r;  // keep url/enabled/isDefault
        parsed.name.clear();
        parsed.displayName.clear();
        parsed.description.clear();
        parsed.homepage.clear();
        parsed.indexUrl.clear();
        parsed.indexUrls.clear();
        parsed.includesUrl.clear();
        parsed.trustedSignerDids.clear();
        if (!parseLogosRepoJson(body, parsed, err)) {
            r.resolveError = "logos-repo.json: " + err;
            return;
        }
        if (withIncludes) fetchIncludesDoc(f, parsed);
        r = std::move(parsed);
    }

    // Resolve `includesUrl` into `includes`. Every failure here is a warning,
    // never a resolveError: a catalog whose composition list is unreadable
    // still publishes its own packages, and dropping it would turn one
    // unreachable file into a blackout of everything it serves.
    static void fetchIncludesDoc(Fetcher& f, Repository& r) {
        if (r.includesUrl.empty()) return;
        if (!isHttpsUrl(r.includesUrl)) {
            r.includeWarnings.push_back(
                "'includesUrl' is not an https URL: " + r.includesUrl);
            return;
        }
        std::string body;
        const FetchResult result = f.get(r.includesUrl, body);
        if (!result.ok) {
            r.includeWarnings.push_back(
                "includes document unavailable: " + r.includesUrl +
                (result.error.empty() ? "" : " — " + result.error));
            return;
        }
        parseIncludesDoc(body, r);
    }

    // The configured set, without taking `mu` — both list() and listAll()
    // need it and the mutex is not recursive.
    std::vector<Repository> listLocked() const {
        std::vector<Repository> out;
        if (!defaultRemoved) {
            Repository defCopy = defaultRepo;
            defCopy.enabled = !defaultDisabled;
            out.push_back(std::move(defCopy));
        }
        for (const auto& r : userRepos) out.push_back(r);
        return out;
    }

    // One warning raised while walking includes[], kept until the walk is
    // merged back under `mu` (see noteIncludeWarning).
    struct IncludeWarning {
        std::string rootUrl;
        std::string viaUrl;
        std::string text;
    };
    struct IncludeWalk {
        std::vector<Repository> derived;
        std::vector<IncludeWarning> warnings;
    };

    // Walk includes[] from every configured repository in `roots`, one root
    // after another, in root order, which is the order derivedRepos has
    // always had. Within a root each breadth-first wave is fetched at once;
    // walking roots sequentially keeps that the only level of concurrency,
    // so the fetch bound holds (and in practice few roots declare includes).
    //
    // Best-effort throughout. A derived node that fails to resolve is KEPT,
    // carrying its resolveError, so `repo list` can show why a catalog the
    // user expected is missing — dropping it here is what makes an include
    // look like it was never declared.
    static IncludeWalk walkIncludes(Fetcher& f, const std::vector<Repository>& roots) {
        IncludeWalk out;
        for (const auto& root : roots) {
            IncludeWalk w = walkRoot(f, root);
            for (auto& d : w.derived) out.derived.push_back(std::move(d));
            for (auto& x : w.warnings) out.warnings.push_back(std::move(x));
        }
        return out;
    }

    // Breadth-first per root, so the resulting order is exactly the merge
    // precedence the catalog wants: includes[] in declared order, shallower
    // before deeper. The walk proceeds in waves: every node queued so far is
    // checked in queue order, the accepted ones are fetched at once, and only
    // then are their own includes queued. A one-at-a-time BFS visits nodes in
    // that same order, so the node cap, the depth cap, the cycle check and
    // the resulting order are unchanged; only the waiting overlaps.
    static IncludeWalk walkRoot(Fetcher& f, const Repository& root) {
        IncludeWalk out;
        if (!root.enabled || !root.resolveError.empty()) return out;
        if (root.includes.empty()) return out;

        struct Pending {
            IncludeSpec spec;
            std::string viaUrl;
            int depth;
            std::vector<std::string> ancestors;  // repo URLs on the path here
        };
        auto warn = [&](const std::string& viaUrl, std::string text) {
            out.warnings.push_back(IncludeWarning{root.url, viaUrl, std::move(text)});
        };

        std::deque<Pending> queue;
        for (const auto& spec : root.includes)
            queue.push_back(Pending{spec, root.url, 1, {root.url}});

        size_t nodes = 0;
        bool cappedNodes = false;
        while (!queue.empty() && !cappedNodes) {
            std::vector<Pending> accepted;
            while (!queue.empty()) {
                if (nodes >= kMaxIncludeNodesPerRoot) { cappedNodes = true; break; }
                Pending p = std::move(queue.front());
                queue.pop_front();
                if (p.depth > kMaxIncludeDepth) {
                    warn(p.viaUrl, "include '" + p.spec.repoUrl + "' is deeper than " +
                                   std::to_string(kMaxIncludeDepth) + " levels — not followed");
                    continue;
                }
                // Cycle check is per-PATH, not global: a diamond (two includes
                // that both reach the same catalog) is legitimate and must
                // still resolve, while A -> B -> A must stop.
                if (std::find(p.ancestors.begin(), p.ancestors.end(), p.spec.repoUrl)
                        != p.ancestors.end()) {
                    warn(p.viaUrl, "include '" + p.spec.repoUrl +
                                   "' would cycle back on itself — not followed");
                    continue;
                }
                ++nodes;
                accepted.push_back(std::move(p));
            }

            std::vector<Repository> wave(accepted.size());
            for (size_t i = 0; i < accepted.size(); ++i) {
                const Pending& p = accepted[i];
                Repository& d = wave[i];
                d.url         = p.spec.repoUrl;
                d.enabled     = true;
                d.isDerived   = true;
                d.viaUrl      = p.viaUrl;
                d.rootUrl     = root.url;
                d.depth       = p.depth;
                d.allPackages = p.spec.allPackages;
                d.selectors   = p.spec.packages;
            }
            forEachConcurrently(wave.size(), [&](size_t i) { refreshOne(f, wave[i]); });

            for (size_t i = 0; i < wave.size(); ++i) {
                Repository& d = wave[i];
                if (d.resolveError.empty()) {
                    std::vector<std::string> ancestors = accepted[i].ancestors;
                    ancestors.push_back(d.url);
                    for (const auto& spec : d.includes)
                        queue.push_back(Pending{spec, d.url, accepted[i].depth + 1, ancestors});
                }
                out.derived.push_back(std::move(d));
            }
        }
        if (cappedNodes) {
            warn(root.url, "include graph exceeds " +
                           std::to_string(kMaxIncludeNodesPerRoot) +
                           " catalogs — the rest was not followed");
        }
        return out;
    }

    // Warnings are raised while walking, but the Repository they belong to is
    // a copy by then. Record them against the live configured entry so
    // listRepositoriesJson() reports them.
    void noteIncludeWarning(const std::string& rootUrl,
                            const std::string& viaUrl,
                            const std::string& text) {
        const std::string msg =
            (viaUrl.empty() || viaUrl == rootUrl) ? text : (viaUrl + ": " + text);
        if (rootUrl == defaultRepo.url) { defaultRepo.includeWarnings.push_back(msg); return; }
        for (auto& r : userRepos) {
            if (r.url == rootUrl) { r.includeWarnings.push_back(msg); return; }
        }
    }
};

RepositoryRegistry::RepositoryRegistry() : impl_(std::make_unique<Impl>()) {}

RepositoryRegistry::RepositoryRegistry(std::string configPath)
    : impl_(std::make_unique<Impl>()) {
    impl_->configPath = std::move(configPath);
    impl_->persistent = !impl_->configPath.empty();
    impl_->load();
}

RepositoryRegistry::~RepositoryRegistry() = default;

void RepositoryRegistry::setFetcher(std::shared_ptr<Fetcher> fetcher) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->fetcher = std::move(fetcher);
}

void RepositoryRegistry::setIndexReader(IndexReader read) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->indexReader = std::move(read);
}

std::vector<Repository> RepositoryRegistry::list() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->listLocked();
}

std::vector<Repository> RepositoryRegistry::listAll() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    std::vector<Repository> out;
    for (auto& root : impl_->listLocked()) {
        const std::string rootUrl = root.url;
        out.push_back(std::move(root));
        // Derived entries follow their root immediately, in walk order, so a
        // caller that concatenates gets the merge precedence for free.
        for (const auto& d : impl_->derivedRepos) {
            if (d.rootUrl == rootUrl) out.push_back(d);
        }
    }
    return out;
}

void RepositoryRegistry::setFollowIncludes(bool follow) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (impl_->followIncludes == follow) return;
    impl_->followIncludes = follow;
    impl_->derivedRepos.clear();
}

bool RepositoryRegistry::followIncludes() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->followIncludes;
}

DownloadSource RepositoryRegistry::downloadSource() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->downloadSource;
}

std::string RepositoryRegistry::setDownloadSource(DownloadSource source) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->downloadSource = source;
    return impl_->persistent ? impl_->save() : std::string();
}

std::string RepositoryRegistry::addRepository(const std::string& url) {
    const std::lock_guard<std::mutex> turn(impl_->changeMu);
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (!impl_->persistent) return "no config file (pass --config <path>)";
    if (url.empty()) return "url is empty";
    if (!isUtf8(url)) return "url is not UTF-8";
    if (impl_->namesDefaultLocked(url)) {
        if (!impl_->defaultRemoved && !impl_->defaultDisabled)
            return "already registered: " + url;
        Repository probe = impl_->defaultRepo;
        probe.enabled = true;
        Impl::refreshOne(*impl_->fetcher, probe);
        if (!probe.resolveError.empty()) return probe.resolveError;
        impl_->defaultRepo     = std::move(probe);
        impl_->defaultRemoved  = false;
        impl_->defaultDisabled = false;
        return impl_->save();
    }
    if (!isHttpsUrl(url)) return "unsupported URL scheme (https required in v1)";
    if (impl_->findUserRepoLocked(url) != impl_->userRepos.end())
        return "already registered: " + url;
    Repository r;
    r.url = url;
    r.enabled = true;
    // Try to resolve metadata now so the caller learns about a bad URL
    // immediately instead of at first list time.
    Impl::refreshOne(*impl_->fetcher, r);
    if (!r.resolveError.empty()) return r.resolveError;
    impl_->userRepos.push_back(std::move(r));
    return impl_->save();
}

std::string RepositoryRegistry::removeRepository(const std::string& url) {
    return impl_->change(url, true, false);
}

std::string RepositoryRegistry::setEnabled(const std::string& url, bool enabled) {
    return impl_->change(url, false, enabled);
}

std::string RepositoryRegistry::refresh() {
    // Snapshot the configured rows and the fetcher, fetch every repository at
    // once with the mutex RELEASED, then merge the results back by URL.
    // Holding the lock across one fetch after another meant a single slow
    // host stalled list() and findByUrlOrName() for the sum of all fetch
    // times. A row removed while
    // the fetch ran is dropped; one added meanwhile was resolved by
    // addRepository itself; an enabled flag toggled meanwhile wins over the
    // stale snapshot.
    std::vector<Repository> rows;
    std::shared_ptr<Fetcher> fetcher;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        fetcher = impl_->fetcher;
        if (!impl_->defaultRemoved) rows.push_back(impl_->defaultRepo);
        for (const auto& r : impl_->userRepos) rows.push_back(r);
    }
    forEachConcurrently(rows.size(),
                        [&](size_t i) { Impl::refreshOne(*fetcher, rows[i]); });

    std::vector<std::string> errs;
    std::vector<Repository> roots;
    bool followIncludes = true;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        for (auto& fresh : rows) {
            if (fresh.isDefault) {
                if (impl_->defaultRemoved) continue;
                impl_->defaultRepo = std::move(fresh);
                if (!impl_->defaultRepo.resolveError.empty())
                    errs.push_back("default: " + impl_->defaultRepo.resolveError);
                continue;
            }
            auto it = std::find_if(impl_->userRepos.begin(), impl_->userRepos.end(),
                                   [&](const Repository& r) { return r.url == fresh.url; });
            if (it == impl_->userRepos.end()) continue;
            fresh.enabled = it->enabled;
            *it = std::move(fresh);
            if (!it->resolveError.empty()) errs.push_back(it->url + ": " + it->resolveError);
        }
        followIncludes = impl_->followIncludes;
        // Only now: the walk starts from repositories that have just resolved,
        // and refreshOne() is what populates their includes[].
        roots = impl_->listLocked();
    }

    Impl::IncludeWalk walk;
    if (followIncludes) walk = Impl::walkIncludes(*fetcher, roots);

    std::lock_guard<std::mutex> lock(impl_->mu);
    // setFollowIncludes(false) while the walk ran discards what it found.
    impl_->derivedRepos = impl_->followIncludes ? std::move(walk.derived)
                                                : std::vector<Repository>{};
    for (const auto& w : walk.warnings)
        impl_->noteIncludeWarning(w.rootUrl, w.viaUrl, w.text);
    for (const auto& d : impl_->derivedRepos) {
        if (!d.resolveError.empty())
            errs.push_back(d.url + " (included via " + d.viaUrl + "): " + d.resolveError);
    }
    for (const auto& r : impl_->listLocked()) {
        for (const auto& w : r.includeWarnings) errs.push_back(r.url + ": " + w);
    }
    if (errs.empty()) return {};
    std::string out;
    for (auto& e : errs) { out += e; out += '\n'; }
    return out;
}

std::optional<Repository> RepositoryRegistry::findByUrlOrName(const std::string& s) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    auto match = [&](const Repository& r) {
        return r.url == s || (!r.name.empty() && r.name == s);
    };
    if (match(impl_->defaultRepo)) {
        if (impl_->defaultRemoved) return std::nullopt;
        Repository copy = impl_->defaultRepo;
        copy.enabled = !impl_->defaultDisabled;
        return copy;
    }
    for (const auto& r : impl_->userRepos) {
        if (match(r)) return r;
    }
    // Then included catalogs, so `--repo <origin>` can scope to one of them.
    // Configured repositories win a name clash: those are the user's own.
    for (const auto& d : impl_->derivedRepos) {
        if (match(d)) return d;
    }
    return std::nullopt;
}

std::vector<std::string> RepositoryRegistry::logosNames() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->logosNames;
}

std::string RepositoryRegistry::learnLogosNames(const std::vector<std::string>& names) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->learnLocked(names);
}

bool RepositoryRegistry::isPersistent() const { return impl_->persistent; }
std::string RepositoryRegistry::configPath() const { return impl_->configPath; }

// ─── PackageDownloaderLib::Impl ───────────────────────────────────────────────

struct PackageDownloaderLib::Impl {
    RepositoryRegistry registry;
    std::shared_ptr<Fetcher> fetcher = makeHttpsFetcher();
    std::shared_ptr<Fetcher> storageFetcher;

    // Caches: url -> body
    std::unordered_map<std::string, std::string> indexJsonByRepoUrl;
    // The source of each cached index, by repository URL.
    struct IndexSource {
        std::string source;         // "logos" or "http"
        std::string storageError;   // the Logos Storage error when http served the index
    };
    std::unordered_map<std::string, IndexSource> indexSourceByRepoUrl;
    // The download source used to fetch the cached indexes.
    // fetchIndex empties the cache when the source changes.
    DownloadSource indexCacheSource = DownloadSource::Any;
    // Repos whose index fetch last failed: reading one later changes the catalog.
    std::unordered_set<std::string> failedIndexRepoUrls;
    // An index fetch in progress, by repository URL, shared by its readers.
    struct IndexFetch {
        std::string body;
        std::string err;
    };
    std::unordered_map<std::string, std::shared_future<IndexFetch>> indexFetchesInFlight;
    // Bumped by clearCaches(): a fetch started before it isn't cached.
    uint64_t indexGeneration = 0;
    std::atomic<uint64_t> catalogRevision{0};
    // True once registry.refresh() has resolved every repo's
    // logos-repo.json this process. Guards ensureMetadata so a catalog
    // browse doesn't re-fetch all repo metadata on every call. Reset by
    // setFetcher (new fetcher → must re-resolve) and forced by
    // refreshCatalogs (explicit reload).
    bool metadataResolved = false;

    mutable std::mutex mu;

    Impl() { readIndexesForRegistry(); }
    explicit Impl(std::string configPath) : registry(std::move(configPath)) {
        readIndexesForRegistry();
    }

    // The registry reads Logos's index before its catalog goes as every index
    // is read here, so the download source picks the transport.
    void readIndexesForRegistry() {
        registry.setIndexReader([this](const Repository& r) { return fetchIndex(r); });
    }

    bool ensureMetadata() {
        std::lock_guard<std::mutex> lock(mu);

        // Lazy: resolve repo metadata once per process. The first
        // catalog/list/resolve call pays the network cost; later calls
        // reuse it. Best-effort — refresh() records per-repo errors and
        // never throws, so a partial failure still leaves the working
        // repos usable. Use refreshCatalogs() to force a re-fetch.
        if (metadataResolved) return true;
        registry.refresh();
        metadataResolved = true;
        return true;
    }

    // `err` receives the transport's reason when the index cannot be read.
    // Without it an unreachable catalog is indistinguishable from one that
    // simply does not carry the package.
    //
    // Concurrent reads of one repository share a single fetch: two over Logos
    // Storage would otherwise collide on the same name resolve or CID.
    std::string fetchIndex(const Repository& r, std::string* err = nullptr) {
        if (r.indexUrl.empty()) {
            if (err) *err = "repository metadata declares no indexUrl";
            return {};
        }

        const DownloadSource downloadSource = registry.downloadSource();

        std::shared_ptr<Fetcher> f;
        std::shared_ptr<Fetcher> storage;
        std::shared_ptr<std::promise<IndexFetch>> owned;
        std::shared_future<IndexFetch> shared;
        uint64_t generation = 0;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (downloadSource != indexCacheSource) {
                clearCaches();
                indexCacheSource = downloadSource;
                ++catalogRevision;
            }

            auto it = indexJsonByRepoUrl.find(r.url);
            if (it != indexJsonByRepoUrl.end()) return it->second;

            auto running = indexFetchesInFlight.find(r.url);
            if (running != indexFetchesInFlight.end()) {
                shared = running->second;
            } else {
                owned = std::make_shared<std::promise<IndexFetch>>();
                shared = owned->get_future().share();
                indexFetchesInFlight.emplace(r.url, shared);
                generation = indexGeneration;
            }
            f = fetcher;
            storage = storageFetcher;
        }

        if (!owned) {
            const IndexFetch done = shared.get();
            if (err) *err = done.err;
            return done.body;
        }

        IndexFetch done;
        IndexSource indexSource;
        bool fetched = false;
        try {
            fetched = fetchIndexFrom(r, downloadSource, *f, storage.get(), done, indexSource);
        } catch (const std::exception& e) {
            done = {{}, std::string("index fetch failed: ") + e.what()};
        } catch (...) {
            done = {{}, "index fetch failed"};
        }

        // Logos's own index, however its catalog is configured or included and
        // whichever transport served it, before any reader of it returns. A
        // throw here would leave those readers waiting.
        try {
            if (fetched && isLogosCatalogUrl(r.url))
                registry.learnLogosNames(logosNamesInIndex(done.body));
        } catch (...) {
        }

        {
            std::lock_guard<std::mutex> lock(mu);
            // A source change or a refresh while this ran: the result is the
            // old one's, so it is handed to its callers and not cached.
            if (generation == indexGeneration) {
                indexFetchesInFlight.erase(r.url);
                if (fetched) {
                    indexJsonByRepoUrl[r.url] = done.body;
                    indexSourceByRepoUrl[r.url] = indexSource;
                    if (failedIndexRepoUrls.erase(r.url)) ++catalogRevision;
                } else {
                    failedIndexRepoUrls.insert(r.url);
                }
            }
        }
        owned->set_value(done);

        if (err) *err = done.err;
        return done.body;
    }

    // One fetch of `r`'s index, Logos Storage first when `downloadSource`
    // allows it, then HTTP. Fills `out` (body or error) and `indexSource`.
    static bool fetchIndexFrom(const Repository& r, DownloadSource downloadSource, Fetcher& f,
                               Fetcher* storage, IndexFetch& out, IndexSource& indexSource) {
        // A repository without indexUrls has no storage URL: its index
        // comes from indexUrl over HTTP, whatever the source.
        const DownloadSource source =
            r.indexUrls.empty() ? DownloadSource::Http : downloadSource;

        std::string storageUrl;
        std::string httpsUrl = r.indexUrl;
        bool unhandledUrl = false;
        for (const auto& u : r.indexUrls) {
            if (source != DownloadSource::Http && storage
                && storage->canHandle(u)) {
                storageUrl = u;
            } else if (f.canHandle(u)) {
                httpsUrl = u;
            } else {
                unhandledUrl = true;
            }
        }

        // Like a package download: when the storage node cannot fetch the
        // index, say why.
        std::string storageSkipped;
        if (source != DownloadSource::Http && storageUrl.empty() && unhandledUrl) {
            storageSkipped = "the storage node cannot fetch the index: it is not "
                             "running, or runs on another network";
        }

        // If source is logos only, we can remove the http fallback.
        if (source == DownloadSource::Logos) {
            httpsUrl.clear();
        }

        // If source is logos only and there is no storage URL, the fetch fails now.
        if (source == DownloadSource::Logos && storageUrl.empty()) {
            out.err = storageSkipped.empty()
                ? "index fetch failed: storage url is empty (download source: logos)"
                : "index fetch failed: " + storageSkipped
                      + " (download source: logos, so HTTP is not tried)";
            return false;
        }

        // Logos Storage first, then HTTP.
        std::string body;
        std::string error = storageSkipped;
        bool fetched = false;

        if (!storageUrl.empty()) {
            const FetchResult result = storage->get(storageUrl, body);
            fetched = result.ok;
            if (fetched) {
                indexSource.source = "logos";
            } else {
                error = storageUrl + (result.error.empty() ? "" : " - " + result.error);
            }
        }

        if (!fetched && !httpsUrl.empty()) {
            indexSource.source = "http";
            indexSource.storageError = error;
            body.clear();
            const FetchResult result = f.get(httpsUrl, body);
            fetched = result.ok;
            if (!fetched) {
                if (!error.empty()) {
                    error += "; ";
                }

                error += httpsUrl + (result.error.empty() ? "" : " - " + result.error);
            }
        }

        if (!fetched) {
            out.err = "index fetch failed: " + error;
            return false;
        }
        out.body = std::move(body);
        return true;
    }

    // One index as read for a single call: the body, or why it is missing.
    struct IndexRead {
        std::string body;
        std::string err;
    };
    // repo url -> its index, for the call that read them.
    using IndexReads = std::unordered_map<std::string, IndexRead>;

    // Read the index of every repository in `repos` at once (cached ones are
    // returned from the cache) and hand the results back to the caller. A
    // catalog over N repositories then costs about the slowest index instead
    // of the sum of all of them. The results belong to this call: a
    // clearCaches() from a concurrent refresh cannot make them disappear
    // between the fetch and the read. Callers pass exactly the repositories
    // they are about to read; a URL listed twice (a diamond of includes) is
    // read once.
    IndexReads prefetchIndexes(const std::vector<Repository>& repos) {
        std::vector<const Repository*> unique;
        std::unordered_set<std::string> seen;
        for (const auto& r : repos) {
            if (seen.insert(r.url).second) unique.push_back(&r);
        }
        std::vector<IndexRead> out(unique.size());
        forEachConcurrently(unique.size(), [&](size_t i) {
            out[i].body = fetchIndex(*unique[i], &out[i].err);
        });
        IndexReads reads;
        for (size_t i = 0; i < unique.size(); ++i)
            reads.emplace(unique[i]->url, std::move(out[i]));
        return reads;
    }

    // `r`'s index from `reads` when the caller prefetched it, else fetched
    // (or served from the cache) as before.
    std::string indexFor(const Repository& r, const IndexReads* reads,
                         std::string* err = nullptr) {
        if (reads) {
            auto it = reads->find(r.url);
            if (it != reads->end()) {
                if (err) *err = it->second.err;
                return it->second.body;
            }
        }
        return fetchIndex(r, err);
    }

    void clearCaches() {
        indexJsonByRepoUrl.clear();
        indexSourceByRepoUrl.clear();
        failedIndexRepoUrls.clear();
        indexFetchesInFlight.clear();
        ++indexGeneration;
    }

    // Does `source`'s include filter admit this package at all? Returns the
    // selectors that name it — empty means "not selected". A source with no
    // filter (a configured repo, or an include that took the whole catalog)
    // admits everything and never reaches here.
    static std::vector<const PackageSelector*> selectorsFor(const Repository& source,
                                                            const std::string& name) {
        std::vector<const PackageSelector*> out;
        for (const auto& sel : source.selectors) {
            if (sel.name == name) out.push_back(&sel);
        }
        return out;
    }

    // A version passes if ANY selector naming its package accepts it, so two
    // selectors for one package union rather than intersect. Within one
    // selector, `version` and `rootHash` both have to hold.
    static bool versionAccepted(const std::vector<const PackageSelector*>& sels,
                                const json& versionEntry) {
        const std::string ver =
            objOrEmpty(versionEntry, "manifest").value("version", "");
        const std::string hash = versionEntry.value("rootHash", "");
        for (const auto* sel : sels) {
            if (!sel->versionRange.empty() && !semverRangeMatches(sel->versionRange, ver))
                continue;
            if (!sel->rootHash.empty() && sel->rootHash != hash) continue;
            return true;
        }
        return false;
    }

    // Package-level fields the catalog lifts out of a version's embedded
    // manifest. Recomputed from whichever version ends up at [0] AFTER the
    // merge and sort: with several catalogs contributing versions of one
    // package, "the first entry in the file" is no longer a meaningful
    // source for the package's own description or icon.
    static void applyHeaderFields(json& entry, const json& versionEntry) {
        const json& manifest = objOrEmpty(versionEntry, "manifest");
        entry["displayName"] = manifest.value("display_name", "");
        entry["description"] = manifest.value("description", "");
        entry["type"]        = manifest.value("type", "");
        entry["category"]    = manifest.value("category", "");
        entry["author"]      = manifest.value("author", "");
        entry["manifestVersion"] = manifest.value("manifestVersion", "");
        // `provides` is an array of intent objects; value(key, "")
        // would throw converting it to the string default.
        entry["provides"] = manifest.contains("provides") ? manifest["provides"]
                                                          : json::array();
        // Resolved against the ORIGIN's indexUrl when the entry was built —
        // an included package's icon sits next to the index that published
        // it, not next to the one the user configured.
        if (versionEntry.contains("iconUrl")) entry["icon"] = versionEntry["iconUrl"];
        else entry.erase("icon");
        entry["originRepositoryUrl"]  = versionEntry.value("originRepositoryUrl", "");
        entry["originRepositoryName"] = versionEntry.value("originRepositoryName", "");
        entry["originRepositoryDisplayName"] =
            versionEntry.value("originRepositoryDisplayName", "");
    }

    // The storage node's network, or empty under "http" or without a storage
    // fetcher. Each call asks the storage fetcher: read it once per listing.
    std::string readStorageNetwork() {
        if (registry.downloadSource() == DownloadSource::Http) {
            return {};
        }

        std::shared_ptr<Fetcher> storage;
        {
            std::lock_guard<std::mutex> lock(mu);
            storage = storageFetcher;
        }

        return storage ? storage->network() : std::string();
    }

    // Synthesise the catalog entries for one repo from its index.json
    // body and append them to `out`. Single source of truth for the
    // entry shape so getCatalogJson (all repos) and getCatalogForRepoJson
    // (one repo) can't diverge — the latter previously returned the raw
    // index `packages[]`, missing the synthesised repositoryUrl /
    // repository{Name,DisplayName} / package-level type/category/etc.
    // and the date-sorted versions that callers (CLI/UI/C API) expect.
    //
    // `source` is the catalog the packages actually live in; `root` is the
    // repository the USER configured, which for an included catalog is the
    // one that pulled it in. `repositoryUrl` names the root — the UI groups
    // its sections by that field, so stamping the origin there would make an
    // aggregate catalog render as nothing at all. The origin travels in the
    // `origin*` fields instead, and on every version entry, because after a
    // merge one package's versions can come from several catalogs.
    void appendCatalogEntries(const Repository& source, const Repository& root,
                              const std::string& body, const std::string& storageNetwork,
                              json& out) {
        if (body.empty()) return;
        json idx;
        try {
            idx = json::parse(body);
        } catch (...) {
            return;
        }
        if (!idx.is_object() || !idx.contains("packages")
            || !idx["packages"].is_array()) return;
        const std::string originName =
            source.name.empty() ? source.url : source.name;
        const auto slash = source.indexUrl.find_last_of('/');
        // Stamped on each read, never into the cached index, so a new
        // download source or storage network shows on the next listing.
        const DownloadSource downloadSource = registry.downloadSource();

        for (auto& pkg : idx["packages"]) {
            if (!pkg.is_object() || !pkg.contains("name")) continue;
            // Per package, not per repo: a field of an unexpected type throws
            // out of the entry build, and the cost must stay with the package
            // that carries it.
            try {
                const std::string pkgName = pkg["name"].get<std::string>();
                std::vector<const PackageSelector*> sels;
                if (!source.allPackages) {
                    sels = selectorsFor(source, pkgName);
                    if (sels.empty()) continue;  // not selected by this include
                }

                json entry;
                entry["repositoryUrl"]  = root.url;
                entry["repositoryName"] = root.name.empty() ? root.url : root.name;
                entry["repositoryDisplayName"] = root.displayName;
                entry["name"] = pkg["name"];

                json versions = json::array();
                for (auto& v : pkg.value("versions", json::array())) {
                    if (!source.allPackages && (!v.is_object() || !versionAccepted(sels, v)))
                        continue;
                    // Listing, resolving and downloading must agree on what
                    // is pkgName's (releaseNamesPackage()).
                    if (v.is_object() && !releaseNamesPackage(v, pkgName)) continue;
                    if (v.is_object()) {
                        v["originRepositoryUrl"]  = source.url;
                        v["originRepositoryName"] = originName;
                        v["originRepositoryDisplayName"] = source.displayName;
                        const std::string iconPath = objOrEmpty(v, "icon").value("path", "");
                        if (!iconPath.empty() && slash != std::string::npos)
                            v["iconUrl"] = source.indexUrl.substr(0, slash) + "/" + iconPath;
                        annotateSources(v, downloadSource, storageNetwork);
                    }
                    versions.push_back(v);
                }
                // A filter that matched the name but no version contributes
                // nothing — surfacing an empty package would read as "this
                // catalog has it but it is broken".
                if (!source.allPackages && versions.empty()) continue;

                std::stable_sort(versions.begin(), versions.end(), VersionPrecedenceDesc{});
                if (!versions.empty()) applyHeaderFields(entry, versions[0]);
                entry["versions"] = std::move(versions);
                out.push_back(std::move(entry));
            } catch (...) {
                continue;
            }
        }
    }

    // Reduce entries that name the same package into one, for a single
    // configured repository. `entries` must already be in precedence order:
    // the root's own index first, then its includes in declared order,
    // shallower before deeper.
    //
    // Versions are unioned, because two catalogs publishing different
    // versions of one package is the whole point of an include. A version
    // present in both is the actual collision, and the earlier contributor —
    // the local one — keeps it. The loser is reported, not dropped silently.
    json mergeCatalogEntries(const json& entries, std::vector<std::string>* warnings) {
        json out = json::array();
        std::unordered_map<std::string, size_t> slotByName;
        std::vector<std::unordered_set<std::string>> seenVersions;
        const auto versionOf = [](const json& v) {
            return v.is_object() ? objOrEmpty(v, "manifest").value("version", "")
                                 : std::string();
        };

        for (const auto& e : entries) {
            const std::string name = e.value("name", "");
            auto it = slotByName.find(name);
            if (it == slotByName.end()) {
                slotByName[name] = out.size();
                out.push_back(e);
                std::unordered_set<std::string> have;
                for (const auto& v : e.value("versions", json::array()))
                    have.insert(versionOf(v));
                seenVersions.push_back(std::move(have));
                continue;
            }
            json& acc = out[it->second];
            auto& have = seenVersions[it->second];
            for (const auto& v : e.value("versions", json::array())) {
                const std::string ver = versionOf(v);
                if (have.count(ver)) {
                    if (warnings) {
                        warnings->push_back(
                            name + " " + ver + " from " +
                            v.value("originRepositoryName", "an included catalog") +
                            " is shadowed by the copy already in " +
                            acc.value("repositoryName", "this catalog"));
                    }
                    continue;
                }
                have.insert(ver);
                acc["versions"].push_back(v);
            }
        }

        for (auto& e : out) {
            if (!e.contains("versions") || !e["versions"].is_array()
                || e["versions"].empty()) continue;
            std::stable_sort(e["versions"].begin(), e["versions"].end(),
                             VersionPrecedenceDesc{});
            applyHeaderFields(e, e["versions"][0]);
        }
        return out;
    }

    // Everything one configured repository contributes: its own packages plus
    // those of every catalog it includes, merged.
    json catalogForRoot(const Repository& root,
                        const std::vector<Repository>& all,
                        std::vector<std::string>* warnings,
                        const std::string& storageNetwork = {},
                        const IndexReads* reads = nullptr) {
        json entries = json::array();
        appendCatalogEntries(root, root, indexFor(root, reads), storageNetwork, entries);
        for (const auto& d : all) {
            if (!d.isDerived || d.rootUrl != root.url) continue;
            if (!d.resolveError.empty()) continue;
            appendCatalogEntries(d, root, indexFor(d, reads), storageNetwork, entries);
        }
        return mergeCatalogEntries(entries, warnings);
    }
};

PackageDownloaderLib::PackageDownloaderLib()
    : impl_(std::make_unique<Impl>()) {}

PackageDownloaderLib::PackageDownloaderLib(std::string configPath)
    : impl_(std::make_unique<Impl>(std::move(configPath))) {}

PackageDownloaderLib::~PackageDownloaderLib() = default;

void PackageDownloaderLib::setFetcher(std::shared_ptr<Fetcher> fetcher) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->fetcher = fetcher;
    impl_->registry.setFetcher(fetcher);
    impl_->clearCaches();
    // New fetcher → the once-per-process metadata resolution must run
    // again (against the new fetcher) on the next ensureMetadata.
    impl_->metadataResolved = false;
}

void PackageDownloaderLib::setStorageFetcher(std::shared_ptr<Fetcher> fetcher) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->storageFetcher = fetcher;
}

uint64_t PackageDownloaderLib::catalogRevision() const { return impl_->catalogRevision.load(); }

RepositoryRegistry& PackageDownloaderLib::registry() { return impl_->registry; }
const RepositoryRegistry& PackageDownloaderLib::registry() const { return impl_->registry; }

static json repositoriesJson(const RepositoryRegistry& registry) {
    const auto all = registry.listAll();
    json arr = json::array();
    for (const auto& r : registry.list()) {
        json e;
        e["url"] = r.url;
        const RepoSource src = repoSource(r.url);
        e["sourceOwner"] = src.owner;
        e["sourceRepo"]  = src.repo;
        e["sourceHost"]  = src.host;
        e["enabled"] = r.enabled;
        e["isDefault"] = r.isDefault;
        e["name"] = r.name;
        e["displayName"] = r.displayName;
        e["description"] = r.description;
        e["homepage"] = r.homepage;
        e["indexUrl"] = r.indexUrl;
        e["trustedSignerDids"] = r.trustedSignerDids;
        e["resolveError"] = r.resolveError;
        e["includesUrl"] = r.includesUrl;
        // The catalogs this one pulls in, as resolved — not as declared. A
        // declared include that could not be fetched appears here with its
        // own resolveError, which is the only place that failure is visible:
        // the merged catalog just has fewer packages in it.
        json includes = json::array();
        for (const auto& d : all) {
            if (!d.isDerived || d.rootUrl != r.url) continue;
            json inc;
            inc["url"] = d.url;
            inc["viaUrl"] = d.viaUrl;
            inc["depth"] = d.depth;
            inc["name"] = d.name;
            inc["displayName"] = d.displayName;
            inc["indexUrl"] = d.indexUrl;
            inc["allPackages"] = d.allPackages;
            json sels = json::array();
            for (const auto& sel : d.selectors) {
                sels.push_back(json{{"name", sel.name},
                                    {"version", sel.versionRange},
                                    {"rootHash", sel.rootHash}});
            }
            inc["packages"] = std::move(sels);
            inc["resolveError"] = d.resolveError;
            includes.push_back(std::move(inc));
        }
        e["includes"] = std::move(includes);
        e["includeWarnings"] = r.includeWarnings;
        arr.push_back(std::move(e));
    }
    return arr;
}

std::string PackageDownloaderLib::listRepositoriesJson() {
    impl_->ensureMetadata();
    json arr = repositoriesJson(impl_->registry);

    std::lock_guard<std::mutex> lock(impl_->mu);
    for (auto& e : arr) {
        const auto it = impl_->indexSourceByRepoUrl.find(e["url"].get<std::string>());
        const bool known = it != impl_->indexSourceByRepoUrl.end();
        e["indexSource"] = known ? it->second.source : "";
        e["indexStorageError"] = known ? it->second.storageError : "";
    }

    return arr.dump();
}

// The repositories whose indexes a full catalog build reads: enabled, with a
// resolved logos-repo.json. Included catalogs only exist under such a root.
static std::vector<Repository> catalogRepos(const std::vector<Repository>& all) {
    std::vector<Repository> out;
    for (const auto& r : all) {
        if (r.enabled && r.resolveError.empty()) out.push_back(r);
    }
    return out;
}

std::string PackageDownloaderLib::getCatalogJson() {
    impl_->ensureMetadata();
    const auto all = impl_->registry.listAll();
    const auto reads = impl_->prefetchIndexes(catalogRepos(all));
    const std::string storageNetwork = impl_->readStorageNetwork();
    json out = json::array();
    // Merge per configured repository, not across all of them: two repos
    // publishing the same package name are two separate offerings the user
    // chose to trust separately, and the UI already renders them as separate
    // sections. Only a repository and the catalogs IT includes merge.
    for (const auto& r : all) {
        if (r.isDerived) continue;
        if (!r.enabled) continue;
        if (!r.resolveError.empty()) continue;
        for (auto& e : impl_->catalogForRoot(r, all, nullptr, storageNetwork, &reads))
            out.push_back(std::move(e));
    }
    return out.dump();
}

std::string PackageDownloaderLib::getCatalogForRepoJson(const std::string& urlOrName) {
    // Resolve metadata first: name and indexUrl both come from the repo's
    // logos-repo.json, so a lookup before this can't match by name and
    // hands back a copy with no indexUrl to fetch.
    impl_->ensureMetadata();
    auto repo = impl_->registry.findByUrlOrName(urlOrName);
    if (!repo) return "[]";
    // Same synthesised shape as getCatalogJson, scoped to one repo —
    // callers (CLI `--repo`, the UI, the C API) get repositoryUrl,
    // date-sorted versions, and the package-level header fields, not the
    // raw index `packages[]`.
    //
    // Naming a CONFIGURED repository scopes to everything it offers, its
    // includes among them: that is what the user added. Naming an INCLUDED
    // catalog scopes to that catalog's own slice, which is how you ask where
    // a package actually came from.
    const std::string storageNetwork = impl_->readStorageNetwork();
    if (!repo->isDerived) {
        const auto all = impl_->registry.listAll();
        std::vector<Repository> scope{*repo};
        for (const auto& d : all) {
            if (d.isDerived && d.rootUrl == repo->url && d.resolveError.empty())
                scope.push_back(d);
        }
        const auto reads = impl_->prefetchIndexes(scope);
        return impl_->catalogForRoot(*repo, all, nullptr, storageNetwork, &reads).dump();
    }
    json out = json::array();
    impl_->appendCatalogEntries(*repo, *repo, impl_->fetchIndex(*repo), storageNetwork, out);
    return impl_->mergeCatalogEntries(out, nullptr).dump();
}

std::string PackageDownloaderLib::refreshCatalogs() {
    // What callers could see before, to tell whether the reload changed it.
    const json reposBefore = repositoriesJson(impl_->registry);
    std::unordered_map<std::string, std::string> indexesBefore;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        indexesBefore = impl_->indexJsonByRepoUrl;
    }

    // Explicit reload: force the metadata refresh now and mark it done
    // so the next ensureMetadata() doesn't redundantly refresh again.
    std::string out = impl_->registry.refresh();

    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        impl_->clearCaches();
        impl_->metadataResolved = true;
    }

    // Then re-fetch the indexes themselves. refresh() above resolves only
    // logos-repo.json, so a catalog whose index.json was unreachable still
    // reported success here while every later browse quietly returned
    // nothing. All at once; the results are this call's own. Not holding
    // mu: fetchIndex takes it.
    const auto all = impl_->registry.listAll();
    const auto reads = impl_->prefetchIndexes(catalogRepos(all));
    for (const auto& r : all) {
        if (!r.enabled || !r.resolveError.empty()) continue;
        std::string err;
        if (impl_->indexFor(r, &reads, &err).empty()) {
            out += r.url;
            if (r.isDerived) out += " (included via " + r.viaUrl + ")";
            out += ": " + (err.empty() ? "index unavailable" : err) + "\n";
        }
    }

    bool changed = repositoriesJson(impl_->registry) != reposBefore;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        changed = changed || impl_->indexJsonByRepoUrl != indexesBefore;
    }
    if (changed) ++impl_->catalogRevision;

    // Collision warnings only exist once the merge has actually run, so do
    // one pass over the built catalog. The indexes are cached by now, so this
    // costs no network. Reporting them here is the point: a shadowed version
    // is invisible in the catalog itself, and "this include contributed
    // nothing" must not look the same as "this include worked".
    std::vector<std::string> warnings;
    for (const auto& r : all) {
        if (r.isDerived || !r.enabled || !r.resolveError.empty()) continue;
        impl_->catalogForRoot(r, all, &warnings, {}, &reads);
    }
    for (const auto& w : warnings) out += w + "\n";
    return out;
}

namespace {

// Find a version entry within a package by version+rootHash, among those that
// can be `packageName`'s (releaseNamesPackage()). Returns nullptr if no
// candidate matches.
const json* pickVersion(const json& pkg,
                        const std::string& packageName,
                        const std::string& version,
                        const std::string& rootHash) {
    if (!pkg.is_object() || !pkg.contains("versions") || !pkg["versions"].is_array())
        return nullptr;
    const json* best = nullptr;
    std::string bestVer;
    std::string bestDate;
    for (const auto& v : pkg["versions"]) {
        // Skip null/array/scalar entries — value() on a non-object throws
        // type_error 306. The catalog may have been generated by an older
        // index-builder that wrote partial entries; better to skip than crash.
        if (!v.is_object()) continue;
        if (!releaseNamesPackage(v, packageName)) continue;
        std::string vVer  = objOrEmpty(v, "manifest").value("version", "");
        std::string vHash = v.value("rootHash", "");
        std::string vDate = v.value("releasedAt", "");
        if (!version.empty() && vVer != version) continue;
        if (!rootHash.empty() && vHash != rootHash) continue;
        // "Newest" = highest SemVer precedence, with releasedAt only breaking
        // ties (see PackageDownloaderLib::outranks). This path picks the version
        // when the caller pins none (version=""), so it must use the same rule
        // as findBest and the catalog sort — otherwise downloadPackage(...,"")
        // would still prefer a later-published LOWER version.
        if (!best || PackageDownloaderLib::outranks(vVer, vDate, bestVer, bestDate)) {
            best = &v;
            bestVer = vVer;
            bestDate = vDate;
        }
    }
    return best;
}

} // namespace

namespace {

// Verify that a freshly-downloaded `.lgx` is structurally sound AND is
// the artifact the catalog advertised.
//
// Two layers:
//  1. Structural — lgx_verify confirms the file is a well-formed .lgx
//     whose internal content hashes are self-consistent. Catches a
//     truncated / corrupt download (or a non-.lgx file served at the
//     URL) before it ever reaches the installer. Runs unconditionally.
//  2. Index→file binding — the index.json comes from one host, the
//     .lgx `url` from another; nothing otherwise stops a swapped file
//     (a downgrade attack, or a different-but-also-signed sibling
//     package). We bind them three ways:
//       * rootHash  — the catalog pins a version's `rootHash`; the
//                     .lgx's own manifest carries the same value under
//                     `hashes.root` (lgx recomputes the Merkle tree on
//                     every content change and records it in the
//                     manifest). A plain string compare of the two
//                     binds the download to the advertised content —
//                     no recomputation here.
//       * manifest  — name / version / main / dependencies / type must
//                     match the manifest the catalog embedded.
//       * signer    — if the catalog advertised a signer DID, the file
//                     must be signed by the SAME DID.
//
// And whatever the index said, the file must be `packageName`: it
// installs under its manifest's name.
//
// Ed25519 trust (is the signer in our keyring) stays package_manager's
// job at install time — here we only confirm the file is what the
// index said it would be.
//
// `indexEntry` is the catalog version entry — `{ manifest, signature,
// rootHash, url, ... }`.
//
// Returns true (accept) on a match, or when the index carried nothing
// to compare a given facet against (legacy rows with `manifest: null`
// / no `rootHash` — we can't verify what wasn't advertised). Returns
// false (reject) on a real mismatch, with `errMsg` set.
bool verifyDownloadAgainstIndex(const std::string& lgxPath,
                                const json& indexEntry,
                                const std::string& packageName,
                                std::string& errMsg) {
    // ── 1. Structural soundness ──────────────────────────────────────
    {
        lgx_verify_result_t vr = lgx_verify(lgxPath.c_str());
        const bool ok = vr.valid;
        std::string firstErr;
        if (!ok && vr.errors && vr.errors[0])
            firstErr = vr.errors[0];
        lgx_free_verify_result(vr);
        if (!ok) {
            errMsg = "downloaded file failed .lgx structure verification"
                   + (firstErr.empty() ? std::string()
                                       : (": " + firstErr));
            return false;
        }
    }

    // Load the package + read its manifest once — both binding checks
    // below come straight out of it.
    lgx_package_t pkg = lgx_load(lgxPath.c_str());
    if (!pkg) {
        errMsg = "downloaded file is not a readable .lgx package";
        return false;
    }
    const char* mraw = lgx_get_manifest_json(pkg);
    std::string fileManifestStr = mraw ? mraw : "";
    lgx_free_package(pkg);

    json fileManifest;
    try { fileManifest = json::parse(fileManifestStr); }
    catch (...) {
        errMsg = "downloaded package has an unparseable manifest";
        return false;
    }

    // ── 1b. The package asked for ───────────────────────────────────
    // It installs under its manifest's name, which nothing below binds when
    // the index row has no manifest to compare with.
    const json fileName = fileManifest.is_object() && fileManifest.contains("name")
        ? fileManifest.at("name") : json();
    if (fileName != json(packageName)) {
        errMsg = "downloaded package is not " + packageName
               + " (its manifest names " + (fileName.is_string() ? fileName.get<std::string>() : "none")
               + ")";
        return false;
    }

    // ── 2a. rootHash binding ─────────────────────────────────────────
    // The catalog pins a version's `rootHash`; the .lgx's manifest
    // records the same Merkle tree under `hashes`, with `hashes.root`
    // the content root. A plain string compare binds the download to
    // the advertised content — no recomputation. (lgx_verify above
    // already confirmed the manifest's recorded hashes are consistent
    // with the actual archive content, so a manifest-stated root we
    // can trust as the file's real root.)
    const std::string advRootHash = indexEntry.value("rootHash", "");
    if (!advRootHash.empty()) {
        const std::string fileRootHash =
            objOrEmpty(fileManifest, "hashes").value("root", "");
        if (fileRootHash != advRootHash) {
            errMsg = "downloaded package content hash does not match the "
                     "catalog (expected " + advRootHash + ", got "
                   + (fileRootHash.empty() ? "none" : fileRootHash) + ")";
            return false;
        }
    }

    // ── 2b. Manifest binding ─────────────────────────────────────────
    // Skipped when the index row has no manifest (the `manifest: null`
    // rows objOrEmpty was written for).
    const json& advertised = objOrEmpty(indexEntry, "manifest");
    if (!advertised.empty()) {
        // Compare the security-relevant fields rather than requiring
        // whole-manifest byte-equality: the index builder may
        // normalise the manifest copy it embeds (key order, an added
        // display-only field), and a benign cosmetic difference
        // shouldn't block an install. These are the fields an
        // index→file swap would have to alter to be an actual attack:
        //   name / version — identity
        //   main           — variant→entrypoint map (the code that loads)
        //   dependencies   — the transitive surface
        // `type` is included too — cheap, and a ui_qml/core swap is
        // load-path-relevant.
        static const char* kFields[] = {
            "name", "version", "main", "dependencies", "type"};
        for (const char* f : kFields) {
            const json a = advertised.contains(f)   ? advertised.at(f)   : json();
            const json b = fileManifest.contains(f) ? fileManifest.at(f) : json();
            if (a != b) {
                errMsg = std::string("downloaded package field '") + f
                       + "' does not match the catalog entry";
                return false;
            }
        }
    }

    // ── 2c. Signer binding ───────────────────────────────────────────
    // When the index advertised a signer DID, the file must be signed
    // by the SAME DID — and the signature must actually VERIFY.
    //
    // `signature_valid`, not `is_signed`, and never `signer_did` on its
    // own. logos-package populates signer_did straight out of
    // manifest.sig BEFORE it runs the Ed25519 check
    // (Package::verifySignature sets info.signer_did, then may return
    // early on a bad DID, a malformed signature, or a failed verify),
    // so signer_did is a CLAIM the package makes about itself until
    // that check passes. This block used to read only is_signed and
    // signer_did, so a substituted package carrying a hand-written
    // manifest.sig that merely NAMED the advertised DID satisfied the
    // binding: an attacker did not need the key, only the DID string,
    // which the catalog publishes.
    //
    // Verifying here does NOT make this an authorization check — no
    // keyring is consulted and none should be; the trust-anchor gate in
    // logos-package-manager owns that. All this asks is whether the
    // bytes we downloaded really are the ones the advertised publisher
    // signed, which is the only reading under which "binds index→file"
    // is true at all.
    const json& advSig = objOrEmpty(indexEntry, "signature");
    if (!advSig.empty()) {
        const std::string advDid = advSig.value("did", "");
        if (!advDid.empty()) {
            lgx_signature_info_t info =
                lgx_verify_signature(lgxPath.c_str(), nullptr);
            const bool fileSigned = info.is_signed;
            const bool fileSigValid = info.signature_valid;
            const std::string fileDid =
                info.signer_did ? info.signer_did : "";
            lgx_free_signature_info(info);
            if (!PackageDownloaderLib::downloadedSignerBinds(
                    fileSigned, fileSigValid, fileDid, advDid)) {
                errMsg = "downloaded package signer does not match the "
                         "catalog (expected " + advDid;
                // Name WHICH of the three it was: "expected X" alone
                // reads as a DID mismatch, and sends whoever hits the
                // forged case looking for the wrong problem entirely.
                if (!fileSigned)
                    errMsg += ", file is unsigned)";
                else if (!fileSigValid)
                    errMsg += ", file claims " + (fileDid.empty() ? std::string("no DID") : fileDid)
                            + " but its signature does not verify)";
                else
                    errMsg += ", got " + fileDid + ")";
                return false;
            }
        }
    }

    return true;
}

// Private staging directory used when the caller names no outputDir.
//
// The published filename is derived from the package and version, so in the
// shared temp root two accounts on one host race for a single path. The
// loser cannot overwrite a 0644 file it does not own and, because the temp
// root is sticky, cannot rename over or unlink it either -- wedging that
// package for that user permanently. A per-uid directory removes the shared
// name entirely; it is created 0700 and rejected unless we own it, so it
// cannot be squatted by another account either.
std::string stagingDir(std::string& err) {
    std::error_code ec;
    const fs::path tmp = fs::temp_directory_path(ec);
    if (ec || tmp.empty()) {
        err = "no usable temporary directory" +
              (ec ? ": " + ec.message() : std::string());
        return {};
    }
#ifdef _WIN32
    // Each account already gets its own %TEMP%, so there is nothing to key on.
    const fs::path dir = tmp / "lgpd";
    fs::create_directories(dir, ec);
    if (ec) {
        err = "cannot create " + dir.string() + ": " + ec.message();
        return {};
    }
#else
    const fs::path dir =
        tmp / ("lgpd-" + std::to_string(static_cast<unsigned long>(::geteuid())));
    if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) {
        err = "cannot create " + dir.string() + ": " + std::strerror(errno);
        return {};
    }
    // lstat, not stat: a symlink planted at this path must not be followed.
    struct stat st {};
    if (::lstat(dir.c_str(), &st) != 0) {
        err = "cannot stat " + dir.string() + ": " + std::strerror(errno);
        return {};
    }
    if (!S_ISDIR(st.st_mode) || st.st_uid != ::geteuid() ||
        (st.st_mode & (S_IWGRP | S_IWOTH))) {
        err = dir.string() + " is not a private directory owned by this user; "
              "remove it or set TMPDIR";
        return {};
    }
#endif
    return dir.string();
}

// Versions a package actually offers, for the "you asked for X" message.
std::string offeredVersions(const json& pkg) {
    std::vector<std::string> vs;
    if (pkg.contains("versions") && pkg["versions"].is_array()) {
        for (const auto& v : pkg["versions"]) {
            if (!v.is_object()) continue;
            const std::string s = objOrEmpty(v, "manifest").value("version", "");
            if (!s.empty() && std::find(vs.begin(), vs.end(), s) == vs.end())
                vs.push_back(s);
        }
    }
    if (vs.empty()) return "none";
    std::string out;
    for (size_t i = 0; i < vs.size() && i < 12; ++i) {
        if (i) out += ", ";
        out += vs[i];
    }
    if (vs.size() > 12) out += ", ...";
    return out;
}

} // namespace

std::string PackageDownloaderLib::downloadPackage(const std::string& repoUrlOrName,
                                                  const std::string& packageName,
                                                  std::string& errorMessage,
                                                  const std::string& version,
                                                  const std::string& rootHash,
                                                  const std::string& outputDir,
                                                  const ProgressFn& onProgress,
                                                  std::string* source) {
    return downloadPackage(repoUrlOrName, packageName, errorMessage, version,
                           rootHash, outputDir, onProgress, source, CancelFn{});
}

std::string PackageDownloaderLib::downloadPackage(const std::string& repoUrlOrName,
                                                  const std::string& packageName,
                                                  std::string& errorMessage,
                                                  const std::string& version,
                                                  const std::string& rootHash,
                                                  const std::string& outputDir,
                                                  const ProgressFn& onProgress,
                                                  std::string* source,
                                                  const CancelFn& isCancelled,
                                                  const TransportFn& onTransport) {

    // Clear any previous error message before starting a new download attempt.
    errorMessage.clear();

    auto cancelled = [&](const std::string& pendingFile) {
        if (!cancellationRequested(isCancelled)) return false;
        if (!pendingFile.empty()) {
            std::error_code ec;
            fs::remove(pendingFile, ec);
        }
        errorMessage = "download cancelled";
        return true;
    };

    if (cancelled("")) return {};

    impl_->ensureMetadata();
    if (cancelled("")) return {};

    // Build the list of repos to consider. Included catalogs are candidates
    // too — a package the catalog LISTS has to be a package it can serve, or
    // browse and install disagree.
    const auto allRepos = impl_->registry.listAll();
    std::vector<Repository> candidates;
    if (repoUrlOrName.empty()) {
        for (const auto& r : allRepos) {
            if (r.enabled && r.resolveError.empty()) candidates.push_back(r);
        }
        if (candidates.empty()) {
            errorMessage = "no enabled repository resolved successfully; "
                           "see `catalog ls` for per-repository errors";
            return {};
        }
    } else {
        auto r = impl_->registry.findByUrlOrName(repoUrlOrName);

        if (!r) {
            errorMessage = "no such repository: " + repoUrlOrName;
            return {};
        }

        candidates.push_back(*r);
        // Scoping to a configured repository scopes to what it OFFERS, which
        // includes the catalogs it draws from. Scoping to an included catalog
        // by its own name stays on that one.
        if (!r->isDerived) {
            for (const auto& d : allRepos) {
                if (d.isDerived && d.rootUrl == r->url && d.resolveError.empty())
                    candidates.push_back(d);
            }
        }
    }

    // Why each candidate could not serve the package. Collected rather than
    // overwritten so a readable-but-empty repo cannot hide an unreachable one.
    std::vector<std::string> notes;
    bool sawPackage = false;
    bool readAnyIndex = false;

    // Narrows the releases below the way an include filter does, and takes
    // the other transport out once one is picked.
    const DownloadSource downloadSource = impl_->registry.downloadSource();
    bool sourceExcluded = false;

    // Choosing is a pass of its own, ranked across EVERY candidate rather than
    // stopping at the first one that can serve the name.
    //
    // A repository's listing now merges versions contributed by the catalogs it
    // includes, and `versions[0]` there is the release the user was shown. A
    // first-match-wins scan handed them a different one: with an older copy in
    // the including catalog and a newer one in an included catalog, `list` said
    // 1.2.0 and `download` fetched 1.0.0. Browse and install have to name the
    // same release.
    //
    // `outranks` is the comparator the catalog sort and the dependency resolver
    // already use, so all three agree. Candidate order breaks an exact tie,
    // which preserves the merge's "the local copy wins" rule — the configured
    // repository is first in `candidates`.
    const Repository* pickedRepo = nullptr;
    json pickedVersion;
    std::string pickedVersionStr;
    std::string pickedDate;

    // Every candidate's index at once; the loop below reads the results.
    const auto reads = impl_->prefetchIndexes(candidates);
    if (cancelled("")) return {};

    for (const auto& repo : candidates) {
        if (cancelled("")) return {};
        std::string fetchErr;
        std::string body = impl_->indexFor(repo, &reads, &fetchErr);
        if (cancelled("")) return {};
        if (body.empty()) {
            notes.push_back(repo.url + ": " +
                            (fetchErr.empty() ? "index unavailable" : fetchErr));
            continue;
        }
        json idx;
        try { idx = json::parse(body); }
        catch (const json::exception& e) {
            notes.push_back(repo.url + ": index is not valid JSON: " + e.what());
            continue;
        }
        if (!idx.is_object() || !idx.contains("packages") || !idx["packages"].is_array()) {
            notes.push_back(repo.url + ": index has no 'packages' array");
            continue;
        }
        readAnyIndex = true;
        for (const auto& pkg : idx["packages"]) {
            if (!pkg.is_object() || pkg.value("name", "") != packageName) continue;
            // An include narrows what its catalog offers. Without this, a
            // version the filter excluded is invisible in `list` yet still
            // installable by name — the pin would be advice, not a rule.
            json filtered;
            const json* candidate = &pkg;
            if (!repo.allPackages) {
                const auto sels = Impl::selectorsFor(repo, packageName);
                if (sels.empty()) continue;
                filtered = pkg;
                json keep = json::array();
                for (const auto& v : pkg.value("versions", json::array())) {
                    if (v.is_object() && Impl::versionAccepted(sels, v)) keep.push_back(v);
                }
                if (keep.empty()) {
                    notes.push_back(repo.url + ": " + packageName +
                                    " is included here, but no version it offers"
                                    " passes the include's filter");
                    continue;
                }
                filtered["versions"] = std::move(keep);
                candidate = &filtered;
            }
            sawPackage = true;
            // A release the download source cannot serve is listed as not
            // available, so it is never picked either.
            json served;
            if (downloadSource != DownloadSource::Any) {
                served = *candidate;
                json keep = json::array();
                for (const auto& r : candidate->value("versions", json::array())) {
                    if (r.is_object() && sourceUnavailableReason(downloadSource, sourcesOf(r)).empty())
                        keep.push_back(r);
                }
                served["versions"] = std::move(keep);
            }
            const json& pickable = downloadSource == DownloadSource::Any ? *candidate : served;
            const json* v = pickVersion(pickable, packageName, version, rootHash);
            if ((!v || !v->is_object()) && &pickable != candidate) {
                // Say why a release that exists was not picked.
                const json* unserved = pickVersion(*candidate, packageName, version, rootHash);
                if (unserved && unserved->is_object()) {
                    sourceExcluded = true;
                    notes.push_back(repo.url + ": " + packageName + " " +
                                    objOrEmpty(*unserved, "manifest").value("version", "") +
                                    ": " + sourceUnavailableReason(downloadSource, sourcesOf(*unserved)));
                    continue;
                }
            }
            if (!v || !v->is_object()) {
                notes.push_back(repo.url + ": no release of " + packageName +
                                " matches" +
                                (version.empty() ? "" : " version " + version) +
                                (rootHash.empty() ? "" : " rootHash " + rootHash) +
                                " (offers: " + offeredVersions(*candidate) + ")");
                continue;
            }
            const std::string candVersion =
                objOrEmpty(*v, "manifest").value("version", "");
            const std::string candDate = v->value("releasedAt", "");
            if (!pickedRepo || outranks(candVersion, candDate,
                                        pickedVersionStr, pickedDate)) {
                pickedRepo = &repo;
                // Copied, not aliased. `idx` is local to this iteration and
                // `candidate` may point into the `filtered` copy, which dies
                // with it — the same lifetime bug findBest documents below.
                pickedVersion    = *v;
                pickedVersionStr = candVersion;
                pickedDate       = candDate;
            }
        }
    }

    if (pickedRepo) {
        const Repository& repo = *pickedRepo;
        const json* v = &pickedVersion;
        const std::string url = v->value("url", "");

        std::shared_ptr<Fetcher> storageFetcher;
        std::shared_ptr<Fetcher> httpsFetcher;
        {
            std::lock_guard<std::mutex> lock(impl_->mu);
            storageFetcher = impl_->storageFetcher;
            httpsFetcher = impl_->fetcher;
        }

        std::string storageUrl;
        // Fallback on `url` if `urls` doesn't exist or is empty.
        std::string httpsUrl = url;
        for (const auto& u : v->value("urls", json::array())) {
            if (!u.is_string()) {
                // Just being defensive here, this should never happen.
                // The index builder should write only strings into the urls array.
                continue;
            }

            // urls is not guaranteed to be in any particular order,
            // so each fetcher takes the urls it can handle and the
            // others are ignored.
            const std::string candidate = u.get<std::string>();
            if (storageFetcher && storageFetcher->canHandle(candidate)) {
                storageUrl = candidate;
            } else if (httpsFetcher->canHandle(candidate)) {
                httpsUrl = candidate;
            }
        }

        if (downloadSource == DownloadSource::Http) storageUrl.clear();
        if (downloadSource == DownloadSource::Logos) httpsUrl.clear();

        if (downloadSource == DownloadSource::Logos && storageUrl.empty()) {
            // The release is on Logos Storage, but no node here can fetch it.
            errorMessage = packageName + " is on Logos Storage, but the storage node "
                           "cannot fetch it: it is not running, or runs on another "
                           "network (download source: logos, so HTTP is not tried)";
            return {};
        }

        if (storageUrl.empty() && httpsUrl.empty()) {
            // Ranking already considered every candidate; there is no next
            // repository to fall through to.
            errorMessage = packageName + " has no download url for the selected "
                           "release in " + repo.url;
            return {};
        }
        // Derive destination path.
        std::string destDir = outputDir;
        if (destDir.empty()) {
            // stagingDir() honours TMPDIR/TMP/TEMP via
            // temp_directory_path(), then isolates us inside it.
            std::string dirErr;
            destDir = stagingDir(dirErr);
            if (destDir.empty()) {
                errorMessage = dirErr;
                return {};
            }
        }
        const std::string packageVersion = objOrEmpty(*v, "manifest").value("version", "");
        std::string filename = packageName + "-" + packageVersion + ".lgx";
        std::string dest = (fs::path(destDir) / filename).string();

        // Use a random suffix to avoid collisions.
        // This is rare: the filename contains the version.
        // Download the same version twice in parallel is not common.
        std::random_device rd;
        std::ostringstream suffix;

        // Example: 3f9a2c1b.
        suffix << std::hex << rd();

        const std::string pendingBase =
            (fs::path(destDir) / (filename + "." + suffix.str())).string();

        // Define a pending file for each transport for potential
        // concurrent downloads.
        const std::string storagePending = pendingBase + ".logos";
        const std::string httpsPending   = pendingBase + ".https";

        std::string pendingFile = httpsPending;

        // Known before any byte moves, and still right for a chunked
        // response where curl reports dltotal == 0 throughout. It is also
        // the ONLY denominator a transport with no Content-Length can
        // offer, so it is resolved once here rather than per transport.
        const std::uint64_t advertisedSize = v->value("size", std::uint64_t{0});
        // Rate-limit at the source, not in each caller.
        ProgressThrottle throttle;

        // Built once and shared by every transport that may fetch this
        // package. PASS THIS TO EACH ONE: the two-argument getToFile
        // reports nothing (see Fetcher's progress overload), so a
        // transport wired up with it goes silently progress-less — the
        // bar simply never moves, with no error to notice.
        const ProgressFn progressSink =
            onProgress ? ProgressFn([&](std::uint64_t received,
                                        std::uint64_t total) {
                             const std::uint64_t denom =
                                 total ? total : advertisedSize;
                             if (!throttle.shouldEmit(received, denom, monotonicNowMs()))
                                 return;
                             // Guarded here too, so the "a bad sink never
                             // fails a good download" guarantee holds for
                             // any Fetcher, not just the libcurl one whose
                             // trampoline also catches.
                             try {
                                 onProgress(received, denom);
                             } catch (...) {
                             }
                         })
                       : ProgressFn{};

        bool downloaded = false;
        std::string sourceUrl = httpsUrl;

        // Keep Storage error for error reporting when
        // https fails.
        std::string storageError;

        // Says which transport the bytes that follow come from.
        auto beginAttempt = [&](const char* transport) {
            if (onTransport) {
                try {
                    onTransport(transport);
                } catch (...) {
                }
            }
            if (progressSink) progressSink(0, advertisedSize);
        };

        if (cancelled("")) return {};
        if (!storageUrl.empty()) {
            beginAttempt("logos");
            const FetchResult storageFetched =
                storageFetcher->getToFile(storageUrl, storagePending, progressSink);
            downloaded = storageFetched.ok;

            if (!downloaded) {
                storageError = storageFetched.error;
                std::error_code rmEc;
                fs::remove(storagePending, rmEc);
            } else {
                sourceUrl = storageUrl;
                pendingFile = storagePending;
            }
            if (cancelled(storagePending)) return {};
        }

        if (!downloaded && httpsUrl.empty()) {
            // Logos only: a failed storage download has no HTTP fallback.
            errorMessage = "storage download of " + packageName + " from " + storageUrl
                         + " failed: " + storageError
                         + " (download source: logos, so HTTP is not tried)";
            return {};
        }

        if (!downloaded) {
            if (cancelled("")) return {};
            throttle.reset();
            beginAttempt("http");

            // Keep the established virtual call for clients without a token:
            // an already-compiled custom Fetcher may not have the new slot.
            const FetchResult fetched = isCancelled
                ? httpsFetcher->getToFile(httpsUrl, httpsPending, progressSink, isCancelled)
                : httpsFetcher->getToFile(httpsUrl, httpsPending, progressSink);

            if (cancelled(httpsPending)) return {};

            if (!fetched.ok) {
                std::error_code rmEc;
                fs::remove(httpsPending, rmEc);
                errorMessage = "https download of " + packageName + " from "
                             + httpsUrl + " failed: " + fetched.error;

                if (!storageError.empty()) {
                    errorMessage += "; storage " + storageUrl + " failed: " + storageError;
                }

                return {};
            }
        }

        if (cancelled(pendingFile)) return {};

        if (source) {
            *source = sourceUrl;
        }

        // Super defensive here: check destination file existence
        if (!fs::exists(pendingFile)) {
            errorMessage = "download of " + packageName + " from " + sourceUrl
                         + " failed: file not found after download";
            return {};
        }

        // Bind the downloaded artifact to what the index advertised
        // — manifest fields + signer DID. The .lgx `url` and the
        // `index.json` come from independent hosts; without this a
        // swapped file (downgrade attack, sibling package) would
        // sail through to install. Deep integrity + Ed25519 trust
        // stay package_manager's job at install time; this is only
        // the index→file binding. On mismatch we delete the bad
        // artifact and fail the download.
        {
            std::string verr;
            if (!verifyDownloadAgainstIndex(pendingFile, *v, packageName, verr)) {
                std::error_code rmEc;
                fs::remove(pendingFile, rmEc);
                errorMessage = "rejected " + packageName + " from " + sourceUrl
                             + ": " + verr;
                return {};
            }
        }

        if (cancelled(pendingFile)) return {};

        std::error_code mvEc;
        fs::rename(pendingFile, dest, mvEc);

        if (mvEc) {
            std::error_code rmEc;
            fs::remove(pendingFile, rmEc);
            errorMessage = "cannot publish " + packageName + " to " + dest
                         + ": " + mvEc.message();
            return {};
        }
        return dest;
    }

    if (errorMessage.empty()) {
        if (sourceExcluded)
            errorMessage = "no release of " + packageName +
                           " is available with the download source " +
                           downloadSourceName(downloadSource);
        else if (sawPackage)
            errorMessage = "no release of " + packageName +
                           " matched the requested pin";
        else if (!readAnyIndex)
            // Saying "nobody advertises it" when we never read an index sends
            // the reader after the wrong problem.
            errorMessage = "could not read any repository index while looking "
                           "for " + packageName;
        else
            errorMessage = "no repository advertises " + packageName +
                           (version.empty() ? "" : " " + version);
        for (const auto& n : notes) errorMessage += "\n  " + n;
    }
    return {};
}

namespace {

// Parse one manifest dependency entry — accepts a JSON string or object.
struct ParsedDep {
    std::string name;
    std::optional<std::string> versionRange;
    std::optional<std::string> signer;
    // Optional source-repo scope. When set, findBest only considers
    // packages from this repository URL — so callers that already know
    // exactly which repo entry they want (the package_manager_ui's
    // per-row install / upgrade path, scoped to the row the user
    // clicked) can pin it. Manifest-declared transitive deps don't set
    // this; they fall through to the cross-repo "best" pick.
    std::optional<std::string> repositoryUrl;
    std::optional<std::string> rootHash;
    // Set on a selected optional's request: if it no longer resolves, the
    // required plan proceeds without it.
    bool optional = false;
};

// A dependency's `signer` field DISAMBIGUATES among same-named candidates: "of
// the several packages called `bm` in the merged catalog, I mean the one this
// identity published". IT IS NOT AN AUTHORIZATION. Matching a pin does not make
// a package installable; that is the install-time TRUST-ANCHOR POLICY in
// logos-package-manager, which refuses a package no ACTIVE anchor validates.
// Both checks are needed and they are not the same check — a bare identifier in
// a manifest or a catalog entry establishes no trust anchor, so nothing this
// function accepts may ever be read as permission to install.
//
// A did:jwk that is syntactically well-formed, matched against a catalog row,
// and freely chosen by whoever wrote the manifest. That is all it is.
bool isValidDidJwk(const std::string& s) {
    // Same predicate as logos-package's Manifest::validate (src/core/manifest.cpp:29),
    // which is what `lgx verify` enforces on a package's own manifest. It is
    // duplicated rather than shared because logos-package does not export it —
    // one spec, two implementations; keep them in step.
    static const std::regex re("^did:jwk:[A-Za-z0-9_-]+$");
    return std::regex_match(s, re);
}

bool parseDep(const json& j, ParsedDep& out, std::string& err) {
    if (j.is_string()) { out.name = j.get<std::string>(); return true; }
    if (!j.is_object()) { err = "dependency entry must be string or object"; return false; }
    if (!j.contains("name") || !j["name"].is_string()) {
        err = "dependency object missing 'name'"; return false;
    }
    out.name = j["name"].get<std::string>();
    if (j.contains("version") && j["version"].is_string())
        out.versionRange = j["version"].get<std::string>();

    // `signer` — REGRESSION (B1). This used to read
    //
    //     if (j.contains("signer") && j["signer"].is_string())
    //         out.signer = j["signer"].get<std::string>();
    //
    // so `"signer": ""` parsed clean with the option ENGAGED holding "".
    // findBest then compared that against each candidate's `signature.did`,
    // and an UNSIGNED row yields "" — so the pin matched exactly the rows with
    // NO signature and skipped every signed one. Against a catalog holding
    // bm 2.0.0 (signed) and bm 1.0.0 (unsigned), `{"name":"bm","signer":""}`
    // resolved to the unsigned, OLDER 1.0.0, with no error. A signer pin must
    // select AMONG candidates; it must never be a route TO the unsigned ones.
    //
    // And a non-string or null `signer` fell through the `is_string()` guard
    // and left the dep UNPINNED — a declared constraint silently widened to
    // "anything", which is the one outcome a pin exists to prevent.
    //
    // THE RULE, for this field: absent means unpinned; PRESENT means it must be
    // a syntactically valid did:jwk. Null, "", a non-string and a malformed DID
    // are all hard errors. There is no shape of this key that quietly widens
    // the candidate set, and none that narrows it onto the unsigned rows.
    //
    // Nothing upstream would catch it either: `lgx verify` runs
    // Manifest::validate on a package's own manifest, but this resolver reads
    // catalog-EMBEDDED manifests and a caller-supplied top-level array, and
    // validates neither. This is the only gate on both paths.
    if (j.contains("signer")) {
        if (!j["signer"].is_string()) {
            err = "dependency '" + out.name + "' has a non-string 'signer' — omit the "
                  "field to leave the signer unpinned";
            return false;
        }
        const std::string signer = j["signer"].get<std::string>();
        if (signer.empty()) {
            err = "dependency '" + out.name + "' declares an empty 'signer' — omit the "
                  "field to leave the signer unpinned; an empty pin is not 'no pin', "
                  "it selects the releases that carry no signature";
            return false;
        }
        if (!isValidDidJwk(signer)) {
            err = "dependency '" + out.name + "' declares a malformed 'signer' DID '"
                + signer + "' — expected did:jwk:<base64url>";
            return false;
        }
        out.signer = signer;
    }

    if (j.contains("repositoryUrl") && j["repositoryUrl"].is_string())
        out.repositoryUrl = j["repositoryUrl"].get<std::string>();
    if (j.contains("rootHash") && j["rootHash"].is_string() && !j["rootHash"].get<std::string>().empty())
        out.rootHash = j["rootHash"].get<std::string>();
    if (j.contains("optional") && j["optional"].is_boolean())
        out.optional = j["optional"].get<bool>();
    return true;
}

} // namespace

std::string PackageDownloaderLib::resolveDependenciesJson(const std::string& dependenciesJson,
                                                          const std::string& installedPackagesJson) {
    impl_->ensureMetadata();
    json input;
    try { input = json::parse(dependenciesJson); }
    catch (...) { return R"([{"error":"invalid JSON input"}])"; }
    if (!input.is_array())
        return R"([{"error":"input must be a JSON array"}])";

    // Fetch full merged catalog once.
    std::string catBody = getCatalogJson();
    json cat;
    try { cat = json::parse(catBody); } catch (...) { cat = json::array(); }

    // Installed-packages index, name → version. Used to short-circuit
    // transitive deps whose range is already satisfied by what's on
    // disk. Empty / unparseable installedPackagesJson disables the
    // optimisation — the resolver then picks every transitive from the
    // catalog (pre-installed-aware behaviour).
    std::unordered_map<std::string, std::string> installedByName;
    std::unordered_map<std::string, std::string> installedHashByName;
    if (!installedPackagesJson.empty()) {
        try {
            json inst = json::parse(installedPackagesJson);
            if (inst.is_array()) {
                for (const auto& e : inst) {
                    if (!e.is_object()) continue;
                    const std::string n = e.value("name", "");
                    const std::string v = e.value("version", "");
                    if (!n.empty() && !v.empty()) installedByName[n] = v;
                    if (!n.empty()) installedHashByName[n] = e.value("rootHash", "");
                }
            }
        } catch (...) { /* silent — best effort */ }
    }

    json out = json::array();
    std::unordered_map<std::string, bool> seen; // name|version|hash
    // Names resolved from an explicit top-level input, and the version chosen
    // for each. A top-level pin is authoritative: the same module must not then
    // be re-resolved to a *different* (newest) version when it also turns up as
    // a transitive dependency of another top-level input. See the transitive
    // guard below.
    std::unordered_map<std::string, std::string> topLevelChosen; // name -> version

    // Lookup helper: find best candidate across repos.
    const DownloadSource downloadSource = impl_->registry.downloadSource();

    auto findBest = [&](const ParsedDep& dep, json& chosen, std::string& chosenRepo, std::string& errMsg) -> bool {
        // Set when a release matched but the download source cannot serve it.
        bool sourceExcluded = false;
        // Hold the best candidate as an owned value, NOT a pointer.
        //
        // The previous `const json* bestVer = &v` aliased an element of
        // the per-package `versions` sequence. With the ternary below,
        // `versions` is a *temporary copy* whose lifetime ends with the
        // enclosing `for (pkg : cat)` iteration. When the same package
        // name appears in more than one repository (e.g. the official
        // repo plus a user fork both publishing `wallet_module`), the
        // best candidate is found in repo A, the loop advances to
        // repo B's same-named package, repo A's `versions` copy is
        // destroyed, and `*bestVer` afterwards dereferences freed
        // memory. The corrupted read surfaced downstream as
        // `json type_error.306 (value() with null)` on the next
        // `chosen.value(...)`. Copying the chosen version out on the
        // spot removes the alias entirely.
        bool haveBest = false;
        json bestVer;
        std::string bestRepo;
        std::string bestDate;
        std::string bestVersion;
        // Stable empty array so the ternary binds a real lvalue ref
        // (no materialised temporary) when `versions` is absent/null.
        const json emptyArr = json::array();
        for (const auto& pkg : cat) {
            if (!pkg.is_object() || pkg.value("name", "") != dep.name) continue;
            // Repo scope. When the caller pinned a repositoryUrl (the
            // per-row install path in package_manager_ui does this with
            // the row's source repo), skip packages from other repos
            // — otherwise two repos publishing the same `name` would be
            // ranked against each other and the resolver could pick the
            // wrong one. Empty pin = no scope = pre-fix cross-repo
            // behaviour, matching manifest-declared transitive deps.
            if (dep.repositoryUrl && pkg.value("repositoryUrl", "") != *dep.repositoryUrl)
                continue;
            // `versions` may legally be an array, missing, or
            // (defensively) null — only the array case is iterable.
            const json& versions = (pkg.contains("versions") && pkg["versions"].is_array())
                                   ? pkg["versions"] : emptyArr;
            for (const auto& v : versions) {
                if (!v.is_object() || !releaseNamesPackage(v, dep.name)) continue;
                std::string ver = objOrEmpty(v, "manifest").value("version", "");
                if (dep.versionRange && !semverRangeMatches(*dep.versionRange, ver)) continue;
                if (dep.rootHash && v.value("rootHash", "") != *dep.rootHash) continue;
                // The catalog listed it as not available: the download would fail.
                if (!v.value("sourceAvailable", true)) {
                    sourceExcluded = true;
                    continue;
                }
                // Signer pin — SELECTION ONLY. This narrows the candidate set
                // and does nothing else: no keyring is consulted here, no
                // anchor set exists in this process, and a satisfied pin
                // produces an ordinary resolved entry that the installer will
                // still judge on its own terms.
                //
                // parseDep already refuses an empty pin, but that is input
                // validation on one call path. signerPinMatches is the
                // invariant itself, sitting next to the comparison it
                // constrains, so a ParsedDep constructed some other way cannot
                // reopen B1.
                if (dep.signer) {
                    const std::string sigDid = objOrEmpty(v, "signature").value("did", "");
                    if (!PackageDownloaderLib::signerPinMatches(*dep.signer, sigDid)) continue;
                }
                // Rank by SemVer precedence, NOT by release date — see
                // PackageDownloaderLib::outranks.
                std::string date = v.value("releasedAt", "");
                if (!haveBest || PackageDownloaderLib::outranks(ver, date, bestVersion, bestDate)) {
                    haveBest = true;
                    bestVer = v;            // copy — outlives this iteration
                    bestRepo = pkg.value("repositoryUrl", "");
                    bestDate = date;
                    bestVersion = ver;
                }
            }
        }
        if (!haveBest) {
            std::ostringstream oss;
            oss << "no candidate matches '" << dep.name << "'";
            if (dep.versionRange) oss << " @ " << *dep.versionRange;
            if (dep.signer) oss << " (signer=" << *dep.signer << ")";
            if (dep.repositoryUrl) oss << " (repo=" << *dep.repositoryUrl << ")";
            if (sourceExcluded)
                oss << " that is available with the download source "
                    << downloadSourceName(downloadSource);
            errMsg = oss.str();
            return false;
        }
        chosen = std::move(bestVer);
        chosenRepo = bestRepo;
        return true;
    };

    // Optional packages are offers, kept outside the executable closure. A
    // caller opts in by adding an offer's `request` to its next input array.
    json optionalOffers = json::array();
    std::unordered_set<std::string> requiredNames;
    std::unordered_set<std::string> scannedManifests;
    std::unordered_set<std::string> offeredRequests;
    std::map<std::string, json> planManifests;
    // planManifests plus nodes below satisfied installed ones that collectOffers walks.
    std::map<std::string, json> graphManifests;
    // name -> versions the executable plan installs; filled after the BFS.
    std::unordered_map<std::string, std::vector<std::string>> plannedVersions;
    auto requiredClosureError = [&](const json& candidate) {
        std::vector<json> manifests{objOrEmpty(candidate, "manifest")};
        std::unordered_set<std::string> visited;
        for (size_t head = 0; head < manifests.size(); ++head) {
            const json manifest = manifests[head];
            const auto deps = manifest.find("dependencies");
            if (deps == manifest.end() || !deps->is_array()) continue;
            for (const auto& raw : *deps) {
                ParsedDep d; std::string why;
                if (!parseDep(raw, d, why)) return why;
                // A package the plan already installs must satisfy this range too.
                auto planned = plannedVersions.find(d.name);
                if (planned != plannedVersions.end()) {
                    const auto& vers = planned->second;
                    if (d.versionRange && std::none_of(vers.begin(), vers.end(), [&](const std::string& v) {
                            return semverRangeMatches(*d.versionRange, v); }))
                        return "'" + d.name + "' " + *d.versionRange + " conflicts with "
                             + vers.front() + " in the plan";
                    continue;
                }
                auto installed = installedByName.find(d.name);
                if (installed != installedByName.end()
                    && (!d.versionRange || semverRangeMatches(*d.versionRange, installed->second)))
                    continue;
                json chosen; std::string repo;
                if (!findBest(d, chosen, repo, why)) return why;
                const std::string key = d.name + "|" + chosen.value("rootHash", "");
                if (visited.insert(key).second) manifests.push_back(objOrEmpty(chosen, "manifest"));
            }
        }
        return std::string{};
    };
    std::function<void(const json&, const std::string&)> collectOffers;
    collectOffers = [&](const json& manifest, const std::string& parent) {
        const std::string scanKey = parent + "|" + manifest.value("version", "");
        if (!scannedManifests.insert(scanKey).second) return;
        graphManifests.emplace(parent, manifest);
        const auto optional = manifest.find("optional_dependencies");
        if (optional != manifest.end() && optional->is_array()) {
            for (const auto& raw : *optional) {
                ParsedDep d; std::string why;
                if (!parseDep(raw, d, why)) {
                    // Report a malformed entry rather than dropping it unseen.
                    if (!d.name.empty())
                        optionalOffers.push_back({{"name", d.name}, {"requiredBy", parent},
                                                  {"error", why}, {"request", raw}});
                    continue;
                }
                // Already required: the offer would be filtered out below anyway.
                if (requiredNames.count(d.name)) continue;
                // Installed optionals are offered too, so a caller can upgrade or
                // downgrade them; the offer defaults to the installed release.
                auto installed = installedByName.find(d.name);
                const bool isInstalled = installed != installedByName.end();
                json request = raw.is_string() ? json{{"name", d.name}} : raw;
                if (!offeredRequests.insert(parent + "|" + request.dump()).second) continue;
                json offer{{"name", d.name}, {"requiredBy", parent}};
                if (isInstalled) {
                    offer["installedVersion"] = installed->second;
                    offer["installedRootHash"] = installedHashByName[d.name];
                }
                json chosen; std::string repo;
                if (!findBest(d, chosen, repo, why)) {
                    offer["error"] = why;
                } else {
                    json versions = json::array();
                    for (const auto& pkg : cat) {
                        if (!pkg.is_object()) continue;
                        if (pkg.value("name", "") != d.name || pkg.value("repositoryUrl", "") != repo)
                            continue;
                        const auto pkgVersions = pkg.find("versions");
                        if (pkgVersions == pkg.end() || !pkgVersions->is_array()) continue;
                        for (const auto& candidate : *pkgVersions) {
                            if (!candidate.is_object()) continue;
                            const std::string candidateVersion = objOrEmpty(candidate, "manifest").value("version", "");
                            if (d.versionRange && !semverRangeMatches(*d.versionRange, candidateVersion)) continue;
                            if (d.rootHash && candidate.value("rootHash", "") != *d.rootHash) continue;
                            if (!candidate.value("sourceAvailable", true)) continue;
                            if (d.signer && !signerPinMatches(*d.signer, objOrEmpty(candidate, "signature").value("did", "")))
                                continue;
                            if (!requiredClosureError(candidate).empty()) continue;
                            versions.push_back(candidate);
                        }
                    }
                    std::stable_sort(versions.begin(), versions.end(), [](const json& a, const json& b) {
                        return outranks(objOrEmpty(a, "manifest").value("version", ""), a.value("releasedAt", ""),
                                        objOrEmpty(b, "manifest").value("version", ""), b.value("releasedAt", ""));
                    });
                    // Offer the best release whose required closure resolves, not just the newest.
                    if (versions.empty()) {
                        why = requiredClosureError(chosen);
                        offer["error"] = "required dependency unavailable: "
                                       + (why.empty() ? std::string("no installable release") : why);
                    } else {
                        // The installed release (same artifact if listed), else the best.
                        const json* match = nullptr;
                        for (const auto& v : versions) {
                            if (!isInstalled || objOrEmpty(v, "manifest").value("version", "") != installed->second)
                                continue;
                            if (!match) match = &v;
                            if (v.value("rootHash", "") == installedHashByName[d.name]) { match = &v; break; }
                        }
                        const json& best = match ? *match : versions.front();
                        const std::string version = objOrEmpty(best, "manifest").value("version", "");
                        offer["version"] = version;
                        offer["repositoryUrl"] = repo;
                        offer["rootHash"] = best.value("rootHash", "");
                        request["version"] = version;
                        request["repositoryUrl"] = repo;
                        request["rootHash"] = offer["rootHash"];
                        request["optional"] = true;
                        offer["versions"] = std::move(versions);
                    }
                }
                // Installed and satisfying, but no catalog release to change it to (e.g. an
                // embedded module): offered as installed, with no other version to pick.
                if (offer.contains("error") && isInstalled
                    && (!d.versionRange || semverRangeMatches(*d.versionRange, installed->second))
                    && (!d.rootHash || installedHashByName[d.name] == *d.rootHash)) {
                    offer.erase("error");
                    offer["installedOnly"] = true;
                    offer["version"] = installed->second;
                    offer["rootHash"] = installedHashByName[d.name];
                    offer["versions"] = json::array();
                    request["version"] = installed->second;
                    request["rootHash"] = offer["rootHash"];
                    request["optional"] = true;
                }
                offer["request"] = request;
                optionalOffers.push_back(std::move(offer));
            }
        }
        // A satisfied installed dependency is omitted from the install plan,
        // but its optional collaborators must still be discoverable.
        const auto deps = manifest.find("dependencies");
        if (deps == manifest.end() || !deps->is_array()) return;
        for (const auto& raw : *deps) {
            ParsedDep d; std::string why;
            if (!parseDep(raw, d, why)) continue;
            requiredNames.insert(d.name);
            auto planned = planManifests.find(d.name);
            if (planned != planManifests.end()) {
                collectOffers(planned->second, d.name);
                continue;
            }
            auto installed = installedByName.find(d.name);
            if (installed != installedByName.end()
                && (!d.versionRange || semverRangeMatches(*d.versionRange, installed->second)))
                d.versionRange = installed->second;
            json chosen; std::string repo;
            if (findBest(d, chosen, repo, why))
                collectOffers(objOrEmpty(chosen, "manifest"), d.name);
        }
    };

    // BFS so deps-of-deps are added before their consumers. Each queue
    // entry carries an isTopLevel flag — true for the caller's input
    // array, false for deps the resolver pulled in. Top-level entries
    // are NEVER short-circuited by the installed-state check (the user
    // explicitly picked them), and they get `topLevel: true` in the
    // output so consumers can split the resolved list into "the action
    // I asked for" vs "the transitive deps that come along".
    struct QueueEntry { ParsedDep dep; bool isTopLevel; };
    std::vector<QueueEntry> queue;
    std::vector<std::string> topLevelNames;
    for (const auto& el : input) {
        ParsedDep d; std::string err;
        if (!parseDep(el, d, err)) {
            json e; e["error"] = err; out.push_back(std::move(e));
            return out.dump();
        }
        topLevelNames.push_back(d.name);
        queue.push_back({std::move(d), /*isTopLevel=*/true});
    }

    // Index-based FIFO consumption rather than erase(begin()): the
    // queue only grows (transitive deps are appended), so a head index
    // walks it in O(1) per step. erase(begin()) was O(n) per pop —
    // quadratic on a deep/wide dependency graph. Entries are moved out
    // and never revisited, so the moved-from slots are harmless.
    for (size_t head = 0; head < queue.size(); ++head) {
        QueueEntry qe = std::move(queue[head]);
        const ParsedDep& dep = qe.dep;
        // A selected optional stays listed as an offer, so callers can tell it is still offered.
        if (!(qe.isTopLevel && dep.optional)) requiredNames.insert(dep.name);

        // Installed-state short-circuit (transitive only). If an
        // installed copy's version meets the dep's range, the dep is
        // satisfied as-is; skip emitting an entry and skip recursing
        // into the chosen manifest (we don't have one — by definition
        // we didn't pick from the catalog). Top-level inputs bypass
        // this: the caller asked for them explicitly, so they must
        // always resolve to a catalog pick.
        if (!qe.isTopLevel) {
            // Top-level pin wins. If this same name was explicitly requested at
            // top level, that pick is authoritative — do NOT re-resolve it here
            // to a newer catalog version. Otherwise a module that is both
            // explicitly pinned AND a dependency of another pinned package gets
            // emitted twice (once at the pin, once at newest), and consumers
            // that key rows by name see the newest copy clobber the user's pick
            // (the app-manager version dropdown snapping back to the newest
            // release). The pinned version's own transitive deps were already
            // enqueued when it was processed as a top-level input, so nothing is
            // lost by skipping the duplicate. Whether the pin satisfies this
            // dependent's range is a UI concern (surfaced as an "outdated"
            // hint); we don't block a deliberate pin here.
            if (topLevelChosen.count(dep.name)) continue;

            auto it = installedByName.find(dep.name);
            if (it != installedByName.end()) {
                const bool inRange = !dep.versionRange
                                  || semverRangeMatches(*dep.versionRange, it->second);
                if (inRange) {
                    ParsedDep installedDep = dep;
                    installedDep.versionRange = it->second;
                    json chosen; std::string repo; std::string why;
                    // Never replace the manifest of a version the plan installs.
                    if (findBest(installedDep, chosen, repo, why))
                        planManifests.emplace(dep.name, objOrEmpty(chosen, "manifest"));
                    continue;
                }
            }
        }

        json chosen; std::string chosenRepo; std::string err;
        if (!findBest(dep, chosen, chosenRepo, err)) {
            // A selected optional that vanished since it was offered must not fail the plan.
            if (qe.isTopLevel && dep.optional) continue;
            json e; e["error"] = err; e["name"] = dep.name; out.push_back(std::move(e));
            return out.dump();
        }
        const json& chosenManifest = objOrEmpty(chosen, "manifest");
        std::string ver = chosenManifest.value("version", "");
        std::string hash = chosen.value("rootHash", "");
        std::string key = dep.name + "|" + ver + "|" + hash;
        if (seen[key]) continue;
        seen[key] = true;
        json entry;
        entry["name"] = dep.name;
        entry["version"] = ver;
        entry["rootHash"] = hash;
        entry["repositoryUrl"] = chosenRepo;
        entry["url"] = chosen.value("url", "");
        // Lets a caller total an install plan before downloading; 0 when the
        // index omits it.
        entry["size"] = chosen.value("size", std::uint64_t{0});
        entry["topLevel"] = qe.isTopLevel;
        out.push_back(std::move(entry));
        // Remember the version an explicit top-level input resolved to, so a
        // later transitive encounter of the same name defers to it (above).
        if (qe.isTopLevel) topLevelChosen[dep.name] = ver;
        planManifests[dep.name] = chosenManifest;
        // Enqueue transitive deps from the chosen version's manifest.
        //
        // A dependency entry that cannot be parsed is REPORTED and resolution
        // STOPS. The old `if (parseDep(...)) push` swallowed the failure, so a
        // manifest whose dependency entry had an unusable shape lost the EDGE
        // ITSELF — the dep never entered the queue, never appeared in the plan,
        // and the install proceeded looking complete with a required package
        // missing. (Same defect class as lgpm's manifest scan dropping
        // object-form dependency entries, fixed in logos-package-manager #34.)
        //
        // This matters directly for the signer pin: rejecting `"signer": ""`
        // at parse only helps if the rejection is visible. Dropped, an empty
        // pin in a transitive manifest would go from "silently selects the
        // unsigned release" to "silently drops the dependency" — a different
        // wrong answer, equally quiet.
        //
        // Stopping rather than collecting is deliberate: the return value is
        // an INSTALL PLAN, and a plan with a hole in it must not be executed
        // partially. The top-level loop below already stops on the same
        // condition; matching it keeps one rule for both entry paths.
        if (chosenManifest.contains("dependencies") && chosenManifest["dependencies"].is_array()) {
            for (const auto& sub : chosenManifest["dependencies"]) {
                ParsedDep d; std::string serr;
                if (!parseDep(sub, d, serr)) {
                    json e;
                    e["error"] = "in dependencies of '" + dep.name + "' @ " + ver + ": " + serr;
                    e["name"]  = dep.name;
                    out.push_back(std::move(e));
                    return out.dump();
                }
                queue.push_back({std::move(d), /*isTopLevel=*/false});
            }
        }
    }
    // Reverse so deps appear before their consumers.
    std::reverse(out.begin(), out.end());
    // Explicit optional selections can also be dependencies of each other.
    // Reversing a breadth-first walk alone does not order that graph (or a
    // diamond) correctly. Visit required edges before emitting each consumer.
    json ordered = json::array();
    std::vector<int> state(out.size(), 0);
    std::unordered_map<std::string, std::vector<size_t>> rowsByName;
    for (size_t i = 0; i < out.size(); ++i) rowsByName[out[i].value("name", "")].push_back(i);
    std::function<void(size_t)> visit = [&](size_t i) {
        if (state[i]) return;
        state[i] = 1;
        const auto manifest = planManifests.find(out[i].value("name", ""));
        if (manifest != planManifests.end()) {
            const auto deps = manifest->second.find("dependencies");
            if (deps != manifest->second.end() && deps->is_array()) {
                for (const auto& raw : *deps) {
                    ParsedDep d; std::string why;
                    if (!parseDep(raw, d, why)) continue;
                    const auto rows = rowsByName.find(d.name);
                    if (rows != rowsByName.end())
                        for (size_t j : rows->second) visit(j);
                }
            }
        }
        ordered.push_back(out[i]);
        state[i] = 2;
    };
    // Emit each input's required closure in input order, so the requested
    // package installs before optional selections appended after it.
    for (const auto& name : topLevelNames)
        for (size_t i = 0; i < out.size(); ++i)
            if (out[i].value("topLevel", false) && out[i].value("name", "") == name) visit(i);
    for (size_t i = 0; i < out.size(); ++i) visit(i);
    out = std::move(ordered);
    for (const auto& entry : out)
        plannedVersions[entry.value("name", "")].push_back(entry.value("version", ""));
    for (const auto& [name, manifest] : planManifests) collectOffers(manifest, name);
    // Include satisfied installed nodes as well: an optional collaborator can
    // belong to a dependency that was omitted from the executable plan.
    json dependencyGraph = json::object();
    for (const auto& [name, manifest] : graphManifests)
        dependencyGraph[name] = manifest.value("dependencies", json::array());
    for (auto& entry : out) {
        if (!entry.value("topLevel", false)) continue;
        entry["dependencyGraph"] = dependencyGraph;
        break;
    }
    json offers = json::array();
    for (const auto& offer : optionalOffers)
        if (!requiredNames.count(offer.value("name", ""))) offers.push_back(offer);
    if (!offers.empty()) {
        for (auto& entry : out) {
            if (!entry.value("topLevel", false)) continue;
            entry["optionalDependencies"] = offers;
            break;
        }
    }
    return out.dump();
}

bool PackageDownloaderLib::semverMatches(const std::string& range, const std::string& version) {
    return semverRangeMatches(range, version);
}

bool PackageDownloaderLib::signerPinMatches(const std::string& pin,
                                            const std::string& candidateSignerDid) {
    // Stated positively on purpose. The predicate this replaced was
    // `candidateSignerDid != pin`, which is true-by-accident for the pair
    // ("", "") — an empty pin against a candidate with no signature — and so
    // made an empty pin SELECT exactly the unsigned releases (B1). Written as
    // "both sides must be a real identity, and they must be the same one",
    // that pair cannot arise: neither an empty pin nor an unsigned candidate
    // can satisfy anything.
    if (pin.empty() || candidateSignerDid.empty()) return false;
    return pin == candidateSignerDid;
}

bool PackageDownloaderLib::downloadedSignerBinds(bool fileSigned,
                                                 bool fileSignatureValid,
                                                 const std::string& fileSignerDid,
                                                 const std::string& advertisedDid) {
    // Stated as a conjunction of everything that must hold, for the same
    // reason signerPinMatches is stated positively: the predicate this
    // replaced was `fileSigned && fileDid == advDid`, and the missing term was
    // invisible precisely because the two present ones read as sufficient.
    //
    // An empty advertised DID never binds anything — callers only reach here
    // with a non-empty one, but the invariant belongs next to the comparison
    // so a caller constructed some other way cannot reopen it.
    if (advertisedDid.empty()) return false;
    if (!fileSigned) return false;
    // THE TERM THAT WAS MISSING. Without it, `fileSignerDid` is only what the
    // package says about itself.
    if (!fileSignatureValid) return false;
    return fileSignerDid == advertisedDid;
}

bool PackageDownloaderLib::outranks(const std::string& candidateVersion, const std::string& candidateDate,
                                    const std::string& incumbentVersion, const std::string& incumbentDate) {
    const int cmp = logos::semver::compare(candidateVersion, incumbentVersion);
    if (cmp != 0) return cmp > 0;
    return candidateDate > incumbentDate;  // same version: newest publish wins
}

} // namespace lgpd
