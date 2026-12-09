// What HTTPS transfers trust, and what they say when they can't trust a
// server (logos-package-downloader#61: on a fresh Windows install every
// catalog fetch failed with a bare "curl error 60").

#include "package_downloader_lib.h"
#include "trust_anchors.h"

#include <curl/curl.h>
#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

namespace {

bool run(const std::string& cmd) { return std::system(cmd.c_str()) == 0; }

std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}

// The local server needs OpenSSL 3's CLI (stock macOS has LibreSSL) and
// `timeout` (not on stock macOS either). Nix test builds have both.
bool haveTlsTools() {
    return run("openssl version 2>/dev/null | grep -q '^OpenSSL [3-9]'"
               " && command -v timeout >/dev/null 2>&1");
}

// An HTTPS server on 127.0.0.1 whose certificate chains to a throwaway root.
// It serves `connections` connections, trusted or not, then exits.
class LocalTlsServer {
public:
    explicit LocalTlsServer(int connections) {
        std::random_device rd;
        dir_ = fs::temp_directory_path() / ("lgpd-tls-" + std::to_string(rd()));
        fs::create_directories(dir_);
        const std::string ec = " -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes";
        const std::string ca = " -x509 -days 2 -addext basicConstraints=critical,CA:TRUE"
                               " -addext keyUsage=critical,keyCertSign,cRLSign";
        std::ofstream(dir_ / "ext") << "subjectAltName=IP:127.0.0.1\n";
        if (!run("cd '" + dir_.string() + "' && ("
                 "openssl req" + ec + ca + " -keyout root.key -out root.pem -subj '/CN=lgpd test root' &&"
                 " openssl req" + ec + ca + " -keyout other.key -out other.pem -subj '/CN=lgpd unrelated root' &&"
                 " openssl req" + ec + " -keyout srv.key -out srv.csr -subj '/CN=127.0.0.1' &&"
                 " openssl x509 -req -in srv.csr -CA root.pem -CAkey root.key -CAcreateserial"
                 " -days 2 -extfile ext -out srv.pem) >certs.log 2>&1"))
            return;
        // `timeout`: a test that fails before using every connection can't hang.
        server_ = popen(("cd '" + dir_.string() + "' && exec timeout 30 openssl s_server"
                         " -accept 127.0.0.1:0 -naccept " + std::to_string(connections) +
                         " -www -cert srv.pem -key srv.key 2>&1").c_str(), "r");
        if (!server_) return;
        char line[512];
        while (fgets(line, sizeof line, server_)) {
            const std::string l(line);
            output_ += l;
            if (l.rfind("ACCEPT ", 0) != 0) continue;
            port_ = std::stoi(l.substr(l.rfind(':') + 1));
            break;
        }
    }
    ~LocalTlsServer() {
        if (server_) pclose(server_);
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    bool ready() const { return port_ > 0; }
    // What went wrong when not ready().
    std::string log() const { return readFile(dir_ / "certs.log") + output_; }
    std::string url() const { return "https://127.0.0.1:" + std::to_string(port_) + "/"; }
    const fs::path& dir() const { return dir_; }
    std::string rootPem() const { return readFile(dir_ / "root.pem"); }
    fs::path unrelatedRoot() const { return dir_ / "other.pem"; }

private:
    fs::path dir_;
    FILE* server_ = nullptr;
    int port_ = 0;
    std::string output_;
};

size_t discard(char*, size_t size, size_t n, void*) { return size * n; }

// One GET on a fresh handle that trusts only `unrelatedRoot`, plus `extra`
// through trustRoots when given. Returns the failure detail, or "".
std::string fetchTrusting(const LocalTlsServer& server, const std::string* extra) {
    CURL* c = curl_easy_init();
    char errbuf[CURL_ERROR_SIZE] = "";
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(c, CURLOPT_URL, server.url().c_str());
    curl_easy_setopt(c, CURLOPT_CAINFO, server.unrelatedRoot().string().c_str());
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, discard);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
    if (extra) {
        // A copy that dies before the transfer: libcurl must keep its own.
        EXPECT_EQ(lgpd::detail::trustRoots(c, std::string(*extra)), CURLE_OK);
    }
    const CURLcode res = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(c);
    if (res == CURLE_OK && code >= 200 && code < 300) return "";
    return lgpd::detail::curlFailDetail(res, code, errbuf);
}

} // namespace

// raw.githubusercontent.com chains to ISRG Root X1, which a fresh Windows
// store lacks until Windows' own verifier first needs it.
TEST(BundledRoots, IncludeTheRootGitHubChainsTo) {
#if LGPD_TEST_HAS_CA_BUNDLE
    const std::string_view pem = lgpd::detail::bundledRoots();
    ASSERT_FALSE(pem.empty());
    // nixpkgs labels each entry; the entry may be plain or TRUSTED.
    EXPECT_NE(pem.find("\nISRG Root X1\n"), std::string_view::npos);
    size_t certs = 0;
    for (const char* header : {"-----BEGIN CERTIFICATE-----",
                               "-----BEGIN TRUSTED CERTIFICATE-----"})
        for (size_t at = pem.find(header); at != std::string_view::npos;
             at = pem.find(header, at + 1))
            ++certs;
    EXPECT_GT(certs, 100u);
#else
    EXPECT_TRUE(lgpd::detail::bundledRoots().empty());
    GTEST_SKIP() << "built without LGPD_CA_BUNDLE";
#endif
}

TEST(TrustRoots, TrustsTheRootsItIsGiven) {
    if (!haveTlsTools()) GTEST_SKIP() << "needs OpenSSL 3's CLI and timeout";
    LocalTlsServer server(2);
    ASSERT_TRUE(server.ready()) << server.log();

    const std::string without = fetchTrusting(server, nullptr);
    EXPECT_NE(without.find("(curl error 60)"), std::string::npos) << without;

    const std::string root = server.rootPem();
    ASSERT_FALSE(root.empty());
    EXPECT_EQ(fetchTrusting(server, &root), "");
}

// libcurl drops the whole in-memory bundle if one entry fails to load, and
// nixpkgs' list mixes plain and "TRUSTED CERTIFICATE" entries. A bundle it
// rejected would fail every Windows transfer, so load all of it.
TEST(TrustRoots, LoadTheWholeBundledList) {
#if LGPD_TEST_HAS_CA_BUNDLE
    if (!haveTlsTools()) GTEST_SKIP() << "needs OpenSSL 3's CLI and timeout";
    LocalTlsServer server(1);
    ASSERT_TRUE(server.ready()) << server.log();
    const std::string all = std::string(lgpd::detail::bundledRoots()) + server.rootPem();
    EXPECT_EQ(fetchTrusting(server, &all), "");
#else
    GTEST_SKIP() << "built without LGPD_CA_BUNDLE";
#endif
}

TEST(TrustRoots, IgnoresAnEmptyBundle) {
    CURL* c = curl_easy_init();
    EXPECT_EQ(lgpd::detail::trustRoots(c, {}), CURLE_OK);
    curl_easy_cleanup(c);
}

// Both transfers report the verifier's reason, not only libcurl's generic
// "SSL peer certificate or SSH remote key was not OK".
TEST(HttpsFetcher, SaysWhyItDidNotTrustTheServer) {
    if (!haveTlsTools()) GTEST_SKIP() << "needs OpenSSL 3's CLI and timeout";
    LocalTlsServer server(2);
    ASSERT_TRUE(server.ready()) << server.log();
    auto fetcher = lgpd::makeHttpsFetcher();

    std::string body;
    const lgpd::FetchResult got = fetcher->get(server.url(), body);
    EXPECT_FALSE(got.ok);
    EXPECT_NE(got.error.find("(curl error 60): "), std::string::npos) << got.error;
    EXPECT_NE(got.error.find("unable to get local issuer certificate"), std::string::npos)
        << got.error;

    const fs::path file = server.dir() / "download.bin";
    const lgpd::FetchResult saved = fetcher->getToFile(server.url(), file.string());
    EXPECT_FALSE(saved.ok);
    EXPECT_NE(saved.error.find("unable to get local issuer certificate"), std::string::npos)
        << saved.error;
    EXPECT_FALSE(fs::exists(file));
}

TEST(CurlFailDetail, AddsLibcurlsMessage) {
    using lgpd::detail::curlFailDetail;
    EXPECT_EQ(curlFailDetail(CURLE_OK, 404, ""), "HTTP status 404");
    EXPECT_EQ(curlFailDetail(CURLE_OK, 404, "ignored"), "HTTP status 404");
    const std::string generic = curl_easy_strerror(CURLE_COULDNT_CONNECT);
    EXPECT_EQ(curlFailDetail(CURLE_COULDNT_CONNECT, 0, ""), generic + " (curl error 7)");
    EXPECT_EQ(curlFailDetail(CURLE_COULDNT_CONNECT, 0, nullptr), generic + " (curl error 7)");
    EXPECT_EQ(curlFailDetail(CURLE_COULDNT_CONNECT, 0, "Failed to connect\n"),
              generic + " (curl error 7): Failed to connect");
}
