#include <gtest/gtest.h>
#include "package_downloader_lib.h"
#include "progress_throttle.h"   // private header; reachable via the lib's PUBLIC src/ include dir
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <cstdint>
#include <future>
#include <thread>
#include <cstdlib>
#include <stdexcept>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <tuple>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {
// Every test's files go in a folder of this run's own, removed when it ends:
// the names std::rand() gives repeat from run to run, and a test that fails
// leaves its files behind.
class RunTempDir : public ::testing::Environment {
public:
    void SetUp() override {
        const fs::path base = fs::temp_directory_path();
        std::random_device seed;
        for (;;) {
            dir_ = base / ("lgpd_tests_" + std::to_string(seed()));
            std::error_code ec;
            if (fs::create_directory(dir_, ec)) break;
            if (ec) throw std::runtime_error("cannot make " + dir_.string() + ": " + ec.message());
        }
#ifdef _WIN32
        _putenv_s("TMP", dir_.string().c_str());
#else
        ::setenv("TMPDIR", dir_.c_str(), 1);
#endif
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

private:
    fs::path dir_;
};
[[maybe_unused]] ::testing::Environment* const kRunTempDir =
    ::testing::AddGlobalTestEnvironment(new RunTempDir);
}  // namespace

// ─── Mock fetcher: serve a canned catalog so the resolver can be tested
//     without a network. Answers the default repo's logos-repo.json and the
//     index.json it points at; everything else 404s.
namespace {
constexpr const char* kIndexUrl = "https://test.local/index.json";

class MockFetcher : public lgpd::Fetcher {
public:
    std::string repoJson;   // served for the default repo URL
    std::string indexJson;  // served for kIndexUrl
    std::vector<std::string> gets;      // URLs passed to get (guarded by getsMu)
    std::mutex getsMu;                  // get() runs on several threads at once
    std::vector<std::string> fileGets;  // URLs passed to getToFile
    std::string lastDest;               // path passed to the last getToFile
    bool fileGetSucceeds = false;       // result returned by getToFile
    // Extra per-URL responses, consulted first. Lets a test stand up a
    // SECOND repository with its own logos-repo.json, which the two canned
    // slots above can't express.
    std::map<std::string, std::string> byUrl;

    bool canHandle(const std::string& url) const override {
        return url.rfind("https://", 0) == 0;
    }

    lgpd::FetchResult get(const std::string& url, std::string& out) override {
        {
            std::lock_guard<std::mutex> lock(getsMu);
            gets.push_back(url);
        }
        auto it = byUrl.find(url);
        if (it != byUrl.end()) {
            out = it->second;
            return {true, {}};
        }

        if (url == lgpd::kDefaultRepositoryUrl) {
            out = repoJson;
            return {true, {}};
        }

        if (url == kIndexUrl) {
            out = indexJson;
            return {true, {}};
        }

        return {false, "no such url"};
    }
    lgpd::FetchResult getToFile(const std::string& url, const std::string& dest) override {
        fileGets.push_back(url);
        lastDest = dest;

        if (!fileGetSucceeds) {
            return {false, "not served"};
        }

        return {true, {}};
    }
};

json makeVersion(const char* ver, const char* hash, const json& deps) {
    // These tests order versions by SemVer precedence, so releasedAt only
    // tie-breaks equal versions (none here) — a single valid date suffices.
    return json{
        {"releasedAt", "2026-01-01T00:00:00Z"},
        {"url", std::string("https://test.local/") + ver + ".lgx"},
        {"rootHash", hash},
        {"manifest", {
            {"manifestVersion", "0.1.0"}, {"name", "x"}, {"version", ver},
            {"type", "core"}, {"dependencies", deps},
            {"main", {{"linux-amd64", "lib/x.so"}}},
        }},
    };
}

// A two-package catalog: blockchain_module @ {0.1.0, 0.2.0} and blockchain_ui
// @ 0.1.0 which depends on blockchain_module (range configurable).
std::shared_ptr<MockFetcher> catalogFetcher(const json& uiDepRange,
                                            const json& urls = json()) {
    auto f = std::make_shared<MockFetcher>();
    f->repoJson = json{{"schemaVersion", 1}, {"name", "test"}, {"displayName", "Test"},
                       {"indexUrl", kIndexUrl}, {"trustedSigners", json::array()}}.dump();
    json bmV1 = makeVersion("0.1.0", "h_bm_010", json::array());
    bmV1["manifest"]["name"] = "blockchain_module";
    json bmV2 = makeVersion("0.2.0", "h_bm_020", json::array());
    bmV2["manifest"]["name"] = "blockchain_module";
    json ui  = makeVersion("0.1.0", "h_ui_010", json::array({ uiDepRange }));
    ui["manifest"]["name"] = "blockchain_ui";
    ui["manifest"]["type"] = "ui_qml";

    // Define an optional `urls` array for 0.2.0 only.
    if (!urls.is_null()) {
        bmV2["urls"] = urls;
    }

    f->indexJson = json{
        {"schemaVersion", 2}, {"repositoryName", "test"},
        {"packages", json::array({
            json{{"name", "blockchain_module"}, {"versions", json::array({bmV2, bmV1})}},
            json{{"name", "blockchain_ui"},     {"versions", json::array({ui})}},
        })},
    }.dump();
    return f;
}

// A logos-repo.json body. `name`/`displayName` are exactly what the remote
// says they are — which is the whole point of the qualification tests below.
std::string repoManifest(const char* name, const char* displayName) {
    return json{{"schemaVersion", 1}, {"name", name},
                {"displayName", displayName}, {"indexUrl", kIndexUrl},
                {"trustedSigners", json::array()}}.dump();
}

// One repository entry out of listRepositoriesJson, by URL.
json repoByUrl(lgpd::PackageDownloaderLib& lib, const std::string& url) {
    for (const auto& e : json::parse(lib.listRepositoriesJson()))
        if (e.value("url", "") == url) return e;
    return json::object();
}

// Collect resolved entries by name -> list of versions.
std::map<std::string, std::vector<std::string>> resolvedVersions(const std::string& resolvedJson) {
    std::map<std::string, std::vector<std::string>> byName;
    for (const auto& e : json::parse(resolvedJson)) {
        if (e.contains("error") || !e.contains("name")) continue;
        byName[e.value("name", "")].push_back(e.value("version", ""));
    }
    return byName;
}
}  // namespace

namespace {
std::shared_ptr<MockFetcher> optionalCatalog(const json& optional = json::array({"storage"}),
                                            const json& storageDeps = json::array()) {
    auto f = catalogFetcher("blockchain_module");
    auto index = json::parse(f->indexJson);
    for (auto& v : index["packages"][0]["versions"])
        v["manifest"]["optional_dependencies"] = optional;
    auto storage = makeVersion("1.2.0", "h_storage", storageDeps);
    storage["manifest"]["name"] = "storage";
    auto helper = makeVersion("1.0.0", "h_helper", json::array());
    helper["manifest"]["name"] = "helper";
    index["packages"].push_back({{"name", "storage"}, {"versions", json::array({storage})}});
    index["packages"].push_back({{"name", "helper"}, {"versions", json::array({helper})}});
    f->indexJson = index.dump();
    return f;
}

json offersIn(const json& plan) {
    for (const auto& entry : plan)
        if (entry.contains("optionalDependencies")) return entry["optionalDependencies"];
    return json::array();
}
}

TEST(OptionalDependencies, DirectInstallOffersWithoutAddingToExecutablePlan) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(optionalCatalog(json::array({json{{"name", "storage"}, {"version", "^1.0.0"}}})));
    auto plan = json::parse(lib.resolveDependenciesJson(R"([{"name":"blockchain_module","version":"0.1.0"}])"));
    ASSERT_EQ(plan.size(), 1u);
    EXPECT_EQ(plan[0]["version"], "0.1.0");
    auto offers = offersIn(plan);
    ASSERT_EQ(offers.size(), 1u);
    EXPECT_EQ(offers[0]["name"], "storage");
    EXPECT_EQ(offers[0]["version"], "1.2.0");
    EXPECT_EQ(offers[0]["requiredBy"], "blockchain_module");
    EXPECT_EQ(offers[0]["request"]["rootHash"], "h_storage");
    EXPECT_FALSE(offers[0].contains("error"));
}

TEST(OptionalDependencies, AppOffersOptionalDependenciesOfRequiredModules) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(optionalCatalog());
    auto plan = json::parse(lib.resolveDependenciesJson(R"(["blockchain_ui"])"));
    ASSERT_EQ(plan.size(), 2u);
    auto offers = offersIn(plan);
    ASSERT_EQ(offers.size(), 1u);
    EXPECT_EQ(offers[0]["requiredBy"], "blockchain_module");
}

TEST(OptionalDependencies, VersionChoicesRespectRangeAndResolverOrder) {
    auto f = optionalCatalog(json::array({json{{"name", "storage"}, {"version", "^1.0.0"}}}));
    auto index = json::parse(f->indexJson);
    auto& versions = index["packages"][2]["versions"];
    for (const char* version : {"1.0.0", "2.0.0", "1.1.0"}) {
        auto entry = makeVersion(version, version, json::array());
        entry["manifest"]["name"] = "storage";
        versions.push_back(entry);
    }
    f->indexJson = index.dump();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    const auto offers = offersIn(json::parse(lib.resolveDependenciesJson(R"(["blockchain_ui"])")));
    ASSERT_EQ(offers.size(), 1u);
    EXPECT_EQ(offers[0]["version"], "1.2.0");
    const auto choices = offers[0]["versions"];
    ASSERT_EQ(choices.size(), 3u);
    EXPECT_EQ(choices[0]["manifest"]["version"], "1.2.0");
    EXPECT_EQ(choices[1]["manifest"]["version"], "1.1.0");
    EXPECT_EQ(choices[2]["manifest"]["version"], "1.0.0");
    EXPECT_EQ(choices[2]["rootHash"], "1.0.0");
}

TEST(OptionalDependencies, VersionChoicesExcludeUnavailableRequiredClosures) {
    auto f = optionalCatalog();
    auto index = json::parse(f->indexJson);
    auto entry = makeVersion("1.1.0", "h_unavailable", json::array({"missing"}));
    entry["manifest"]["name"] = "storage";
    index["packages"][2]["versions"].push_back(entry);
    f->indexJson = index.dump();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    const auto offers = offersIn(json::parse(lib.resolveDependenciesJson(R"(["blockchain_ui"])")));
    ASSERT_EQ(offers.size(), 1u);
    ASSERT_EQ(offers[0]["versions"].size(), 1u);
    EXPECT_EQ(offers[0]["versions"][0]["rootHash"], "h_storage");
}

TEST(OptionalDependencies, VersionChoicesPreserveArtifactPin) {
    auto f = optionalCatalog(json::array({json{{"name", "storage"}, {"rootHash", "h_storage"}}}));
    auto index = json::parse(f->indexJson);
    auto entry = makeVersion("1.1.0", "h_other", json::array());
    entry["manifest"]["name"] = "storage";
    index["packages"][2]["versions"].push_back(entry);
    f->indexJson = index.dump();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    const auto offers = offersIn(json::parse(lib.resolveDependenciesJson(R"(["blockchain_ui"])")));
    ASSERT_EQ(offers.size(), 1u);
    ASSERT_EQ(offers[0]["versions"].size(), 1u);
    EXPECT_EQ(offers[0]["versions"][0]["rootHash"], "h_storage");
}

TEST(OptionalDependencies, VersionChoicesRespectTheDownloadSource) {
    auto f = optionalCatalog();
    auto index = json::parse(f->indexJson);
    auto entry = makeVersion("1.1.0", "h_logos_only", json::array());
    entry["manifest"]["name"] = "storage";
    entry.erase("url");
    entry["urls"] = json::array({"logos:logos.test:zDvZRwzm3g3mPcYu1NmDKV5jCccw4FZ83XKyu85AjSCg7gH7zQdL"});
    index["packages"][2]["versions"].push_back(entry);
    f->indexJson = index.dump();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    lib.registry().setDownloadSource(lgpd::DownloadSource::Http);
    const auto offers = offersIn(json::parse(lib.resolveDependenciesJson(R"(["blockchain_ui"])")));
    ASSERT_EQ(offers.size(), 1u);
    ASSERT_EQ(offers[0]["versions"].size(), 1u);
    EXPECT_EQ(offers[0]["versions"][0]["rootHash"], "h_storage");
}

TEST(OptionalDependencies, VersionChoicesPreserveSignerPin) {
    const char* signer = "did:jwk:eyJrdHkiOiJPS1AiLCJnb29kIn0";
    auto f = optionalCatalog(json::array({json{{"name", "storage"}, {"signer", signer}}}));
    auto index = json::parse(f->indexJson);
    index["packages"][2]["versions"][0]["signature"] = {{"did", signer}, {"sig", "cafe"}};
    auto unsignedEntry = makeVersion("1.1.0", "h_unsigned", json::array());
    unsignedEntry["manifest"]["name"] = "storage";
    index["packages"][2]["versions"].push_back(unsignedEntry);
    f->indexJson = index.dump();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    const auto offers = offersIn(json::parse(lib.resolveDependenciesJson(R"(["blockchain_ui"])")));
    ASSERT_EQ(offers.size(), 1u);
    ASSERT_EQ(offers[0]["versions"].size(), 1u);
    EXPECT_EQ(offers[0]["versions"][0]["signature"]["did"], signer);
    EXPECT_EQ(offers[0]["request"]["signer"], signer);
}

TEST(OptionalDependencies, InstalledRequiredDependencyStillOffersItsOptionals) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(optionalCatalog());
    auto plan = json::parse(lib.resolveDependenciesJson(R"(["blockchain_ui"])",
        R"([{"name":"blockchain_module","version":"0.1.0"}])"));
    ASSERT_EQ(plan.size(), 1u);
    EXPECT_EQ(offersIn(plan).size(), 1u);
    EXPECT_EQ(plan[0]["dependencyGraph"]["blockchain_ui"], json::array({"blockchain_module"}));
    EXPECT_TRUE(plan[0]["dependencyGraph"].contains("blockchain_module"));
}

TEST(OptionalDependencies, InstalledOptionalIsOfferedAtItsInstalledRelease) {
    auto f = optionalCatalog();
    auto index = json::parse(f->indexJson);
    auto older = makeVersion("1.1.0", "h_storage_110", json::array());
    older["manifest"]["name"] = "storage";
    index["packages"][2]["versions"].push_back(older);
    f->indexJson = index.dump();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    auto plan = json::parse(lib.resolveDependenciesJson(R"(["blockchain_ui"])",
        R"([{"name":"storage","version":"1.1.0","rootHash":"h_storage_110"}])"));
    const auto offers = offersIn(plan);
    ASSERT_EQ(offers.size(), 1u);
    // Upgrades stay available through `versions`; the default changes nothing.
    EXPECT_EQ(offers[0]["installedVersion"], "1.1.0");
    EXPECT_EQ(offers[0]["installedRootHash"], "h_storage_110");
    EXPECT_EQ(offers[0]["version"], "1.1.0");
    EXPECT_EQ(offers[0]["request"]["rootHash"], "h_storage_110");
    EXPECT_EQ(offers[0]["versions"].size(), 2u);
}

TEST(OptionalDependencies, InstalledOptionalMissingFromTheCatalogDefaultsToTheBestRelease) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(optionalCatalog());
    auto plan = json::parse(lib.resolveDependenciesJson(R"(["blockchain_ui"])",
        R"([{"name":"storage","version":"0.9.0"}])"));
    const auto offers = offersIn(plan);
    ASSERT_EQ(offers.size(), 1u);
    EXPECT_EQ(offers[0]["installedVersion"], "0.9.0");
    EXPECT_EQ(offers[0]["version"], "1.2.0");
}

TEST(OptionalDependencies, InstalledOptionalAbsentFromTheCatalogIsOfferedAsInstalledOnly) {
    // An embedded module (modules_state) ships with the app, never in a catalog.
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(optionalCatalog(json::array({"missing"})));
    auto plan = json::parse(lib.resolveDependenciesJson(R"(["blockchain_ui"])",
        R"([{"name":"missing","version":"0.1.0","rootHash":"h_local"}])"));
    for (const auto& entry : plan) EXPECT_FALSE(entry.contains("error"));
    const auto offers = offersIn(plan);
    ASSERT_EQ(offers.size(), 1u);
    EXPECT_FALSE(offers[0].contains("error"));
    EXPECT_TRUE(offers[0].value("installedOnly", false));
    EXPECT_EQ(offers[0]["installedVersion"], "0.1.0");
    EXPECT_EQ(offers[0]["version"], "0.1.0");
    EXPECT_EQ(offers[0]["rootHash"], "h_local");
    EXPECT_TRUE(offers[0]["versions"].empty());
    EXPECT_EQ(offers[0]["request"]["version"], "0.1.0");
}

TEST(OptionalDependencies, InstalledOptionalOutsideTheRangeAndAbsentFromTheCatalogIsUnavailable) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(optionalCatalog(json::array({json{{"name", "missing"}, {"version", "^2.0.0"}}})));
    auto plan = json::parse(lib.resolveDependenciesJson(R"(["blockchain_ui"])",
        R"([{"name":"missing","version":"0.1.0"}])"));
    const auto offers = offersIn(plan);
    ASSERT_EQ(offers.size(), 1u);
    EXPECT_TRUE(offers[0].contains("error"));
    EXPECT_FALSE(offers[0].contains("installedOnly"));
    EXPECT_EQ(offers[0]["installedVersion"], "0.1.0");
}

TEST(OptionalDependencies, UnavailableOptionalNeverBreaksMandatoryPlan) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(optionalCatalog(json::array({"missing"})));
    auto plan = json::parse(lib.resolveDependenciesJson(R"(["blockchain_ui"])"));
    ASSERT_EQ(plan.size(), 2u);
    for (const auto& entry : plan) EXPECT_FALSE(entry.contains("error"));
    auto offers = offersIn(plan);
    ASSERT_EQ(offers.size(), 1u);
    EXPECT_TRUE(offers[0].contains("error"));
}

TEST(OptionalDependencies, OptionalWithUnavailableRequiredDependencyIsUnavailable) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(optionalCatalog(json::array({"storage"}), json::array({"missing"})));
    auto plan = json::parse(lib.resolveDependenciesJson(R"(["blockchain_ui"])"));
    ASSERT_EQ(plan.size(), 2u);
    auto offers = offersIn(plan);
    ASSERT_EQ(offers.size(), 1u);
    EXPECT_TRUE(offers[0].contains("error"));
}

TEST(OptionalDependencies, SelectingOfferIncludesItsRequiredDependencies) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(optionalCatalog(json::array({"storage"}), json::array({"helper"})));
    json inputs = json::array({"blockchain_ui"});
    auto initial = json::parse(lib.resolveDependenciesJson(inputs.dump()));
    inputs.push_back(offersIn(initial)[0]["request"]);
    auto plan = json::parse(lib.resolveDependenciesJson(inputs.dump()));
    ASSERT_EQ(plan.size(), 4u);
    std::map<std::string, size_t> at;
    for (size_t i = 0; i < plan.size(); ++i) at[plan[i]["name"].get<std::string>()] = i;
    EXPECT_LT(at.at("helper"), at.at("storage"));
    // The requested app's closure comes first, so a failing optional cannot stop it.
    EXPECT_LT(at.at("blockchain_ui"), at.at("storage"));
    // The selected optional is still listed as an offer.
    ASSERT_EQ(offersIn(plan).size(), 1u);
    EXPECT_EQ(offersIn(plan)[0]["name"], "storage");
    for (const auto& entry : plan)
        if (entry.contains("dependencyGraph"))
            EXPECT_EQ(entry["dependencyGraph"]["storage"], json::array({"helper"}));
}

TEST(OptionalDependencies, SelectedOptionalRequiredChildOffersNestedOptionals) {
    auto f = optionalCatalog(json::array({"storage"}), json::array({"helper"}));
    auto index = json::parse(f->indexJson);
    index["packages"][3]["versions"][0]["manifest"]["optional_dependencies"] = json::array({"missing"});
    f->indexJson = index.dump();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    auto initial = json::parse(lib.resolveDependenciesJson(R"(["blockchain_ui"])"));
    json inputs = json::array({"blockchain_ui", offersIn(initial)[0]["request"]});
    auto plan = json::parse(lib.resolveDependenciesJson(inputs.dump()));
    json nested;
    for (const auto& offer : offersIn(plan)) if (offer["name"] == "missing") nested = offer;
    ASSERT_FALSE(nested.is_null());
    EXPECT_EQ(nested["requiredBy"], "helper");
    EXPECT_TRUE(nested.contains("error"));
}

TEST(OptionalDependencies, ExplicitVersionPinDoesNotOfferOptionalsOfANewerRelease) {
    auto f = optionalCatalog();
    auto index = json::parse(f->indexJson);
    index["packages"][0]["versions"][0]["manifest"]["optional_dependencies"] = json::array({"helper"});
    f->indexJson = index.dump();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    auto plan = json::parse(lib.resolveDependenciesJson(
        R"(["blockchain_ui",{"name":"blockchain_module","version":"0.1.0"}])"));
    auto offers = offersIn(plan);
    ASSERT_EQ(offers.size(), 1u);
    EXPECT_EQ(offers[0]["name"], "storage");
}

TEST(OptionalDependencies, RequiredPackageIsNotAlsoOfferedAsOptional) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(optionalCatalog());
    auto plan = json::parse(lib.resolveDependenciesJson(R"(["blockchain_ui","storage"])"));
    EXPECT_TRUE(offersIn(plan).empty());
}

TEST(OptionalDependencies, SelectedPackagesInstallBeforeConsumersEvenWhenBothAreExplicit) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(optionalCatalog(json::array({"storage", "helper"}), json::array({"helper"})));
    auto plan = json::parse(lib.resolveDependenciesJson(R"(["blockchain_ui","helper","storage"])"));
    std::map<std::string, size_t> positions;
    for (size_t i = 0; i < plan.size(); ++i) positions[plan[i]["name"].get<std::string>()] = i;
    EXPECT_LT(positions.at("helper"), positions.at("storage"));
    EXPECT_LT(positions.at("blockchain_module"), positions.at("blockchain_ui"));
}

namespace {
// A catalog from {name, version, hash, deps, optional deps} rows.
std::shared_ptr<MockFetcher> catalogOf(const std::vector<std::tuple<std::string, std::string, json, json>>& rows) {
    auto f = catalogFetcher("blockchain_module");
    auto index = json::parse(f->indexJson);
    index["packages"] = json::array();
    std::map<std::string, json> byName;
    for (const auto& [name, version, deps, optional] : rows) {
        auto v = makeVersion(version.c_str(), (name + "@" + version).c_str(), deps);
        v["manifest"]["name"] = name;
        if (!optional.is_null()) v["manifest"]["optional_dependencies"] = optional;
        byName[name].push_back(v);
    }
    for (auto& [name, versions] : byName)
        index["packages"].push_back({{"name", name}, {"versions", versions}});
    f->indexJson = index.dump();
    return f;
}
}

TEST(OptionalDependencies, InstalledDependencyDoesNotReplaceThePlannedManifest) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(catalogOf({
        {"S", "1.0.0", json::array({"F", json{{"name", "C"}, {"version", "^2.0.0"}}, "E"}), nullptr},
        {"E", "1.0.0", json::array({"C"}), nullptr},
        {"F", "1.0.0", json::array(), nullptr},
        {"C", "2.0.0", json::array({"F"}), json::array({"O20"})},
        {"C", "1.5.0", json::array(), json::array({"O15"})},
        {"O20", "1.0.0", json::array(), nullptr},
        {"O15", "1.0.0", json::array(), nullptr},
    }));
    auto plan = json::parse(lib.resolveDependenciesJson(R"(["S"])", R"([{"name":"C","version":"1.5.0"}])"));
    std::map<std::string, size_t> at;
    for (size_t i = 0; i < plan.size(); ++i) at[plan[i]["name"].get<std::string>()] = i;
    EXPECT_LT(at.at("F"), at.at("C"));
    const auto offers = offersIn(plan);
    ASSERT_EQ(offers.size(), 1u);
    EXPECT_EQ(offers[0]["name"], "O20");
}

TEST(OptionalDependencies, OfferConflictingWithAPlannedVersionIsUnavailable) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(catalogOf({
        {"S", "1.0.0", json::array({"M"}), json::array({"O"})},
        {"M", "1.0.0", json::array({json{{"name", "D"}, {"version", "^1.0.0"}}}), nullptr},
        {"O", "1.0.0", json::array({json{{"name", "D"}, {"version", "^2.0.0"}}}), nullptr},
        {"D", "1.0.0", json::array(), nullptr},
        {"D", "2.0.0", json::array(), nullptr},
    }));
    const auto offers = offersIn(json::parse(lib.resolveDependenciesJson(R"(["S"])")));
    ASSERT_EQ(offers.size(), 1u);
    EXPECT_TRUE(offers[0].contains("error"));
}

TEST(OptionalDependencies, OfferFallsBackToAnOlderReleaseWhoseClosureResolves) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(catalogOf({
        {"S", "1.0.0", json::array(), json::array({"O"})},
        {"O", "2.0.0", json::array({"missing"}), nullptr},
        {"O", "1.0.0", json::array(), nullptr},
    }));
    const auto offers = offersIn(json::parse(lib.resolveDependenciesJson(R"(["S"])")));
    ASSERT_EQ(offers.size(), 1u);
    EXPECT_FALSE(offers[0].contains("error"));
    EXPECT_EQ(offers[0]["version"], "1.0.0");
    EXPECT_EQ(offers[0]["request"]["rootHash"], "O@1.0.0");
}

TEST(OptionalDependencies, MalformedOptionalEntryIsReportedAsUnavailable) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(catalogOf({
        {"S", "1.0.0", json::array(), json::array({json{{"name", "O"}, {"signer", ""}}})},
        {"O", "1.0.0", json::array(), nullptr},
    }));
    const auto offers = offersIn(json::parse(lib.resolveDependenciesJson(R"(["S"])")));
    ASSERT_EQ(offers.size(), 1u);
    EXPECT_EQ(offers[0]["name"], "O");
    EXPECT_TRUE(offers[0].contains("error"));
}

TEST(OptionalDependencies, VanishedOptionalSelectionDoesNotFailTheRequiredPlan) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(catalogOf({
        {"S", "1.0.0", json::array({"A"}), json::array({"O"})},
        {"A", "1.0.0", json::array(), nullptr},
        {"O", "1.0.0", json::array(), nullptr},
    }));
    const auto stale = json{{"name", "O"}, {"version", "1.0.0"}, {"rootHash", "gone"}, {"optional", true}};
    auto plan = json::parse(lib.resolveDependenciesJson(json::array({"S", stale}).dump()));
    for (const auto& entry : plan) EXPECT_FALSE(entry.contains("error"));
    EXPECT_EQ(resolvedVersions(plan.dump()).count("A"), 1u);
    EXPECT_EQ(resolvedVersions(plan.dump()).count("O"), 0u);
    // Without the marker the same request is still a hard error.
    auto pinned = stale; pinned.erase("optional");
    plan = json::parse(lib.resolveDependenciesJson(json::array({"S", pinned}).dump()));
    EXPECT_TRUE(plan.back().contains("error"));
}

TEST(OptionalDependencies, OfferRequestsAreMarkedOptional) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(optionalCatalog());
    const auto offers = offersIn(json::parse(lib.resolveDependenciesJson(R"(["blockchain_ui"])")));
    ASSERT_EQ(offers.size(), 1u);
    EXPECT_EQ(offers[0]["request"]["optional"], true);
}

TEST(OptionalDependencies, GraphReachesOffersBelowInstalledDependencies) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(catalogOf({
        {"S", "1.0.0", json::array({"I"}), nullptr},
        {"I", "1.0.0", json::array({"J"}), nullptr},
        {"J", "1.0.0", json::array({"K"}), nullptr},
        {"K", "1.0.0", json::array(), json::array({"Q"})},
        {"Q", "1.0.0", json::array(), nullptr},
    }));
    auto plan = json::parse(lib.resolveDependenciesJson(R"(["S"])",
        R"([{"name":"I","version":"1.0.0"},{"name":"J","version":"1.0.0"},{"name":"K","version":"1.0.0"}])"));
    const auto offers = offersIn(plan);
    ASSERT_EQ(offers.size(), 1u);
    EXPECT_EQ(offers[0]["requiredBy"], "K");
    json graph;
    for (const auto& entry : plan) if (entry.contains("dependencyGraph")) graph = entry["dependencyGraph"];
    EXPECT_EQ(graph["J"], json::array({"K"}));
}

// ─── Semver matcher ───────────────────────────────────────────────────────────
// These are pure tests — no network involved.

TEST(Semver, ExactAndComparator) {
    using lgpd::PackageDownloaderLib;
    EXPECT_TRUE (PackageDownloaderLib::semverMatches("1.2.3",     "1.2.3"));
    EXPECT_FALSE(PackageDownloaderLib::semverMatches("1.2.3",     "1.2.4"));
    EXPECT_TRUE (PackageDownloaderLib::semverMatches(">=1.0.0",   "1.2.3"));
    EXPECT_TRUE (PackageDownloaderLib::semverMatches(">=1.0.0",   "9.0.0"));
    EXPECT_FALSE(PackageDownloaderLib::semverMatches(">=2.0.0",   "1.99.0"));
    EXPECT_TRUE (PackageDownloaderLib::semverMatches("<2.0.0",    "1.99.0"));
}

TEST(Semver, CaretAndTilde) {
    using lgpd::PackageDownloaderLib;
    EXPECT_TRUE (PackageDownloaderLib::semverMatches("^1.2.3",    "1.9.9"));
    EXPECT_FALSE(PackageDownloaderLib::semverMatches("^1.2.3",    "2.0.0"));
    EXPECT_TRUE (PackageDownloaderLib::semverMatches("^0.2.3",    "0.2.9"));
    EXPECT_FALSE(PackageDownloaderLib::semverMatches("^0.2.3",    "0.3.0"));
    EXPECT_TRUE (PackageDownloaderLib::semverMatches("~1.2.3",    "1.2.9"));
    EXPECT_FALSE(PackageDownloaderLib::semverMatches("~1.2.3",    "1.3.0"));
}

TEST(Semver, WildcardAndConjunction) {
    using lgpd::PackageDownloaderLib;
    EXPECT_TRUE (PackageDownloaderLib::semverMatches("*",          "9.9.9"));
    EXPECT_TRUE (PackageDownloaderLib::semverMatches("1.x",        "1.5.0"));
    EXPECT_FALSE(PackageDownloaderLib::semverMatches("1.x",        "2.0.0"));
    EXPECT_TRUE (PackageDownloaderLib::semverMatches(">=1.0 <2.0", "1.5.0"));
    EXPECT_FALSE(PackageDownloaderLib::semverMatches(">=1.0 <2.0", "2.0.1"));
    // Alternation
    EXPECT_TRUE (PackageDownloaderLib::semverMatches("1.x || 2.x", "2.3.4"));
    EXPECT_FALSE(PackageDownloaderLib::semverMatches("1.x || 2.x", "3.0.0"));
}

// REGRESSION. Ranges must not pull in pre-releases nobody asked for.
//
// The old hand-rolled matcher had no pre-release rule, so `^1.0.0` matched
// `2.0.0-alpha`: an unreleased alpha of the *next major* satisfied a caret range
// on 1.x and could be resolved as a dependency. Matching now goes through the
// shared implementation in logos-package, which enforces the npm rule — a range
// only sees pre-releases if it names one at the same major.minor.patch.
TEST(Semver, RangesDoNotMatchUnrequestedPreReleases) {
    using lgpd::PackageDownloaderLib;
    EXPECT_FALSE(PackageDownloaderLib::semverMatches("^1.0.0",  "2.0.0-alpha"));
    EXPECT_FALSE(PackageDownloaderLib::semverMatches("^1.0.0",  "1.5.0-beta.1"));
    EXPECT_FALSE(PackageDownloaderLib::semverMatches(">=1.0.0", "1.0.0-rc.1"));
    EXPECT_FALSE(PackageDownloaderLib::semverMatches("*",       "1.0.0-alpha"));

    // ...but an opted-in range still resolves them.
    EXPECT_TRUE (PackageDownloaderLib::semverMatches("^1.0.0-rc.1", "1.0.0-rc.2"));
    EXPECT_TRUE (PackageDownloaderLib::semverMatches("^1.0.0-rc.1", "1.0.0"));
}

// ─── Resolver ranking ────────────────────────────────────────────────────────

// REGRESSION. The resolver picked the matching candidate with the newest
// `releasedAt`, which is not the highest version. A 1.2.1 hotfix backported
// after 2.0.0 shipped has a newer timestamp but is an older version — and it won.
TEST(Ranking, HighestVersionBeatsLaterPublishedLowerVersion) {
    using lgpd::PackageDownloaderLib;
    // 2.0.0 released Jan; 1.2.1 backported in March. 2.0.0 must still win.
    EXPECT_FALSE(PackageDownloaderLib::outranks("1.2.1", "2026-03-01T00:00:00Z",
                                                "2.0.0", "2026-01-01T00:00:00Z"));
    EXPECT_TRUE (PackageDownloaderLib::outranks("2.0.0", "2026-01-01T00:00:00Z",
                                                "1.2.1", "2026-03-01T00:00:00Z"));
}

TEST(Ranking, ReleasedAtOnlyBreaksTiesBetweenEqualVersions) {
    using lgpd::PackageDownloaderLib;
    // Same version republished (e.g. a different rootHash, or a second repo):
    // the newer publish wins.
    EXPECT_TRUE (PackageDownloaderLib::outranks("1.0.0", "2026-02-01T00:00:00Z",
                                                "1.0.0", "2026-01-01T00:00:00Z"));
    EXPECT_FALSE(PackageDownloaderLib::outranks("1.0.0", "2026-01-01T00:00:00Z",
                                                "1.0.0", "2026-02-01T00:00:00Z"));
}

TEST(Ranking, PreReleaseRanksBelowItsRelease) {
    using lgpd::PackageDownloaderLib;
    EXPECT_FALSE(PackageDownloaderLib::outranks("1.0.0-rc.1", "2026-03-01T00:00:00Z",
                                                "1.0.0",      "2026-01-01T00:00:00Z"));
    // ...and rc.11 outranks rc.2, which a string compare gets backwards.
    EXPECT_TRUE (PackageDownloaderLib::outranks("1.0.0-rc.11", "2026-01-01T00:00:00Z",
                                                "1.0.0-rc.2",  "2026-01-01T00:00:00Z"));
}

// ─── Resolver: top-level pin wins over a transitive re-resolve (issue 2) ──────

// REGRESSION. A module that is BOTH explicitly pinned at top level AND a
// dependency of another pinned package must resolve to ONE entry, at the pin —
// not a second entry at the newest catalog version. The duplicate newest-copy
// is what made the app-manager version dropdown snap back to the latest release.
TEST(Resolver, TopLevelPinNotReResolvedAsTransitiveDep) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(catalogFetcher(json{{"name", "blockchain_module"}, {"version", "*"}}));

    // The app-manager pins BOTH the app and the module (both top-level inputs).
    const std::string input = json::array({
        json{{"name", "blockchain_ui"},     {"version", "0.1.0"}},
        json{{"name", "blockchain_module"}, {"version", "0.1.0"}},
    }).dump();

    const std::string raw = lib.resolveDependenciesJson(input);
    const auto byName = resolvedVersions(raw);

    ASSERT_EQ(byName.count("blockchain_module"), 1u) << "raw resolver output: " << raw;
    // Exactly one entry, and it's the pinned 0.1.0 — NOT a duplicate 0.2.0.
    EXPECT_EQ(byName.at("blockchain_module"), (std::vector<std::string>{"0.1.0"}))
        << "pinned module was re-resolved to newest as a transitive dep; raw: " << raw;
}

// Control: with the module NOT pinned at top level, it still resolves
// transitively to the newest matching version (normal behaviour preserved).
TEST(Resolver, UnpinnedTransitiveDepStillResolvesToNewest) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(catalogFetcher(json{{"name", "blockchain_module"}, {"version", "*"}}));

    const std::string input = json::array({
        json{{"name", "blockchain_ui"}, {"version", "0.1.0"}},
    }).dump();

    const auto byName = resolvedVersions(lib.resolveDependenciesJson(input));
    ASSERT_EQ(byName.count("blockchain_module"), 1u);
    EXPECT_EQ(byName.at("blockchain_module"), (std::vector<std::string>{"0.2.0"}));
}

// The resolver's output doubles as an install plan, so it carries each pick's
// size — what lets a caller show a denominator before any bytes move.
TEST(Resolver, ResolvedEntryCarriesAdvertisedSize) {
    auto f = std::make_shared<MockFetcher>();
    f->repoJson = json{{"schemaVersion", 1}, {"name", "test"}, {"displayName", "Test"},
                       {"indexUrl", kIndexUrl}, {"trustedSigners", json::array()}}.dump();
    json v = makeVersion("1.0.0", "h_sized", json::array());
    v["manifest"]["name"] = "sized_module";
    v["size"] = 17083080;
    f->indexJson = json{
        {"schemaVersion", 2}, {"repositoryName", "test"},
        {"packages", json::array({
            json{{"name", "sized_module"}, {"versions", json::array({v})}},
        })},
    }.dump();

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    const auto out = json::parse(lib.resolveDependenciesJson(
        json::array({json{{"name", "sized_module"}}}).dump()));

    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].value("size", std::uint64_t{0}), 17083080u);
}

// A catalog predating the field must still resolve, reporting 0 rather than
// dropping the entry or producing a garbage denominator.
TEST(Resolver, MissingSizeResolvesToZeroNotAnError) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(catalogFetcher(json{{"name", "blockchain_module"}, {"version", "*"}}));

    const auto out = json::parse(lib.resolveDependenciesJson(
        json::array({json{{"name", "blockchain_ui"}, {"version", "0.1.0"}}}).dump()));

    ASSERT_FALSE(out.empty());
    for (const auto& e : out) {
        ASSERT_FALSE(e.contains("error")) << "resolver failed: " << e.dump();
        EXPECT_EQ(e.value("size", std::uint64_t{999}), 0u)
            << "absent size should read as 0, not the fallback";
    }
}

// ─── ProgressThrottle ────────────────────────────────────────────────────────
//
// Time is injected, so these are deterministic — no sleeping, no flake.

TEST(ProgressThrottle, FirstSampleAlwaysPasses) {
    lgpd::ProgressThrottle t(200);
    EXPECT_TRUE(t.shouldEmit(0, 1000, 0));
}

TEST(ProgressThrottle, RateLimitsWithinTheInterval) {
    lgpd::ProgressThrottle t(200);
    ASSERT_TRUE(t.shouldEmit(0, 1000, 0));
    EXPECT_FALSE(t.shouldEmit(100, 1000, 50));
    EXPECT_FALSE(t.shouldEmit(200, 1000, 199));
    EXPECT_TRUE(t.shouldEmit(300, 1000, 200)) << "interval elapsed";
    EXPECT_FALSE(t.shouldEmit(400, 1000, 250));
    EXPECT_TRUE(t.shouldEmit(500, 1000, 400));
}

TEST(ProgressThrottle, DropsSamplesCarryingNoNewBytes) {
    lgpd::ProgressThrottle t(200);
    ASSERT_TRUE(t.shouldEmit(500, 1000, 0));
    // A stalled transfer must not emit a stream of identical events.
    EXPECT_FALSE(t.shouldEmit(500, 1000, 1000));
    EXPECT_FALSE(t.shouldEmit(499, 1000, 2000)) << "counters must never go backwards";
    EXPECT_TRUE(t.shouldEmit(501, 1000, 3000));
}

TEST(ProgressThrottle, CompletionAlwaysPassesEvenInsideTheInterval) {
    lgpd::ProgressThrottle t(200);
    ASSERT_TRUE(t.shouldEmit(0, 1000, 0));
    EXPECT_FALSE(t.shouldEmit(500, 1000, 10));
    EXPECT_TRUE(t.shouldEmit(1000, 1000, 11));
}

TEST(ProgressThrottle, UnknownTotalStillRateLimitsAndNeverFakesCompletion) {
    lgpd::ProgressThrottle t(200);
    ASSERT_TRUE(t.shouldEmit(0, 0, 0));
    // total == 0 is "size unknown"; reading received >= total as complete
    // would let every sample bypass the rate limit.
    EXPECT_FALSE(t.shouldEmit(100, 0, 10));
    EXPECT_TRUE(t.shouldEmit(200, 0, 300));
}

TEST(ProgressThrottle, ResetLetsASecondTransportStartOverFromZero) {
    lgpd::ProgressThrottle t(200);
    ASSERT_TRUE(t.shouldEmit(0, 1000, 0));
    ASSERT_TRUE(t.shouldEmit(900, 1000, 300));
    t.reset();
    EXPECT_TRUE(t.shouldEmit(10, 1000, 400));
    EXPECT_TRUE(t.shouldEmit(200, 1000, 700));
}

// ─── downloadPackage progress plumbing ───────────────────────────────────────

namespace {

// Replays a scripted sequence of (received, total) samples the way libcurl
// would. Delivered back-to-back, so anything the caller sees survived the
// rate limit.
class ProgressFetcher : public MockFetcher {
public:
    using Sample = std::pair<std::uint64_t, std::uint64_t>;

    explicit ProgressFetcher(std::vector<Sample> script)
        : m_script(std::move(script)) {}

    lgpd::FetchResult getToFile(const std::string&, const std::string& path,
                                const lgpd::ProgressFn& onProgress) override {
        std::ofstream(path, std::ios::binary) << "not a real lgx";
        if (onProgress)
            for (const auto& s : m_script) onProgress(s.first, s.second);
        return {true, {}};
    }

private:
    std::vector<Sample> m_script;
};

// Overrides ONLY the two-argument getToFile, like every pre-existing Fetcher
// implementation.
class LegacyOnlyFetcher : public MockFetcher {
public:
    bool called = false;
    lgpd::FetchResult getToFile(const std::string&, const std::string& path) override {
        called = true;
        std::ofstream(path, std::ios::binary) << "not a real lgx";
        return {true, {}};
    }
};

// A one-package catalog whose single version advertises `size`.
template <typename F>
std::shared_ptr<F> sizedFetcher(std::uint64_t advertisedSize, F* seed) {
    std::shared_ptr<F> f(seed);
    f->repoJson = json{{"schemaVersion", 1}, {"name", "test"}, {"displayName", "Test"},
                       {"indexUrl", kIndexUrl}, {"trustedSigners", json::array()}}.dump();
    json v = makeVersion("1.0.0", "h_dl", json::array());
    v["manifest"]["name"] = "dl_module";
    v["size"] = advertisedSize;
    f->indexJson = json{
        {"schemaVersion", 2}, {"repositoryName", "test"},
        {"packages", json::array({
            json{{"name", "dl_module"}, {"versions", json::array({v})}},
        })},
    }.dump();
    return f;
}

}  // namespace

// The download itself fails afterwards — the served bytes are not a valid
// .lgx — deliberately: progress must be reported DURING the transfer, before
// the verdict is known.
TEST(DownloadProgress, ReportsByteCountsAndRateLimitsOnTheWayOut) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(sizedFetcher(4096, new ProgressFetcher(
        {{0, 4096}, {2048, 4096}, {4096, 4096}})));

    std::vector<std::pair<std::uint64_t, std::uint64_t>> samples;
    std::string err;
    lib.downloadPackage("", "dl_module", err, "", "", "",
                        [&](std::uint64_t received, std::uint64_t total) {
                            samples.emplace_back(received, total);
                        });

    // First and completing survive; the mid-transfer one lands inside the
    // rate-limit window.
    ASSERT_EQ(samples.size(), 2u);
    EXPECT_EQ(samples[0], (std::pair<std::uint64_t, std::uint64_t>{0, 4096}));
    EXPECT_EQ(samples[1], (std::pair<std::uint64_t, std::uint64_t>{4096, 4096}));
}

// A chunked response reports dltotal == 0; the catalog's size stands in so
// the UI still gets a denominator.
TEST(DownloadProgress, AdvertisedSizeSubstitutesForAnUnknownTransportTotal) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(sizedFetcher(9999, new ProgressFetcher(
        {{0, 0}, {512, 0}, {9999, 0}})));

    std::vector<std::pair<std::uint64_t, std::uint64_t>> samples;
    std::string err;
    lib.downloadPackage("", "dl_module", err, "", "", "",
                        [&](std::uint64_t received, std::uint64_t total) {
                            samples.emplace_back(received, total);
                        });

    ASSERT_FALSE(samples.empty());
    for (const auto& s : samples)
        EXPECT_EQ(s.second, 9999u)
            << "unknown transport total should fall back to the catalog size";
    // The substituted denominator must also drive completion detection, or
    // the final sample is rate-limited away and the bar stalls.
    EXPECT_EQ(samples.back().first, 9999u);
}

// With neither a transport total nor a catalog size, `total` stays 0 rather
// than being faked into something divisible.
TEST(DownloadProgress, TotalStaysZeroWhenNobodyKnowsTheSize) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(sizedFetcher(0, new ProgressFetcher({{0, 0}, {512, 0}})));

    std::vector<std::uint64_t> totals;
    std::string err;
    lib.downloadPackage("", "dl_module", err, "", "", "",
                        [&](std::uint64_t, std::uint64_t total) {
                            totals.push_back(total);
                        });

    ASSERT_EQ(totals.size(), 1u);
    EXPECT_EQ(totals.front(), 0u) << "no size anywhere must stay 0, not be "
                                     "substituted with the absent catalog size";
}

// A throwing sink must cost a progress sample, never the download — and
// never the process. In production the sink is called from inside a libcurl
// C callback, where letting an exception unwind is undefined behaviour.
TEST(DownloadProgress, AThrowingSinkDoesNotBreakTheDownload) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(sizedFetcher(4096, new ProgressFetcher(
        {{0, 4096}, {2048, 4096}, {4096, 4096}})));

    int calls = 0;
    std::string err;
    // Reaching verifyDownloadAgainstIndex at all proves the transfer ran to
    // completion rather than being torn down by the throw.
    lib.downloadPackage("", "dl_module", err, "", "", "",
                        [&](std::uint64_t, std::uint64_t) {
                            ++calls;
                            throw std::runtime_error("sink blew up");
                        });

    EXPECT_GT(calls, 0) << "the sink must actually have been called";
    EXPECT_NE(err.find("verification"), std::string::npos)
        << "download should fail on the bad .lgx, not on the throwing sink; err=" << err;
}

// A Fetcher implementing only the two-argument getToFile must still be
// driven, and the download must still succeed — it reports nothing past the
// 0-byte sample every attempt starts with.
TEST(DownloadProgress, FetcherWithoutProgressSupportStillDownloads) {
    auto* seed = new LegacyOnlyFetcher();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(sizedFetcher(4096, seed));

    std::vector<std::pair<std::uint64_t, std::uint64_t>> samples;
    std::string err;
    lib.downloadPackage("", "dl_module", err, "", "", "",
                        [&](std::uint64_t received, std::uint64_t total) {
                            samples.emplace_back(received, total);
                        });

    EXPECT_TRUE(seed->called) << "the legacy overload must still be reached";
    ASSERT_EQ(samples.size(), 1u);
    EXPECT_EQ(samples[0], (std::pair<std::uint64_t, std::uint64_t>{0, 4096}));
}

// ─── Repository registry (in-memory) ─────────────────────────────────────────

TEST(Registry, DefaultIsPresentWhenEnabled) {
    lgpd::PackageDownloaderLib lib;
    auto repos = lib.registry().list();
    ASSERT_FALSE(repos.empty());
    EXPECT_TRUE(repos.front().isDefault);
    EXPECT_TRUE(repos.front().enabled);
}

TEST(Registry, MutationsRequireConfig) {
    lgpd::PackageDownloaderLib lib;
    auto err = lib.registry().addRepository("https://example.com/logos-repo.json");
    EXPECT_FALSE(err.empty());
    // remove of the default also requires a config-backed registry
    err = lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl);
    EXPECT_FALSE(err.empty());
}

// The disabled default stays in list() marked enabled=false so Settings can
// render it as a toggled-off row rather than silently dropping it. The
// defaultDisabled config flag remains authoritative for catalog participation.
TEST(Registry, DisableDefaultKeepsInListMarkedDisabled) {
    fs::path cfg = fs::temp_directory_path() / ("lgpd_test_cfg_" + std::to_string(std::rand()) + ".json");
    {
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(std::make_shared<MockFetcher>());  // offline: turning it off reads it first
        auto err = lib.registry().setEnabled(lgpd::kDefaultRepositoryUrl, false);
        EXPECT_TRUE(err.empty()) << err;
        auto repos = lib.registry().list();
        ASSERT_EQ(repos.size(), 1u);
        EXPECT_TRUE(repos.front().isDefault);
        EXPECT_FALSE(repos.front().enabled);
    }
    ASSERT_TRUE(fs::exists(cfg));
    {
        // Config on disk carries defaultDisabled: true.
        std::ifstream in(cfg);
        json j; in >> j;
        EXPECT_TRUE(j.value("defaultDisabled", false));

        lgpd::PackageDownloaderLib lib2(cfg.string());
        auto repos = lib2.registry().list();
        ASSERT_EQ(repos.size(), 1u);
        EXPECT_TRUE(repos.front().isDefault);
        EXPECT_FALSE(repos.front().enabled);
    }
    std::error_code ec; fs::remove(cfg, ec);
}

// removeRepository on the default URL is a hard delete — the row leaves
// list() entirely, and the caller must re-add by URL to restore it.
// Disable (setEnabled) is a separate state — see
// DisableDefaultKeepsInListMarkedDisabled above.
TEST(Registry, RemoveDefaultOmitsFromListAndReAddRestoresIt) {
    fs::path cfg = fs::temp_directory_path() / ("lgpd_test_rm_" + std::to_string(std::rand()) + ".json");
    auto mock = std::make_shared<MockFetcher>();
    mock->repoJson = json{{"schemaVersion", 1}, {"name", "test"},
                          {"displayName", "Test"}, {"indexUrl", kIndexUrl},
                          {"trustedSigners", json::array()}}.dump();
    mock->indexJson = json{{"schemaVersion", 2}, {"repositoryName", "test"},
                           {"packages", json::array()}}.dump();
    {
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(mock);
        {
            auto repos = lib.registry().list();
            ASSERT_EQ(repos.size(), 1u);
            EXPECT_TRUE(repos.front().enabled);
        }

        auto err = lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl);
        EXPECT_TRUE(err.empty()) << err;
        EXPECT_TRUE(lib.registry().list().empty());

        // Re-removing an already-removed default returns "not registered"
        // (parity with a user repo that isn't present).
        err = lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl);
        EXPECT_FALSE(err.empty());
        EXPECT_NE(err.find("not registered"), std::string::npos);

        // Toggling a removed default is also an error — the caller must
        // re-add first.
        err = lib.registry().setEnabled(lgpd::kDefaultRepositoryUrl, false);
        EXPECT_FALSE(err.empty());
        EXPECT_NE(err.find("not registered"), std::string::npos);

        // Re-add by the hardcoded default URL restores present + enabled.
        err = lib.registry().addRepository(lgpd::kDefaultRepositoryUrl);
        EXPECT_TRUE(err.empty()) << err;
        {
            auto repos = lib.registry().list();
            ASSERT_EQ(repos.size(), 1u);
            EXPECT_TRUE(repos.front().isDefault);
            EXPECT_TRUE(repos.front().enabled);
            EXPECT_EQ(repos.front().url, lgpd::kDefaultRepositoryUrl);
        }

        // Adding again while present-and-enabled is rejected.
        err = lib.registry().addRepository(lgpd::kDefaultRepositoryUrl);
        EXPECT_FALSE(err.empty());
        EXPECT_NE(err.find("already registered"), std::string::npos);
    }
    // Persistence: remove-then-reload — the fresh client sees an empty list.
    {
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(mock);
        {
            auto repos = lib.registry().list();
            ASSERT_EQ(repos.size(), 1u);
            EXPECT_TRUE(repos.front().enabled);
        }
        auto err = lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl);
        EXPECT_TRUE(err.empty()) << err;
    }
    {
        lgpd::PackageDownloaderLib lib2(cfg.string());
        lib2.setFetcher(mock);
        EXPECT_TRUE(lib2.registry().list().empty());

        auto err = lib2.registry().addRepository(lgpd::kDefaultRepositoryUrl);
        EXPECT_TRUE(err.empty()) << err;
        auto after = lib2.registry().list();
        ASSERT_EQ(after.size(), 1u);
        EXPECT_TRUE(after.front().isDefault);
        EXPECT_TRUE(after.front().enabled);
    }
    std::error_code ec; fs::remove(cfg, ec);
}

// User (external) repo lifecycle: add → disable → enable → remove → re-add.
// Covers the symmetry with the default's flags — a disable keeps the row
// in list() with enabled=false; a remove takes it out; a re-add restores
// it with enabled=true. Duplicate add is rejected.
TEST(Registry, UserRepoLifecycle) {
    fs::path cfg = fs::temp_directory_path() / ("lgpd_test_user_" + std::to_string(std::rand()) + ".json");
    const std::string url = "https://example.com/ext/logos-repo.json";

    // A URL-agnostic fetcher: any logos-repo.json request gets the same
    // repo manifest; any request to that manifest's indexUrl gets an empty
    // package list. This keeps the mock small and covers both the default
    // URL and the user URL added below.
    class AllUrlsFetcher : public lgpd::Fetcher {
    public:
        std::string repoJson;
        std::string indexJson;
        bool canHandle(const std::string&) const override { return false; }
        lgpd::FetchResult get(const std::string& u, std::string& out) override {
            if (u == kIndexUrl) {
                out = indexJson;
                return {true, {}};
            }

            // Any logos-repo.json variant, including the default.
            out = repoJson; return {true, {}};
        }
        lgpd::FetchResult getToFile(const std::string&, const std::string&) override {
            return {false, "not served"};
        }
    };
    auto mock = std::make_shared<AllUrlsFetcher>();
    mock->repoJson = json{{"schemaVersion", 1}, {"name", "ext"},
                          {"displayName", "External"}, {"indexUrl", kIndexUrl},
                          {"trustedSigners", json::array()}}.dump();
    mock->indexJson = json{{"schemaVersion", 2}, {"repositoryName", "ext"},
                           {"packages", json::array()}}.dump();
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(mock);

    // Add.
    auto err = lib.registry().addRepository(url);
    ASSERT_TRUE(err.empty()) << err;
    {
        auto repos = lib.registry().list();
        ASSERT_EQ(repos.size(), 2u);   // default + user
        // User row is the second one (default is first).
        EXPECT_EQ(repos[1].url, url);
        EXPECT_TRUE(repos[1].enabled);
        EXPECT_FALSE(repos[1].isDefault);
    }

    // Add-duplicate.
    err = lib.registry().addRepository(url);
    EXPECT_FALSE(err.empty());
    EXPECT_NE(err.find("already registered"), std::string::npos);

    // Disable keeps in list, flips enabled=false.
    err = lib.registry().setEnabled(url, false);
    ASSERT_TRUE(err.empty()) << err;
    {
        auto repos = lib.registry().list();
        ASSERT_EQ(repos.size(), 2u);
        EXPECT_EQ(repos[1].url, url);
        EXPECT_FALSE(repos[1].enabled);
    }

    // Enable again.
    err = lib.registry().setEnabled(url, true);
    ASSERT_TRUE(err.empty()) << err;
    EXPECT_TRUE(lib.registry().list().at(1).enabled);

    // Remove drops it from the list.
    err = lib.registry().removeRepository(url);
    ASSERT_TRUE(err.empty()) << err;
    ASSERT_EQ(lib.registry().list().size(), 1u);
    EXPECT_TRUE(lib.registry().list().front().isDefault);

    // Removing again reports not-registered.
    err = lib.registry().removeRepository(url);
    EXPECT_FALSE(err.empty());
    EXPECT_NE(err.find("not registered"), std::string::npos);

    // setEnabled on an absent user repo also errors.
    err = lib.registry().setEnabled(url, true);
    EXPECT_FALSE(err.empty());
    EXPECT_NE(err.find("not registered"), std::string::npos);

    // Re-adding the same URL after remove works (enabled=true again).
    err = lib.registry().addRepository(url);
    ASSERT_TRUE(err.empty()) << err;
    {
        auto repos = lib.registry().list();
        ASSERT_EQ(repos.size(), 2u);
        EXPECT_EQ(repos[1].url, url);
        EXPECT_TRUE(repos[1].enabled);
    }

    // Add rejects malformed URLs.
    err = lib.registry().addRepository("");
    EXPECT_FALSE(err.empty());
    EXPECT_NE(err.find("empty"), std::string::npos);
    err = lib.registry().addRepository("http://example.com/insecure/logos-repo.json");
    EXPECT_FALSE(err.empty());
    EXPECT_NE(err.find("https"), std::string::npos);

    std::error_code ec; fs::remove(cfg, ec);
}

// Re-adding a disabled (but not removed) default clears the disabled flag —
// the "add" action means "present and enabled", regardless of prior state.
TEST(Registry, AddDefaultWhileDisabledClearsDisabledFlag) {
    fs::path cfg = fs::temp_directory_path() / ("lgpd_test_ad_" + std::to_string(std::rand()) + ".json");
    auto mock = std::make_shared<MockFetcher>();
    mock->repoJson = json{{"schemaVersion", 1}, {"name", "logos-modules-official"},
                          {"displayName", "Logos Official"}, {"indexUrl", kIndexUrl},
                          {"trustedSigners", json::array()}}.dump();
    mock->indexJson = json{{"schemaVersion", 2}, {"repositoryName", "logos-modules-official"},
                           {"packages", json::array()}}.dump();
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(mock);
    auto err = lib.registry().setEnabled(lgpd::kDefaultRepositoryUrl, false);
    ASSERT_TRUE(err.empty()) << err;
    ASSERT_EQ(lib.registry().list().size(), 1u);
    ASSERT_FALSE(lib.registry().list().front().enabled);

    err = lib.registry().addRepository(lgpd::kDefaultRepositoryUrl);
    EXPECT_TRUE(err.empty()) << err;
    auto after = lib.registry().list();
    ASSERT_EQ(after.size(), 1u);
    EXPECT_TRUE(after.front().enabled);
    std::error_code ec; fs::remove(cfg, ec);
}

// Regression: add-back after remove is atomic. If the metadata fetch fails,
// addRepository returns the resolveError and the persistent state stays
// exactly as it was — otherwise the default lands in list() as an "unnamed
// repository" row with resolveError set, which never contributes to the
// catalog (getCatalogJson skips repos with resolveError) yet is persisted.
TEST(Registry, AddDefaultAfterRemoveIsAtomicOnFetchFailure) {
    fs::path cfg = fs::temp_directory_path() / ("lgpd_test_ad_atomic_" + std::to_string(std::rand()) + ".json");

    // Prime with a successful fetch so the default is fully hydrated first.
    auto working = std::make_shared<MockFetcher>();
    working->repoJson = json{{"schemaVersion", 1}, {"name", "logos-modules-official"},
                             {"displayName", "Logos Official"}, {"indexUrl", kIndexUrl},
                             {"trustedSigners", json::array()}}.dump();
    working->indexJson = json{{"schemaVersion", 2}, {"repositoryName", "logos-modules-official"},
                              {"packages", json::array()}}.dump();
    {
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(working);
        // Force a resolve so metadata caches populate, then remove the default.
        (void)lib.registry().refresh();
        auto err = lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl);
        ASSERT_TRUE(err.empty()) << err;
        ASSERT_TRUE(lib.registry().list().empty());
    }

    // Reload in a fresh process with the network down. Simulates the
    // reported bug scenario: last session persisted defaultRemoved=true,
    // this session's startup refresh skipped the default, and the user's
    // re-add attempt hits a transient fetch failure.
    //
    // MockFetcher's default `get()` returns TRUE for the default URL even
    // when its body is empty, which trips the parse path instead of the
    // fetch path. Use an override that returns false to actually simulate
    // "network unreachable".
    class NoNetworkFetcher : public lgpd::Fetcher {
    public:
        bool canHandle(const std::string&) const override { return false; }
        lgpd::FetchResult get(const std::string&, std::string&) override {
            return {false, "network unreachable"};
        }
        lgpd::FetchResult getToFile(const std::string&, const std::string&) override {
            return {false, "network unreachable"};
        }
    };
    auto failing = std::make_shared<NoNetworkFetcher>();
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(failing);
    ASSERT_TRUE(lib.registry().list().empty());   // still removed

    auto err = lib.registry().addRepository(lgpd::kDefaultRepositoryUrl);
    EXPECT_FALSE(err.empty()) << "add-back must fail when refresh fails";
    EXPECT_NE(err.find("fetch failed"), std::string::npos)
        << "expected fetch-failure error, got: " << err;

    // Critical: persistent state is unchanged. list() is still empty,
    // defaultRemoved is still true on disk, and no half-hydrated default
    // row is exposed to the UI.
    EXPECT_TRUE(lib.registry().list().empty())
        << "list() must not contain a half-hydrated default row";
    {
        std::ifstream in(cfg);
        json j; in >> j;
        EXPECT_TRUE(j.value("defaultRemoved", false))
            << "defaultRemoved must remain true after a failed add-back";
    }

    // Fixing the network and retrying succeeds — the row comes back fully
    // populated (name + displayName from the fetched logos-repo.json), and
    // the config now reflects the restored state.
    lib.setFetcher(working);
    err = lib.registry().addRepository(lgpd::kDefaultRepositoryUrl);
    EXPECT_TRUE(err.empty()) << err;
    auto after = lib.registry().list();
    ASSERT_EQ(after.size(), 1u);
    EXPECT_TRUE(after.front().isDefault);
    EXPECT_TRUE(after.front().enabled);
    EXPECT_EQ(after.front().name,        "logos-modules-official");
    EXPECT_EQ(after.front().displayName, "Logos Official");
    EXPECT_TRUE(after.front().resolveError.empty());
    std::error_code ec; fs::remove(cfg, ec);
}

// Successful add-back hydrates the default row — name + displayName come
// from the fetched logos-repo.json, not from empty defaults. This is the
// counterpart to the atomicity test above: it pins the observable state
// after a successful restore, so a regression that leaves fields empty
// even on success would fail here.
TEST(Registry, AddDefaultAfterRemoveHydratesRow) {
    fs::path cfg = fs::temp_directory_path() / ("lgpd_test_ad_hyd_" + std::to_string(std::rand()) + ".json");
    auto mock = std::make_shared<MockFetcher>();
    mock->repoJson = json{{"schemaVersion", 1}, {"name", "logos-modules-official"},
                          {"displayName", "Logos Official"}, {"indexUrl", kIndexUrl},
                          {"trustedSigners", json::array()}}.dump();
    mock->indexJson = json{{"schemaVersion", 2}, {"repositoryName", "logos-modules-official"},
                           {"packages", json::array()}}.dump();
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(mock);
    // Remove first so we're exercising the add-back path, not just an add.
    auto err = lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl);
    ASSERT_TRUE(err.empty()) << err;
    ASSERT_TRUE(lib.registry().list().empty());

    err = lib.registry().addRepository(lgpd::kDefaultRepositoryUrl);
    EXPECT_TRUE(err.empty()) << err;
    auto repos = lib.registry().list();
    ASSERT_EQ(repos.size(), 1u);
    EXPECT_TRUE(repos.front().isDefault);
    EXPECT_TRUE(repos.front().enabled);
    // The row is hydrated — name + displayName populated from the fetched
    // logos-repo.json. Empty here would render as "(unnamed repository)"
    // in the UI and gate the row out of getCatalogJson.
    EXPECT_EQ(repos.front().name,        "logos-modules-official");
    EXPECT_EQ(repos.front().displayName, "Logos Official");
    EXPECT_TRUE(repos.front().resolveError.empty());
    std::error_code ec; fs::remove(cfg, ec);
}

// refresh() must not try to fetch the default when it has been removed —
// the row is gone from list() so a fetch would only produce a phantom
// error the user can't clear. Disabled default is NOT skipped: user
// repos already refresh regardless of enabled state, and the disabled
// default needs its metadata to render in the UI.
TEST(Registry, RefreshSkipsRemovedDefault) {
    auto failing = std::make_shared<MockFetcher>();
    failing->repoJson.clear();
    failing->indexJson.clear();

    fs::path cfg = fs::temp_directory_path() / ("lgpd_test_ref_r_" + std::to_string(std::rand()) + ".json");
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(failing);
    auto err = lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl);
    ASSERT_TRUE(err.empty()) << err;
    err = lib.registry().refresh();
    EXPECT_TRUE(err.empty()) << "refresh reported errors for a removed default: " << err;
    std::error_code ec; fs::remove(cfg, ec);
}

// Regression: disable + restart used to leave the default row unnamed.
// Sequence: config on disk carries defaultDisabled=true from a previous
// session. On this session's startup, refresh() must fetch the default
// (previously it skipped disabled repos, leaving name/displayName/indexUrl
// empty for the whole session — a subsequent setEnabled only flips the
// flag without triggering a refresh, so the row rendered as an "unnamed
// repository" that toggling couldn't fix).
TEST(Registry, RefreshHydratesDisabledDefaultOnStartup) {
    fs::path cfg = fs::temp_directory_path() / ("lgpd_test_dr_" + std::to_string(std::rand()) + ".json");
    auto mock = std::make_shared<MockFetcher>();
    mock->repoJson = json{{"schemaVersion", 1}, {"name", "logos-modules-official"},
                          {"displayName", "Logos Official"}, {"indexUrl", kIndexUrl},
                          {"trustedSigners", json::array()}}.dump();
    mock->indexJson = json{{"schemaVersion", 2}, {"repositoryName", "logos-modules-official"},
                           {"packages", json::array()}}.dump();

    // Session 1: disable and quit.
    {
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(mock);
        auto err = lib.registry().setEnabled(lgpd::kDefaultRepositoryUrl, false);
        ASSERT_TRUE(err.empty()) << err;
    }
    // Config persisted defaultDisabled=true (no runtime fields).
    {
        std::ifstream in(cfg);
        json j; in >> j;
        ASSERT_TRUE(j.value("defaultDisabled", false));
    }

    // Session 2: fresh instance sees defaultDisabled=true. defaultRepo's
    // name/displayName start empty (Impl() ctor state). After refresh they
    // MUST be populated even though the repo is disabled.
    lgpd::PackageDownloaderLib lib2(cfg.string());
    lib2.setFetcher(mock);
    ASSERT_EQ(lib2.registry().list().size(), 1u);
    EXPECT_FALSE(lib2.registry().list().front().enabled);
    // Before refresh, name is empty (nothing has fetched yet).
    EXPECT_EQ(lib2.registry().list().front().name, "");

    auto err = lib2.registry().refresh();
    EXPECT_TRUE(err.empty()) << err;

    auto after = lib2.registry().list();
    ASSERT_EQ(after.size(), 1u);
    EXPECT_FALSE(after.front().enabled) << "disabled state must survive refresh";
    EXPECT_EQ(after.front().name,        "logos-modules-official");
    EXPECT_EQ(after.front().displayName, "Logos Official");
    EXPECT_TRUE(after.front().resolveError.empty());

    // Re-enabling now is instant — the row is already hydrated, so
    // setEnabled just flips the flag; no re-fetch needed.
    err = lib2.registry().setEnabled(lgpd::kDefaultRepositoryUrl, true);
    EXPECT_TRUE(err.empty()) << err;
    auto enabled = lib2.registry().list();
    ASSERT_EQ(enabled.size(), 1u);
    EXPECT_TRUE(enabled.front().enabled);
    EXPECT_EQ(enabled.front().displayName, "Logos Official");
    std::error_code ec; fs::remove(cfg, ec);
}

// ─── Repository source ───────────────────────────────────────────────────────
//
// `displayName` is remote-supplied and not unique, so UIs disambiguate with
// the source parsed out of the URL. The lib reports those as facts; deciding
// when to surface them is the UI's call and is tested there.

TEST(Registry, SourceFieldsSplitAGitHubUrl) {
    fs::path cfg = fs::temp_directory_path() / ("lgpd_src_gh_" + std::to_string(std::rand()) + ".json");
    auto mock = std::make_shared<MockFetcher>();
    mock->repoJson = repoManifest("logos-modules-official", "Logos Official");
    mock->indexJson = json{{"schemaVersion", 2}, {"repositoryName", "x"},
                           {"packages", json::array()}}.dump();
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(mock);

    const auto r = repoByUrl(lib, lgpd::kDefaultRepositoryUrl);
    EXPECT_EQ(r.value("sourceOwner", ""), "logos-co");
    EXPECT_EQ(r.value("sourceRepo",  ""), "logos-modules-release");
    EXPECT_EQ(r.value("sourceHost",  ""), "raw.githubusercontent.com");
    std::error_code ec; fs::remove(cfg, ec);
}

// The real-world case: a fork whose logos-repo.json is byte-identical to the
// official one, so `name`, `displayName` AND `indexUrl` all collide. Only the
// URL separates them, which is why the source fields exist.
TEST(Registry, SourceOwnerSeparatesAForkClaimingTheSameName) {
    fs::path cfg = fs::temp_directory_path() / ("lgpd_src_fork_" + std::to_string(std::rand()) + ".json");
    const std::string forkUrl =
        "https://raw.githubusercontent.com/0x-r4bbit/logos-modules-release-upstream/main/logos-repo.json";

    auto mock = std::make_shared<MockFetcher>();
    mock->repoJson = repoManifest("logos-modules-official", "Logos Official");
    mock->indexJson = json{{"schemaVersion", 2}, {"repositoryName", "x"},
                           {"packages", json::array()}}.dump();
    mock->byUrl[forkUrl] = repoManifest("logos-modules-official", "Logos Official");

    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(mock);
    const auto err = lib.registry().addRepository(forkUrl);
    ASSERT_TRUE(err.empty()) << err;

    const auto def  = repoByUrl(lib, lgpd::kDefaultRepositoryUrl);
    const auto fork = repoByUrl(lib, forkUrl);
    // Every name field collides...
    EXPECT_EQ(def.value("displayName", ""), fork.value("displayName", ""));
    EXPECT_EQ(def.value("name", ""),        fork.value("name", ""));
    // ...and the source is what still tells them apart.
    EXPECT_EQ(def.value("sourceOwner", ""),  "logos-co");
    EXPECT_EQ(fork.value("sourceOwner", ""), "0x-r4bbit");
    EXPECT_EQ(fork.value("sourceRepo", ""),  "logos-modules-release-upstream");
    std::error_code ec; fs::remove(cfg, ec);
}

// Off GitHub there is no owner/repo to parse. Both come back empty and the
// host carries the identification — UIs fall back to it.
TEST(Registry, SourceOwnerIsEmptyOffGitHubAndHostCarriesIt) {
    fs::path cfg = fs::temp_directory_path() / ("lgpd_src_host_" + std::to_string(std::rand()) + ".json");
    const std::string url = "https://packages.acme.dev/logos/logos-repo.json";

    auto mock = std::make_shared<MockFetcher>();
    mock->repoJson = repoManifest("logos-modules-official", "Logos Official");
    mock->indexJson = json{{"schemaVersion", 2}, {"repositoryName", "x"},
                           {"packages", json::array()}}.dump();
    mock->byUrl[url] = repoManifest("acme-internal", "Internal Tools");

    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(mock);
    ASSERT_TRUE(lib.registry().addRepository(url).empty());

    const auto r = repoByUrl(lib, url);
    EXPECT_EQ(r.value("sourceOwner", ""), "");
    EXPECT_EQ(r.value("sourceRepo",  ""), "");
    EXPECT_EQ(r.value("sourceHost",  ""), "packages.acme.dev");
    std::error_code ec; fs::remove(cfg, ec);
}

TEST(Catalog, ReturnsJsonArrayWhenNoNetwork) {
    // No real network is required because the lib lazy-fetches per repo
    // and degrades to empty results on failure.
    lgpd::PackageDownloaderLib lib;
    json catalog;
    ASSERT_NO_THROW(catalog = json::parse(lib.getCatalogJson()));
    EXPECT_TRUE(catalog.is_array());
}

TEST(Catalog, IconUrlIsConstructedFromTopLevelIconAndIndexUrl) {
    auto f = std::make_shared<MockFetcher>();
    f->repoJson = json{{"schemaVersion", 1}, {"name", "test"}, {"displayName", "Test"},
                       {"indexUrl", kIndexUrl}, {"trustedSigners", json::array()}}.dump();
    json v = makeVersion("0.1.0", "h_010", json::array());
    v["manifest"]["name"] = "widget";
    v["manifest"]["icon"] = "assets/icon.png";  // legacy relative path
    v["icon"] = {                                // schema-v2 top-level object
        {"path", "26fa06d3.png"},
        {"sha256", "26fa06d3"},
        {"size", 7375},
    };
    f->indexJson = json{
        {"schemaVersion", 2}, {"repositoryName", "test"},
        {"packages", json::array({
            json{{"name", "widget"}, {"versions", json::array({v})}},
        })},
    }.dump();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    auto catalog = json::parse(lib.getCatalogJson());
    ASSERT_EQ(catalog.size(), 1u);
    // dirname("https://test.local/index.json") + "/26fa06d3.png"
    EXPECT_EQ(catalog[0].value("icon", ""),
              "https://test.local/26fa06d3.png");
}

TEST(Catalog, IconAbsentWhenNoTopLevelIcon) {
    auto f = std::make_shared<MockFetcher>();
    f->repoJson = json{{"schemaVersion", 1}, {"name", "test"}, {"displayName", "Test"},
                       {"indexUrl", kIndexUrl}, {"trustedSigners", json::array()}}.dump();
    json v = makeVersion("0.1.0", "h_010", json::array());
    v["manifest"]["name"] = "widget";
    v["manifest"]["icon"] = "assets/icon.png";
    // deliberately NO top-level v["icon"]
    f->indexJson = json{
        {"schemaVersion", 2}, {"repositoryName", "test"},
        {"packages", json::array({
            json{{"name", "widget"}, {"versions", json::array({v})}},
        })},
    }.dump();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    auto catalog = json::parse(lib.getCatalogJson());
    ASSERT_EQ(catalog.size(), 1u);
    EXPECT_FALSE(catalog[0].contains("icon"));
}

TEST(Catalog, ArrayValuedProvidesKeepsTheWholeRepo) {
    auto f = std::make_shared<MockFetcher>();
    f->repoJson = json{{"schemaVersion", 1}, {"name", "test"}, {"displayName", "Test"},
                       {"indexUrl", kIndexUrl}, {"trustedSigners", json::array()}}.dump();
    const json provides = json::array({ json{{"intent", "evm.rpc.configure"}} });
    json withIntents = makeVersion("0.1.0", "h_010", json::array());
    withIntents["manifest"]["name"] = "widget";
    withIntents["manifest"]["provides"] = provides;
    json plain = makeVersion("0.1.0", "h_020", json::array());
    plain["manifest"]["name"] = "gadget";
    f->indexJson = json{
        {"schemaVersion", 2}, {"repositoryName", "test"},
        {"packages", json::array({
            json{{"name", "widget"}, {"versions", json::array({withIntents})}},
            json{{"name", "gadget"}, {"versions", json::array({plain})}},
        })},
    }.dump();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    auto catalog = json::parse(lib.getCatalogJson());
    // `provides` is an array; reading it as a string threw and the catch
    // around the loop swallowed every package in the repo, not just this one.
    ASSERT_EQ(catalog.size(), 2u);
    EXPECT_EQ(catalog[0]["provides"], provides);
    EXPECT_EQ(catalog[1]["provides"], json::array());
}

TEST(Catalog, AMalformedFieldCostsOnlyItsOwnPackage) {
    auto f = std::make_shared<MockFetcher>();
    f->repoJson = json{{"schemaVersion", 1}, {"name", "test"}, {"displayName", "Test"},
                       {"indexUrl", kIndexUrl}, {"trustedSigners", json::array()}}.dump();
    json bad = makeVersion("0.1.0", "h_010", json::array());
    bad["manifest"]["name"] = "widget";
    bad["manifest"]["display_name"] = json::array({"not", "a", "string"});
    json good = makeVersion("0.1.0", "h_020", json::array());
    good["manifest"]["name"] = "gadget";
    f->indexJson = json{
        {"schemaVersion", 2}, {"repositoryName", "test"},
        {"packages", json::array({
            json{{"name", "widget"}, {"versions", json::array({bad})}},
            json{{"name", "gadget"}, {"versions", json::array({good})}},
        })},
    }.dump();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    auto catalog = json::parse(lib.getCatalogJson());
    ASSERT_EQ(catalog.size(), 1u);
    EXPECT_EQ(catalog[0].value("name", ""), "gadget");
}

TEST(Catalog, ScopedByNameWorksBeforeAnExplicitRefresh) {
    auto f = std::make_shared<MockFetcher>();
    f->repoJson = json{{"schemaVersion", 1}, {"name", "test"}, {"displayName", "Test"},
                       {"indexUrl", kIndexUrl}, {"trustedSigners", json::array()}}.dump();
    json v = makeVersion("0.1.0", "h_010", json::array());
    v["manifest"]["name"] = "widget";
    f->indexJson = json{
        {"schemaVersion", 2}, {"repositoryName", "test"},
        {"packages", json::array({
            json{{"name", "widget"}, {"versions", json::array({v})}},
        })},
    }.dump();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    // Both the name and the indexUrl come from logos-repo.json, so a lookup
    // that runs before metadata resolution matches nothing / fetches nothing.
    auto byName = json::parse(lib.getCatalogForRepoJson("test"));
    ASSERT_EQ(byName.size(), 1u);
    EXPECT_EQ(byName[0].value("name", ""), "widget");
}

// ─── Dependency signer pin ────────────────────────────────────────────────────
//
// A dependency's `signer` field DISAMBIGUATES among same-named candidates:
// "of the several packages called `bm` in the merged catalog, I mean the one
// this identity published". It is NOT an authorization. Matching a pin does
// not make a package installable — that decision is the install-time
// trust-anchor policy in logos-package-manager, which rejects a package no
// ACTIVE anchor validates. The two checks live in different processes, run at
// different times, and neither substitutes for the other; these tests cover
// only the first.
//
// The property under test is one-directional: a pin can only ever SHRINK the
// candidate set. It must never widen it, and it must never be a route to the
// candidates that carry no signature at all.

namespace {

constexpr const char* kGoodDid  = "did:jwk:eyJrdHkiOiJPS1AiLCJnb29kIn0";
constexpr const char* kOtherDid = "did:jwk:eyJrdHkiOiJPS1AiLCJvdGhlciJ9";

// One row of the `bm` package's version list. `signature` is placed verbatim
// into the catalog entry; a null means the key is absent entirely, which is
// what every one of the 49 versions in the live official catalog looks like.
struct SignerRow {
    std::string version;
    json        signature;
};

// A catalog holding one package `bm` with the given versions, and optionally a
// package `app` @0.1.0 whose MANIFEST declares `appDep` as a dependency. The
// two shapes exercise the resolver's two entry paths: the caller-supplied
// top-level array, and a transitive entry read out of a catalog-embedded
// manifest. Only the first is ever seen by `lgx verify`, so the second is the
// one with no upstream validation whatsoever — both must be covered.
std::shared_ptr<MockFetcher> signerCatalogFetcher(const std::vector<SignerRow>& rows,
                                                  const json& appDep = json()) {
    auto f = std::make_shared<MockFetcher>();
    f->repoJson = json{{"schemaVersion", 1}, {"name", "test"}, {"displayName", "Test"},
                       {"indexUrl", kIndexUrl}, {"trustedSigners", json::array()}}.dump();

    json versions = json::array();
    for (const auto& r : rows) {
        const std::string hash = "h_bm_" + r.version;
        json v = makeVersion(r.version.c_str(), hash.c_str(), json::array());
        v["manifest"]["name"] = "bm";
        if (!r.signature.is_null()) v["signature"] = r.signature;
        versions.push_back(std::move(v));
    }

    json packages = json::array({ json{{"name", "bm"}, {"versions", versions}} });
    if (!appDep.is_null()) {
        json app = makeVersion("0.1.0", "h_app_010", json::array({appDep}));
        app["manifest"]["name"] = "app";
        app["manifest"]["type"] = "ui_qml";
        packages.push_back(json{{"name", "app"}, {"versions", json::array({app})}});
    }

    f->indexJson = json{{"schemaVersion", 2}, {"repositoryName", "test"},
                        {"packages", packages}}.dump();
    return f;
}

std::vector<std::string> resolverErrors(const std::string& raw) {
    std::vector<std::string> errs;
    for (const auto& e : json::parse(raw))
        if (e.contains("error")) errs.push_back(e.value("error", ""));
    return errs;
}

// bm 2.0.0 signed by the good key, bm 1.0.0 with no signature at all. This is
// the shape that makes an empty pin dangerous: the newest release is signed
// and an OLDER one is not, so "select the unsigned rows" is also "downgrade".
std::vector<SignerRow> signedNewUnsignedOld() {
    return { {"2.0.0", json{{"did", kGoodDid}, {"sig", "deadbeef"}}},
             {"1.0.0", json()} };
}

}  // namespace

// ── ABSENT: no pin declared, no filtering ────────────────────────────────────

TEST(SignerPin, AbsentPinDoesNotFilterAndResolvesTheNewest) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(signerCatalogFetcher(signedNewUnsignedOld()));
    const std::string raw = lib.resolveDependenciesJson(json::array({
        json{{"name", "bm"}}
    }).dump());
    const auto byName = resolvedVersions(raw);
    ASSERT_EQ(byName.count("bm"), 1u) << raw;
    EXPECT_EQ(byName.at("bm"), (std::vector<std::string>{"2.0.0"})) << raw;
    EXPECT_TRUE(resolverErrors(raw).empty()) << raw;
}

// ── MATCHING: the pin selects that signer's release ──────────────────────────

TEST(SignerPin, MatchingPinSelectsThatSignersRelease) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(signerCatalogFetcher(signedNewUnsignedOld()));
    const std::string raw = lib.resolveDependenciesJson(json::array({
        json{{"name", "bm"}, {"signer", kGoodDid}}
    }).dump());
    const auto byName = resolvedVersions(raw);
    ASSERT_EQ(byName.count("bm"), 1u) << raw;
    EXPECT_EQ(byName.at("bm"), (std::vector<std::string>{"2.0.0"})) << raw;
}

// A pin genuinely DISAMBIGUATES: with the newest release published by someone
// else, the pin picks the older one its signer published rather than the newest.
TEST(SignerPin, MatchingPinPicksItsSignersOlderReleaseOverAnotherSignersNewer) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(signerCatalogFetcher({
        {"2.0.0", json{{"did", kOtherDid}, {"sig", "beef"}}},
        {"1.0.0", json{{"did", kGoodDid},  {"sig", "cafe"}}},
    }));
    const std::string raw = lib.resolveDependenciesJson(json::array({
        json{{"name", "bm"}, {"signer", kGoodDid}}
    }).dump());
    const auto byName = resolvedVersions(raw);
    ASSERT_EQ(byName.count("bm"), 1u) << raw;
    EXPECT_EQ(byName.at("bm"), (std::vector<std::string>{"1.0.0"})) << raw;
}

// ── NON-MATCHING: an error, never a fallback ─────────────────────────────────

TEST(SignerPin, NonMatchingPinIsAnErrorAndResolvesNothing) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(signerCatalogFetcher(signedNewUnsignedOld()));
    const std::string raw = lib.resolveDependenciesJson(json::array({
        json{{"name", "bm"}, {"signer", kOtherDid}}
    }).dump());
    EXPECT_EQ(resolvedVersions(raw).count("bm"), 0u)
        << "an unmatched pin fell back to some other candidate; raw: " << raw;
    ASSERT_FALSE(resolverErrors(raw).empty()) << raw;
    EXPECT_NE(resolverErrors(raw)[0].find("no candidate matches"), std::string::npos) << raw;
}

// ── EMPTY: rejected, and never a route to the unsigned candidates ────────────

// REGRESSION (B1). `"signer": ""` used to parse clean with the option ENGAGED
// holding "". findBest compared it against each candidate's `signature.did`,
// and an unsigned row yields "" — so the pin matched exactly the rows with NO
// signature and skipped every signed one. Against this catalog it resolved the
// unsigned, older 1.0.0 over the signed 2.0.0, with no error and exit 0.
TEST(SignerPin, EmptyPinIsRejectedAndNeverSelectsAnUnsignedRelease) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(signerCatalogFetcher(signedNewUnsignedOld()));
    const std::string raw = lib.resolveDependenciesJson(json::array({
        json{{"name", "bm"}, {"signer", ""}}
    }).dump());
    EXPECT_EQ(resolvedVersions(raw).count("bm"), 0u)
        << "empty signer pin resolved a candidate (the unsigned one); raw: " << raw;
    ASSERT_FALSE(resolverErrors(raw).empty())
        << "empty signer pin was accepted silently; raw: " << raw;
    EXPECT_NE(resolverErrors(raw)[0].find("signer"), std::string::npos) << raw;
}

// The same pin arriving through the OTHER entry path. A transitive dep comes
// out of a catalog-embedded manifest, which the downloader never runs
// Manifest::validate() on — so logos-package's did:jwk regex, the one gate
// that would have caught this, never sees it.
TEST(SignerPin, EmptyPinInATransitiveManifestIsReportedNotSilentlyHonoured) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(signerCatalogFetcher(signedNewUnsignedOld(),
                                        json{{"name", "bm"}, {"signer", ""}}));
    const std::string raw = lib.resolveDependenciesJson(json::array({
        json{{"name", "app"}}
    }).dump());
    EXPECT_EQ(resolvedVersions(raw).count("bm"), 0u)
        << "empty signer pin in a manifest resolved the unsigned release; raw: " << raw;
    ASSERT_FALSE(resolverErrors(raw).empty())
        << "a dependency entry that cannot be parsed was dropped, not reported; raw: " << raw;
    EXPECT_NE(resolverErrors(raw)[0].find("signer"), std::string::npos) << raw;
}

// ── MALFORMED: null, non-string, not a did:jwk ───────────────────────────────
//
// All three used to fall through `&& j["signer"].is_string()` and leave the
// dep UNPINNED — a declared constraint silently widened to "anything", which
// is the one outcome a pin exists to prevent.

TEST(SignerPin, NullPinIsRejectedRatherThanTreatedAsUnpinned) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(signerCatalogFetcher(signedNewUnsignedOld()));
    const std::string raw = lib.resolveDependenciesJson(json::array({
        json{{"name", "bm"}, {"signer", nullptr}}
    }).dump());
    EXPECT_EQ(resolvedVersions(raw).count("bm"), 0u) << raw;
    ASSERT_FALSE(resolverErrors(raw).empty())
        << "null signer silently widened the pin to unconstrained; raw: " << raw;
}

TEST(SignerPin, NonStringPinIsRejectedRatherThanTreatedAsUnpinned) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(signerCatalogFetcher(signedNewUnsignedOld()));
    const std::string raw = lib.resolveDependenciesJson(json::array({
        json{{"name", "bm"}, {"signer", 42}}
    }).dump());
    EXPECT_EQ(resolvedVersions(raw).count("bm"), 0u) << raw;
    ASSERT_FALSE(resolverErrors(raw).empty())
        << "non-string signer silently widened the pin to unconstrained; raw: " << raw;
    EXPECT_NE(resolverErrors(raw)[0].find("signer"), std::string::npos) << raw;
}

TEST(SignerPin, MalformedDidPinIsRejected) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(signerCatalogFetcher(signedNewUnsignedOld()));
    for (const char* bad : { "GOODKEY", "did:key:abc", "did:jwk:", "did:jwk:has space" }) {
        const std::string raw = lib.resolveDependenciesJson(json::array({
            json{{"name", "bm"}, {"signer", bad}}
        }).dump());
        EXPECT_EQ(resolvedVersions(raw).count("bm"), 0u) << bad << " -> " << raw;
        const auto errs = resolverErrors(raw);
        ASSERT_FALSE(errs.empty()) << "malformed pin '" << bad << "' was accepted; raw: " << raw;
        // It must fail AS A MALFORMED PIN. Falling through to "no candidate
        // matches" is the wrong diagnosis -- it blames the catalog for not
        // carrying a signer that could never have been spelled that way, and
        // it is indistinguishable from the case where the pin is well-formed
        // and the publisher simply has not released yet.
        EXPECT_EQ(errs[0].find("no candidate matches"), std::string::npos)
            << "malformed pin '" << bad << "' was diagnosed as a catalog miss; raw: " << raw;
        EXPECT_NE(errs[0].find("signer"), std::string::npos) << raw;
    }
}

// ── The invariant, at the comparison itself ──────────────────────────────────
//
// parseDep refuses an empty pin, but that is input validation on one call
// path. signerPinMatches is the property, sitting next to the comparison it
// constrains, so a ParsedDep built some other way cannot reopen the hole.

TEST(SignerPin, PinNeverMatchesACandidateWithNoOrEmptySignerDid) {
    using lgpd::PackageDownloaderLib;
    // An unsigned candidate (empty DID) matches NOTHING — not a real pin...
    EXPECT_FALSE(PackageDownloaderLib::signerPinMatches(kGoodDid, ""));
    // ...and not an empty one. This is B1 stated as a property: an empty pin
    // must never be the thing that selects the unsigned rows.
    EXPECT_FALSE(PackageDownloaderLib::signerPinMatches("", ""));
    EXPECT_FALSE(PackageDownloaderLib::signerPinMatches("", kGoodDid));
    // A real pin matches its own signer and nobody else's.
    EXPECT_TRUE (PackageDownloaderLib::signerPinMatches(kGoodDid, kGoodDid));
    EXPECT_FALSE(PackageDownloaderLib::signerPinMatches(kGoodDid, kOtherDid));
}

// ...and the same property through the resolver, for the two catalog shapes
// that produce an empty DID: no `signature` key, `"signature": {}`, and
// `"signature": {"did": ""}`.
TEST(SignerPin, PinFindsNoCandidateWhenEveryCandidateIsEffectivelyUnsigned) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(signerCatalogFetcher({
        {"3.0.0", json()},                        // no signature key
        {"2.0.0", json::object()},                // signature present, no did
        {"1.0.0", json{{"did", ""}}},             // did present, empty
    }));
    const std::string raw = lib.resolveDependenciesJson(json::array({
        json{{"name", "bm"}, {"signer", kGoodDid}}
    }).dump());
    EXPECT_EQ(resolvedVersions(raw).count("bm"), 0u)
        << "a pin matched an unsigned candidate; raw: " << raw;
    ASSERT_FALSE(resolverErrors(raw).empty()) << raw;
}

// ── The pin is not an authorization ──────────────────────────────────────────
//
// Nothing about matching a pin makes a package trusted. The resolver has no
// keyring, consults no anchor set, and a satisfied pin produces an ordinary
// resolved entry that the installer will still judge on its own terms. This
// test pins the SHAPE of that output so nobody later adds a "trusted" flag
// here and turns a self-asserted identity into an install decision.
TEST(SignerPin, ResolvedEntryCarriesNoTrustVerdict) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(signerCatalogFetcher(signedNewUnsignedOld()));
    const std::string raw = lib.resolveDependenciesJson(json::array({
        json{{"name", "bm"}, {"signer", kGoodDid}}
    }).dump());
    for (const auto& e : json::parse(raw)) {
        if (!e.contains("name")) continue;
        EXPECT_FALSE(e.contains("trusted"))    << raw;
        EXPECT_FALSE(e.contains("trusted_as")) << raw;
        EXPECT_FALSE(e.contains("verified"))   << raw;
    }
}

// ── Binding a DOWNLOADED FILE to the signer the catalog advertised ───────────
//
// A different question from the pin above, on different inputs. signerPinMatches
// compares two pieces of CATALOG metadata while choosing what to fetch;
// downloadedSignerBinds compares the catalog against the BYTES THAT ARRIVED.
//
// The term that was missing is `fileSignatureValid`. logos-package sets
// `signer_did` from manifest.sig BEFORE it runs the Ed25519 check
// (Package::verifySignature), so a DID read off a downloaded file is a CLAIM
// until that check passes — and the DID being claimed is published in the
// catalog for anyone to copy. The binding used to read `is_signed` and
// `signer_did` only, so a substituted package carrying a hand-written
// manifest.sig that merely NAMED the advertised DID bound successfully. No key
// required, and nothing downstream re-checks: package_manager under the default
// WARN policy installs a package whose signature failed... no. It refuses that
// one. What it does NOT refuse is the swap this binding exists to catch, which
// is the whole reason 2c is here at all.

TEST(DownloadedSignerBinding, AForgedSignatureNamingTheAdvertisedDidDoesNotBind) {
    using lgpd::PackageDownloaderLib;

    // The attack, stated exactly: signed=true (there IS a manifest.sig), the
    // DID inside it is the advertised one, and it does not verify.
    EXPECT_FALSE(PackageDownloaderLib::downloadedSignerBinds(
        /*fileSigned=*/true, /*fileSignatureValid=*/false, kGoodDid, kGoodDid))
        << "a manifest.sig that merely NAMES the advertised DID bound to the catalog";

    // The honest case still binds.
    EXPECT_TRUE(PackageDownloaderLib::downloadedSignerBinds(true, true, kGoodDid, kGoodDid));

    // ...and every other way of failing still fails.
    EXPECT_FALSE(PackageDownloaderLib::downloadedSignerBinds(false, false, "", kGoodDid))
        << "an unsigned substitute bound to a signed catalog entry";
    EXPECT_FALSE(PackageDownloaderLib::downloadedSignerBinds(true, true, kOtherDid, kGoodDid))
        << "a validly signed package by the WRONG publisher bound";
    EXPECT_FALSE(PackageDownloaderLib::downloadedSignerBinds(true, false, kOtherDid, kGoodDid));
    // An empty advertised DID binds nothing — the same shape of hole B1 was.
    EXPECT_FALSE(PackageDownloaderLib::downloadedSignerBinds(true, true, kGoodDid, ""));
    EXPECT_FALSE(PackageDownloaderLib::downloadedSignerBinds(true, true, "", ""));
}

namespace {

constexpr const char* storageUrl =
    "logos:logos.test:zDvZRwzm3g3mPcYu1NmDKV5jCccw4FZ83XKyu85AjSCg7gH7zQdL";
constexpr const char* uiDep = R"({"name":"blockchain_module","version":"*"})";
constexpr const char* lgxStorageUrl = "https://mirror.local/bm-0.2.0.lgx";
constexpr const char* legacyLgxStorageUrl = "https://test.local/0.2.0.lgx";
constexpr const char* repoUrl = "";
constexpr const char* packageName = "blockchain_module";
constexpr const char* version = "0.2.0";
constexpr const char* rootHash = "";
constexpr const char* outputDir = "";
constexpr const char* network = "logos.test";

class StorageFetcher : public lgpd::Fetcher {
public:
    // Define the network handled and if the mock should be a success or not.
    StorageFetcher(std::string network, bool succeed)
        : network_(std::move(network)), succeed_(succeed) {}

    // Keep track of the URLs that were requested to be fetched to file.
    std::vector<std::string> attempts;
    // Keep track of the URLs that were actually fetched to file.
    std::vector<std::string> fileGets;
    // Calls that ask the storage node, each one an IPC round trip in the module.
    mutable int nodeQueries = 0;

    bool canHandle(const std::string& url) const override {
        ++nodeQueries;
        return url.rfind("logos:" + network_ + ":", 0) == 0;
    }

    std::string network() const override {
        ++nodeQueries;
        return network_;
    }

    lgpd::FetchResult get(const std::string&, std::string&) override {
        return {false, "not served"};
    }

    lgpd::FetchResult getToFile(const std::string& url, const std::string&) override {
        attempts.push_back(url);

        if (!succeed_) {
            return {false, "storage node unreachable"};
        }

        fileGets.push_back(url);
        return {true, {}};
    }
private:
    std::string network_;
    bool succeed_;
};

class CancellingStorageFetcher : public StorageFetcher {
public:
    explicit CancellingStorageFetcher(bool& cancelled)
        : StorageFetcher(::network, false), cancelled_(cancelled) {}

    std::string pendingFile;

    lgpd::FetchResult getToFile(const std::string& url,
                                const std::string& path) override {
        attempts.push_back(url);
        pendingFile = path;
        std::ofstream(path, std::ios::binary) << "partial storage download";
        cancelled_ = true;
        return {false, "storage cancelled"};
    }

private:
    bool& cancelled_;
};

class CancellingHttpFetcher : public MockFetcher {
public:
    explicit CancellingHttpFetcher(bool& cancelled) : cancelled_(cancelled) {}

    bool receivedCancelCheck = false;
    std::string pendingFile;

    lgpd::FetchResult getToFile(const std::string& url, const std::string& path,
                                const lgpd::ProgressFn&,
                                const lgpd::CancelFn& isCancelled) override {
        fileGets.push_back(url);
        pendingFile = path;
        receivedCancelCheck = static_cast<bool>(isCancelled) && !isCancelled();
        std::ofstream(path, std::ios::binary) << "partial HTTPS download";
        cancelled_ = true;
        // A transport may finish at the same instant cancellation arrives.
        // The library must still remove the file instead of publishing it.
        return {true, {}};
    }

private:
    bool& cancelled_;
};

std::shared_ptr<MockFetcher> storageCatalogFetcher() {
    const json uiDepRangeJson = json::parse(uiDep);
    const json urlsJson = json::array({storageUrl, lgxStorageUrl});
    return catalogFetcher(uiDepRangeJson, urlsJson);
}

}

TEST(FetchSelection, StorageCidIsPreferredOverTheHttpsMirror) {
    auto http = storageCatalogFetcher();
    bool success = true;
    auto storage = std::make_shared<StorageFetcher>(network, success);

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.setStorageFetcher(storage);
    std::string err;
    lib.downloadPackage(repoUrl, packageName, err, version, rootHash, outputDir);

    EXPECT_EQ(storage->fileGets, std::vector<std::string>{storageUrl});
    EXPECT_TRUE(http->fileGets.empty());
}

TEST(FetchSelection, StorageCidIsPreferredWhenListedAfterTheHttpsMirror) {
    const json urlsJson = json::array({lgxStorageUrl, storageUrl});
    auto http = catalogFetcher(json::parse(uiDep), urlsJson);
    bool success = true;
    auto storage = std::make_shared<StorageFetcher>(network, success);

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.setStorageFetcher(storage);
    std::string err;
    lib.downloadPackage(repoUrl, packageName, err, version, rootHash, outputDir);

    EXPECT_EQ(storage->fileGets, std::vector<std::string>{storageUrl});
    EXPECT_TRUE(http->fileGets.empty());
}

TEST(FetchSelection, HttpsTakesOverWhenTheStorageDownloadFails) {
    auto http = storageCatalogFetcher();
    bool success = false;
    auto storage = std::make_shared<StorageFetcher>(network, success);

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.setStorageFetcher(storage);
    std::string err;
    lib.downloadPackage(repoUrl, packageName, err, version, rootHash, outputDir);

    EXPECT_EQ(storage->attempts, std::vector<std::string>{storageUrl});
    EXPECT_TRUE(storage->fileGets.empty());
    EXPECT_EQ(http->fileGets, std::vector<std::string>{lgxStorageUrl});
}

// The transport is reported before each attempt, and a 0-byte sample follows
// it: a Logos Storage download can sit at 0 bytes while it finds peers, and
// the user should know that is where it is.
TEST(FetchTransport, StorageIsReportedBeforeAnyByteArrives) {
    auto http = storageCatalogFetcher();
    bool success = true;
    auto storage = std::make_shared<StorageFetcher>(network, success);
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.setStorageFetcher(storage);

    std::vector<std::string> events;
    std::string err;
    lib.downloadPackage(repoUrl, packageName, err, version, rootHash, outputDir,
                        [&](std::uint64_t received, std::uint64_t) {
                            events.push_back("progress:" + std::to_string(received));
                        },
                        nullptr, {},
                        [&](const std::string& transport) {
                            events.push_back("transport:" + transport);
                        });

    ASSERT_GE(events.size(), 2u);
    EXPECT_EQ(events[0], "transport:logos");
    EXPECT_EQ(events[1], "progress:0");
    for (const std::string& e : events) EXPECT_NE(e, "transport:http");
}

// The fallback is visible: the transport changes, and progress starts over.
TEST(FetchTransport, AFallbackToHttpIsReportedAsASecondTransport) {
    auto http = storageCatalogFetcher();
    bool success = false;
    auto storage = std::make_shared<StorageFetcher>(network, success);
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.setStorageFetcher(storage);

    std::vector<std::string> transports;
    std::string err;
    lib.downloadPackage(repoUrl, packageName, err, version, rootHash, outputDir,
                        {}, nullptr, {},
                        [&](const std::string& transport) { transports.push_back(transport); });

    EXPECT_EQ(transports, (std::vector<std::string>{"logos", "http"}));
}

TEST(FetchTransport, HttpOnlyIsReportedOnce) {
    auto http = storageCatalogFetcher();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);

    std::vector<std::string> transports;
    std::string err;
    lib.downloadPackage(repoUrl, packageName, err, version, rootHash, outputDir,
                        {}, nullptr, {},
                        [&](const std::string& transport) { transports.push_back(transport); });

    EXPECT_EQ(transports, std::vector<std::string>{"http"});
}

TEST(DownloadCancellation, AlreadyCancelledSkipsMetadataAndTransfer) {
    auto http = storageCatalogFetcher();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);

    std::string err;
    const std::string path = lib.downloadPackage(
        repoUrl, packageName, err, version, rootHash, outputDir, {}, nullptr,
        [] { return true; });

    EXPECT_TRUE(path.empty());
    EXPECT_EQ(err, "download cancelled");
    EXPECT_TRUE(http->gets.empty());
    EXPECT_TRUE(http->fileGets.empty());
}

TEST(DownloadCancellation, CancelledStorageDoesNotFallBackToHttps) {
    auto http = storageCatalogFetcher();
    bool cancelled = false;
    auto storage = std::make_shared<CancellingStorageFetcher>(cancelled);
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.setStorageFetcher(storage);

    std::string err;
    const std::string path = lib.downloadPackage(
        repoUrl, packageName, err, version, rootHash, outputDir, {}, nullptr,
        [&] { return cancelled; });

    EXPECT_TRUE(path.empty());
    EXPECT_EQ(err, "download cancelled");
    EXPECT_EQ(storage->attempts, std::vector<std::string>{storageUrl});
    EXPECT_TRUE(http->fileGets.empty());
    EXPECT_FALSE(storage->pendingFile.empty());
    EXPECT_FALSE(fs::exists(storage->pendingFile));
}

TEST(DownloadCancellation, InFlightHttpsReceivesCancellationWithoutProgressSink) {
    bool cancelled = false;
    auto http = std::make_shared<CancellingHttpFetcher>(cancelled);
    auto catalog = storageCatalogFetcher();
    http->repoJson = catalog->repoJson;
    http->indexJson = catalog->indexJson;
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);

    std::string err;
    const std::string path = lib.downloadPackage(
        repoUrl, packageName, err, version, rootHash, outputDir, {}, nullptr,
        [&] { return cancelled; });

    EXPECT_TRUE(path.empty());
    EXPECT_EQ(err, "download cancelled");
    EXPECT_TRUE(http->receivedCancelCheck);
    EXPECT_EQ(http->fileGets, std::vector<std::string>{lgxStorageUrl});
    EXPECT_FALSE(http->pendingFile.empty());
    EXPECT_FALSE(fs::exists(http->pendingFile));
}

// file:// uses the same libcurl transfer callback as HTTPS, without an
// external server or certificate fixture. The cancellation check changes its
// answer only after the pre-flight check, so this proves libcurl invokes the
// callback even when there is no progress listener.
TEST(DownloadCancellation, CurlAbortsAndRemovesPartialFileWithoutProgressSink) {
    const fs::path src = fs::temp_directory_path() /
        ("lgpd_cancel_source_" + std::to_string(std::rand()) + ".bin");
    const fs::path dest = fs::temp_directory_path() /
        ("lgpd_cancel_dest_" + std::to_string(std::rand()) + ".bin");
    {
        std::ofstream out(src, std::ios::binary);
        const std::string chunk(1024 * 1024, 'x');
        out.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    }

    int checks = 0;
    const lgpd::FetchResult result = lgpd::makeHttpsFetcher()->getToFile(
        "file://" + src.string(), dest.string(), {},
        [&] { return ++checks >= 3; });

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error, "download cancelled");
    EXPECT_GE(checks, 3);
    EXPECT_FALSE(fs::exists(dest));

    std::error_code ec;
    fs::remove(src, ec);
}

TEST(FetchSelection, StorageReportsTheCidAsTheSource) {
    auto http = storageCatalogFetcher();
    bool success = true;
    auto storage = std::make_shared<StorageFetcher>(network, success);

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.setStorageFetcher(storage);
    std::string err;
    std::string source;
    lib.downloadPackage(repoUrl, packageName, err, version, rootHash, outputDir, {}, &source);

    EXPECT_EQ(source, std::string(storageUrl));
}

TEST(FetchSelection, TheHttpsMirrorReportsItsUrlAsTheSource) {
    auto http = storageCatalogFetcher();
    http->fileGetSucceeds = true;
    bool success = false;
    auto storage = std::make_shared<StorageFetcher>(network, success);

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.setStorageFetcher(storage);
    std::string err;
    std::string source;
    lib.downloadPackage(repoUrl, packageName, err, version, rootHash, outputDir, {}, &source);

    EXPECT_EQ(source, std::string(lgxStorageUrl));
}

TEST(FetchSelection, HttpsIsUsedWhenNoStorageFetcherIsDefined) {
    auto http = storageCatalogFetcher();

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    std::string err;
    lib.downloadPackage(repoUrl, packageName, err, version, rootHash, outputDir);

    EXPECT_EQ(http->fileGets, std::vector<std::string>{lgxStorageUrl});
}

TEST(FetchSelection, LegacyUrlIsUsedWhenTheIndexDoesNotContainUrls) {
    auto http = catalogFetcher(json::parse(uiDep));
    bool success = true;
    auto storage = std::make_shared<StorageFetcher>(network, success);

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.setStorageFetcher(storage);
    std::string err;
    lib.downloadPackage(repoUrl, packageName, err, version, rootHash, outputDir);

    EXPECT_TRUE(storage->attempts.empty());
    EXPECT_EQ(http->fileGets, std::vector<std::string>{legacyLgxStorageUrl});
}

TEST(FetchSelection, HttpsIsUsedWhenTheStorageNodeIsOnAnotherNetwork) {
    auto http = storageCatalogFetcher();
    bool success = true;
    auto storage = std::make_shared<StorageFetcher>("logos.dev", success);

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.setStorageFetcher(storage);
    std::string err;
    lib.downloadPackage(repoUrl, packageName, err, version, rootHash, outputDir);

    EXPECT_TRUE(storage->attempts.empty());
    EXPECT_EQ(http->fileGets, std::vector<std::string>{lgxStorageUrl});
}

TEST(FetchDestination, DestinationContainsPackageVersion) {
    auto http = storageCatalogFetcher();

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    std::string err;
    lib.downloadPackage(repoUrl, packageName, err, "", rootHash, outputDir);

    const std::string expected = "blockchain_module-0.2.0.lgx";
    const std::string filename = fs::path(http->lastDest).filename().string();

    // Check the filename starts with blockchain_module-0.2.0.lgx
    EXPECT_EQ(filename.substr(0, expected.size()), expected);
}

// ─── Download staging + failure attribution ──────────────────────────────────

namespace {

// Captures the path downloadPackage asked for and stops there: producing a
// real .lgx is unnecessary to observe WHERE the transfer was staged.
class PathCapturingFetcher : public MockFetcher {
public:
    std::string seenPath;
    lgpd::FetchResult getToFile(const std::string&, const std::string& path) override {
        seenPath = path;
        return {false, "stopped by test"};
    }
};

// Serves logos-repo.json but fails index.json, i.e. a resolved repository
// whose catalog cannot be read.
class IndexlessFetcher : public MockFetcher {
public:
    lgpd::FetchResult get(const std::string& url, std::string& out) override {
        if (url == lgpd::kDefaultRepositoryUrl) {
            out = repoJson;
            return {true, {}};
        }
        return {false, "connection refused"};
    }
};

std::shared_ptr<MockFetcher> repoWith(MockFetcher* seed, const json& packages) {
    std::shared_ptr<MockFetcher> f(seed);
    f->repoJson = json{{"schemaVersion", 1}, {"name", "test"}, {"displayName", "Test"},
                       {"indexUrl", kIndexUrl}, {"trustedSigners", json::array()}}.dump();
    f->indexJson = json{{"schemaVersion", 2}, {"repositoryName", "test"},
                        {"packages", packages}}.dump();
    return f;
}

json onePackage(const char* name, const char* ver) {
    json v = makeVersion(ver, "h_stage", json::array());
    v["manifest"]["name"] = name;
    return json::array({json{{"name", name}, {"versions", json::array({v})}}});
}

}  // namespace

// The published name is package+version, so staging in the shared temp ROOT
// let two accounts on one host collide on a single path: the loser cannot
// overwrite a file it does not own, and cannot unlink it either because the
// temp root is sticky. Staging must therefore happen somewhere private.
TEST(DownloadStaging, StagesOutsideTheSharedTempRoot) {
    auto f = repoWith(new PathCapturingFetcher, onePackage("stage_module", "1.0.0"));
    auto* capture = static_cast<PathCapturingFetcher*>(f.get());

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    std::string err;
    lib.downloadPackage("", "stage_module", err);

    ASSERT_FALSE(capture->seenPath.empty());
    const fs::path staged(capture->seenPath);
    EXPECT_NE(staged.parent_path(), fs::temp_directory_path());
    EXPECT_EQ(staged.parent_path().parent_path(), fs::temp_directory_path());
#ifndef _WIN32
    // Per-uid, and private: another account must not be able to plant a file
    // at a path we are going to write.
    EXPECT_EQ(staged.parent_path().filename().string().rfind("lgpd-", 0), 0u);
    EXPECT_EQ(fs::status(staged.parent_path()).permissions() &
                  (fs::perms::group_all | fs::perms::others_all),
              fs::perms::none);
#endif
}

// An explicit outputDir is still honoured verbatim.
TEST(DownloadStaging, ExplicitOutputDirIsUnchanged) {
    auto f = repoWith(new PathCapturingFetcher, onePackage("stage_module", "1.0.0"));
    auto* capture = static_cast<PathCapturingFetcher*>(f.get());
    const fs::path out =
        fs::temp_directory_path() / ("lgpd_out_" + std::to_string(std::rand()));
    fs::create_directories(out);

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    std::string err;
    lib.downloadPackage("", "stage_module", err, "", "", out.string());

    ASSERT_FALSE(capture->seenPath.empty());
    EXPECT_EQ(fs::path(capture->seenPath).parent_path(), out);
    fs::remove_all(out);
}

// An unreachable catalog used to be indistinguishable from one that simply
// does not carry the package — both produced an empty path and, later, the
// same "no repository advertises it" verdict.
TEST(DownloadErrors, UnreadableIndexIsNotReportedAsAMissingPackage) {
    auto f = repoWith(new IndexlessFetcher, onePackage("stage_module", "1.0.0"));
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    std::string err;
    EXPECT_TRUE(lib.downloadPackage("", "stage_module", err).empty());
    EXPECT_NE(err.find("could not read any repository index"), std::string::npos);
    EXPECT_NE(err.find("connection refused"), std::string::npos);
    EXPECT_EQ(err.find("no repository advertises"), std::string::npos);
}

// A version pin that matches nothing names what the catalog does offer.
TEST(DownloadErrors, VersionPinMismatchListsTheOfferedVersions) {
    auto f = repoWith(new PathCapturingFetcher, onePackage("stage_module", "1.0.0"));
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    std::string err;
    EXPECT_TRUE(lib.downloadPackage("", "stage_module", err, "0.2.4").empty());
    EXPECT_NE(err.find("0.2.4"), std::string::npos);
    EXPECT_NE(err.find("offers: 1.0.0"), std::string::npos);
}

// refreshCatalogs() promises to re-fetch every enabled repo's index.json. It
// used to resolve only logos-repo.json, so `catalog refresh` reported success
// against a catalog it had never managed to read.
TEST(RefreshCatalogs, ReportsAnIndexItCannotRead) {
    auto f = repoWith(new IndexlessFetcher, onePackage("stage_module", "1.0.0"));
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    const std::string errs = lib.refreshCatalogs();
    EXPECT_NE(errs.find("index fetch failed"), std::string::npos);
    EXPECT_NE(errs.find("connection refused"), std::string::npos);
}

// Consumers keep their own copy of the catalog and re-read it when the
// revision moves, so it must move exactly when what getCatalogJson serves does.
TEST(CatalogRevision, ARefreshThatFetchesTheSameCatalogLeavesItAlone) {
    auto f = repoWith(new MockFetcher, onePackage("stage_module", "1.0.0"));
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    lib.getCatalogJson();

    const uint64_t before = lib.catalogRevision();
    lib.refreshCatalogs();
    EXPECT_EQ(lib.catalogRevision(), before);
}

TEST(CatalogRevision, ARepublishedIndexMovesIt) {
    auto f = repoWith(new MockFetcher, onePackage("stage_module", "1.0.0"));
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    lib.getCatalogJson();

    const uint64_t before = lib.catalogRevision();
    f->indexJson = repoWith(new MockFetcher, onePackage("stage_module", "1.0.1"))->indexJson;
    lib.refreshCatalogs();
    EXPECT_GT(lib.catalogRevision(), before);
    EXPECT_NE(lib.getCatalogJson().find("1.0.1"), std::string::npos);
}

TEST(CatalogRevision, ChangedRepositoryMetadataMovesIt) {
    auto f = repoWith(new MockFetcher, onePackage("stage_module", "1.0.0"));
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    lib.getCatalogJson();

    const uint64_t before = lib.catalogRevision();
    f->repoJson = json{{"schemaVersion", 1}, {"name", "test"}, {"displayName", "Renamed"},
                       {"indexUrl", kIndexUrl}, {"trustedSigners", json::array()}}.dump();
    lib.refreshCatalogs();
    EXPECT_GT(lib.catalogRevision(), before);
}

namespace {
class FlakyIndexFetcher : public MockFetcher {
public:
    bool indexDown = true;
    lgpd::FetchResult get(const std::string& url, std::string& out) override {
        if (indexDown && url == kIndexUrl) return {false, "connection refused"};
        return MockFetcher::get(url, out);
    }
};
}  // namespace

// A caller that read the catalog while an index was down holds a copy without
// that repository; whichever call reads the index later has to say so.
TEST(CatalogRevision, AnIndexReadAfterAFailedFetchMovesItOnce) {
    auto f = repoWith(new FlakyIndexFetcher, onePackage("stage_module", "1.0.0"));
    auto* flaky = static_cast<FlakyIndexFetcher*>(f.get());
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    EXPECT_EQ(lib.getCatalogJson().find("stage_module"), std::string::npos);

    const uint64_t before = lib.catalogRevision();
    flaky->indexDown = false;
    EXPECT_NE(lib.getCatalogJson().find("stage_module"), std::string::npos);
    const uint64_t after = lib.catalogRevision();
    EXPECT_GT(after, before);

    lib.getCatalogJson();
    EXPECT_EQ(lib.catalogRevision(), after);
}

// ─── Catalog includes ─────────────────────────────────────────────────────────
//
// A catalog can name other catalogs in `logos-repo.json#includes[]` and draw
// packages from them. The client resolves that graph at fetch time; the index
// format is untouched. These tests stand up several catalogs in one mock
// fetcher and check what the merged catalog ends up containing.

namespace {

constexpr const char* kBRepo  = "https://b.local/logos-repo.json";
constexpr const char* kBIndex = "https://b.local/index.json";
constexpr const char* kBIncludes = "https://b.local/includes.json";
constexpr const char* kCRepo  = "https://c.local/logos-repo.json";
constexpr const char* kCIndex = "https://c.local/index.json";
constexpr const char* kCIncludes = "https://c.local/includes.json";
// The root here is the built-in default repository, so a test needs no config
// file on disk to get a configured repo that draws from other catalogs.
constexpr const char* kRootIncludes = "https://test.local/includes.json";

// A version whose download URL and description both name the catalog serving
// it, so a merged entry can be traced back to where each part came from.
json versionFrom(const std::string& origin, const char* name,
                 const char* ver, const char* hash) {
    return json{
        {"releasedAt", "2026-01-01T00:00:00Z"},
        {"url", "https://" + origin + ".local/" + name + "-" + ver + ".lgx"},
        {"rootHash", hash},
        {"manifest", {
            {"manifestVersion", "0.1.0"}, {"name", name}, {"version", ver},
            {"type", "core"}, {"dependencies", json::array()},
            {"description", "served by " + origin},
            {"main", {{"linux-amd64", "lib/x.so"}}},
        }},
    };
}

json packageOf(const char* name, const json& versions) {
    return json{{"name", name}, {"versions", versions}};
}

// The identity card points at the includes document; it never carries the list
// itself. `includesUrl` empty means the catalog draws from nothing.
std::string repoDoc(const char* name, const char* indexUrl,
                    const std::string& includesUrl = {}) {
    json j{{"schemaVersion", 1}, {"name", name}, {"displayName", name},
           {"indexUrl", indexUrl}, {"trustedSigners", json::array()}};
    if (!includesUrl.empty()) j["includesUrl"] = includesUrl;
    return j.dump();
}

std::string includesDoc(const json& includes) {
    return json{{"schemaVersion", 1}, {"includes", includes}}.dump();
}

std::string indexDoc(const char* name, const json& packages) {
    return json{{"schemaVersion", 2}, {"repositoryName", name},
                {"packages", packages}}.dump();
}

// Stand up the root catalog with an includes document served beside it.
std::shared_ptr<MockFetcher> rootIncluding(const json& includes,
                                           const json& rootPackages,
                                           MockFetcher* seed = nullptr) {
    std::shared_ptr<MockFetcher> f(seed ? seed : new MockFetcher);
    f->repoJson  = repoDoc("root", kIndexUrl, kRootIncludes);
    f->indexJson = indexDoc("root", rootPackages);
    f->byUrl[kRootIncludes] = includesDoc(includes);
    return f;
}

// Everything the merged catalog offers, as name -> versions (in catalog order).
std::map<std::string, std::vector<std::string>> catalogVersions(
        lgpd::PackageDownloaderLib& lib) {
    std::map<std::string, std::vector<std::string>> out;
    for (const auto& e : json::parse(lib.getCatalogJson())) {
        auto& vers = out[e.value("name", "")];
        for (const auto& v : e.value("versions", json::array()))
            vers.push_back(v["manifest"].value("version", ""));
    }
    return out;
}

json catalogEntry(lgpd::PackageDownloaderLib& lib, const std::string& name) {
    for (const auto& e : json::parse(lib.getCatalogJson()))
        if (e.value("name", "") == name) return e;
    return json::object();
}

class UrlCapturingFetcher : public MockFetcher {
public:
    std::string seenUrl;
    lgpd::FetchResult getToFile(const std::string& url, const std::string&) override {
        seenUrl = url;
        return {false, "stopped by test"};
    }
};

}  // namespace

// An include with no `packages` filter takes the whole catalog.
TEST(CatalogIncludes, WholeCatalogIsDrawnIn) {
    auto f = rootIncluding(json::array({json{{"repo", kBRepo}}}),
                           json::array({packageOf("root_module",
                               json::array({versionFrom("root", "root_module", "1.0.0", "h_r")}))}));
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("b_one", json::array({versionFrom("b", "b_one", "1.0.0", "h_b1")})),
        packageOf("b_two", json::array({versionFrom("b", "b_two", "2.0.0", "h_b2")})),
    }));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    const auto got = catalogVersions(lib);
    EXPECT_EQ(got.size(), 3u);
    EXPECT_EQ(got.at("root_module"), std::vector<std::string>({"1.0.0"}));
    EXPECT_EQ(got.at("b_one"), std::vector<std::string>({"1.0.0"}));
    EXPECT_EQ(got.at("b_two"), std::vector<std::string>({"2.0.0"}));
}

// The UI groups its sections by repositoryUrl. An included package must group
// under the repository the user actually added, or an aggregate catalog renders
// as nothing at all. Provenance travels in the origin* fields instead.
TEST(CatalogIncludes, EntriesAreStampedWithRootAndOrigin) {
    auto f = rootIncluding(json::array({json{{"repo", kBRepo}}}), json::array());
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("b_one", json::array({versionFrom("b", "b_one", "1.0.0", "h_b1")}))}));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    const json e = catalogEntry(lib, "b_one");
    EXPECT_EQ(e.value("repositoryUrl", ""), lgpd::kDefaultRepositoryUrl);
    EXPECT_EQ(e.value("repositoryName", ""), "root");
    EXPECT_EQ(e.value("originRepositoryUrl", ""), kBRepo);
    EXPECT_EQ(e.value("originRepositoryName", ""), "b");
    // The download still points at the catalog that published it.
    EXPECT_EQ(e["versions"][0].value("url", ""), "https://b.local/b_one-1.0.0.lgx");
    EXPECT_EQ(e["versions"][0].value("originRepositoryUrl", ""), kBRepo);
}

// A bare name in `packages` takes every version of that package and nothing else.
TEST(CatalogIncludes, NameFilterSelectsOnePackage) {
    auto f = rootIncluding(
        json::array({json{{"repo", kBRepo}, {"packages", json::array({"b_two"})}}}),
        json::array());
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("b_one", json::array({versionFrom("b", "b_one", "1.0.0", "h_b1")})),
        packageOf("b_two", json::array({versionFrom("b", "b_two", "2.0.0", "h_b2"),
                                        versionFrom("b", "b_two", "1.0.0", "h_b2a")})),
    }));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    const auto got = catalogVersions(lib);
    EXPECT_EQ(got.count("b_one"), 0u);
    EXPECT_EQ(got.at("b_two"), std::vector<std::string>({"2.0.0", "1.0.0"}));
}

// A bare version string is an exact pin, because that is what the npm range
// dialect already means by it.
TEST(CatalogIncludes, ExactVersionPinSelectsOneRelease) {
    auto f = rootIncluding(
        json::array({json{{"repo", kBRepo},
                          {"packages", json::array({json{{"name", "b_two"},
                                                         {"version", "1.0.0"}}})}}}),
        json::array());
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("b_two", json::array({versionFrom("b", "b_two", "2.0.0", "h_b2"),
                                        versionFrom("b", "b_two", "1.0.0", "h_b1")}))}));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    EXPECT_EQ(catalogVersions(lib).at("b_two"), std::vector<std::string>({"1.0.0"}));
}

// Ranges go through the same semver implementation the dependency resolver
// uses, so the accepted dialect cannot drift between the two.
TEST(CatalogIncludes, VersionRangeSelectsASubset) {
    auto f = rootIncluding(
        json::array({json{{"repo", kBRepo},
                          {"packages", json::array({json{{"name", "b_two"},
                                                         {"version", "^1.0.0"}}})}}}),
        json::array());
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("b_two", json::array({versionFrom("b", "b_two", "2.0.0", "h_c"),
                                        versionFrom("b", "b_two", "1.2.0", "h_b"),
                                        versionFrom("b", "b_two", "1.0.0", "h_a")}))}));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    EXPECT_EQ(catalogVersions(lib).at("b_two"),
              std::vector<std::string>({"1.2.0", "1.0.0"}));
}

// A range carries its own alternatives, so `||` is the other way to ask for
// what two selectors would — same catalog, same outcome.
TEST(CatalogIncludes, AlternativesInOneRangeSelectBoth) {
    auto f = rootIncluding(
        json::array({json{{"repo", kBRepo},
                          {"packages", json::array({json{{"name", "b_two"},
                                                {"version", "1.0.0 || 3.0.0"}}})}}}),
        json::array());
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("b_two", json::array({versionFrom("b", "b_two", "3.0.0", "h_three"),
                                        versionFrom("b", "b_two", "2.0.0", "h_two"),
                                        versionFrom("b", "b_two", "1.0.0", "h_one")}))}));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    EXPECT_EQ(catalogVersions(lib).at("b_two"),
              std::vector<std::string>({"3.0.0", "1.0.0"}));
}

// rootHash disambiguates two builds that share a version.
TEST(CatalogIncludes, RootHashPinSelectsOneBuild) {
    auto f = rootIncluding(
        json::array({json{{"repo", kBRepo},
                          {"packages", json::array({json{{"name", "b_two"},
                                                         {"rootHash", "h_second"}}})}}}),
        json::array());
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("b_two", json::array({versionFrom("b", "b_two", "1.0.0", "h_first"),
                                        versionFrom("b", "b_two", "1.0.0", "h_second")}))}));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    const json e = catalogEntry(lib, "b_two");
    ASSERT_EQ(e["versions"].size(), 1u);
    EXPECT_EQ(e["versions"][0].value("rootHash", ""), "h_second");
}

// A `rootHash` is compared for equality, never by prefix: an abbreviated hash
// copied out of a doc selects nothing. The second selector is the control —
// same catalog, same shape, a whole hash, and it lands.
TEST(CatalogIncludes, RootHashPrefixSelectsNothing) {
    constexpr const char* kHashOne =
        "ccf6b318787e6ffc33ce38a3940c0cf29334c2787a777eb036d29a0c1214858b";
    constexpr const char* kHashTwo =
        "9f2c1d8a5b47e0c36ea91d4f7b208c5e3a6d90f1b4c827de5309a1fb6247cd80";
    auto f = rootIncluding(
        json::array({json{{"repo", kBRepo},
                          {"packages", json::array({
                               json{{"name", "b_two"}, {"rootHash", "ccf6b318"}},
                               json{{"name", "b_two"}, {"rootHash", kHashTwo}}})}}}),
        json::array());
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("b_two", json::array({versionFrom("b", "b_two", "2.0.0", kHashTwo),
                                        versionFrom("b", "b_two", "1.0.0", kHashOne)}))}));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    // 1.0.0 carries the hash that prefix came from, and still does not arrive.
    EXPECT_EQ(catalogVersions(lib).at("b_two"), std::vector<std::string>({"2.0.0"}));
}

// Two selectors naming ONE package union rather than intersect: a settled
// release plus one build under test, without a range contrived to span both.
// `rootHash` has no range form, so several builds can only be asked for that way.
TEST(CatalogIncludes, TwoSelectorsForOnePackageUnion) {
    auto f = rootIncluding(
        json::array({json{{"repo", kBRepo},
                          {"packages", json::array({
                               json{{"name", "b_two"}, {"version", "1.0.0"}},
                               json{{"name", "b_two"}, {"rootHash", "h_three"}}})}}}),
        json::array());
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("b_two", json::array({versionFrom("b", "b_two", "3.0.0", "h_three"),
                                        versionFrom("b", "b_two", "2.0.0", "h_two"),
                                        versionFrom("b", "b_two", "1.0.0", "h_one")}))}));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    // Neither selector names 2.0.0; intersecting the two would have kept nothing.
    EXPECT_EQ(catalogVersions(lib).at("b_two"),
              std::vector<std::string>({"3.0.0", "1.0.0"}));
}

// The other half of that rule: WITHIN one selector `version` and `rootHash`
// both have to hold, so the pair names a build rather than either field alone.
TEST(CatalogIncludes, VersionAndRootHashInOneSelectorIntersect) {
    auto f = rootIncluding(
        json::array({json{{"repo", kBRepo},
                          {"packages", json::array({json{{"name", "b_two"},
                                                         {"version", "1.0.0"},
                                                         {"rootHash", "h_second"}}})}}}),
        json::array());
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("b_two", json::array({versionFrom("b", "b_two", "2.0.0", "h_second"),
                                        versionFrom("b", "b_two", "1.0.0", "h_second"),
                                        versionFrom("b", "b_two", "1.0.0", "h_first")}))}));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    // 2.0.0 shares the hash and 1.0.0/h_first the version; only the pair passes.
    const json e = catalogEntry(lib, "b_two");
    ASSERT_EQ(e["versions"].size(), 1u);
    EXPECT_EQ(e["versions"][0]["manifest"].value("version", ""), "1.0.0");
    EXPECT_EQ(e["versions"][0].value("rootHash", ""), "h_second");
}

// Two catalogs publishing DIFFERENT versions of one package is the point of an
// include: the versions union rather than one entry replacing the other.
TEST(CatalogIncludes, VersionsFromTwoCatalogsAreUnioned) {
    auto f = rootIncluding(
        json::array({json{{"repo", kBRepo}}}),
        json::array({packageOf("shared",
            json::array({versionFrom("root", "shared", "1.0.0", "h_root")}))}));
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("shared", json::array({versionFrom("b", "shared", "1.1.0", "h_b")}))}));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    const json e = catalogEntry(lib, "shared");
    ASSERT_EQ(e["versions"].size(), 2u);
    EXPECT_EQ(e["versions"][0]["manifest"].value("version", ""), "1.1.0");
    EXPECT_EQ(e["versions"][1]["manifest"].value("version", ""), "1.0.0");
    // Header fields follow versions[0] AFTER the merge — with several catalogs
    // contributing, "first in the file" is no longer a meaningful source.
    EXPECT_EQ(e.value("description", ""), "served by b");
    EXPECT_EQ(e.value("originRepositoryName", ""), "b");
}

// The same name AND version from two catalogs is the real collision. The
// local copy keeps it, and the loser is reported rather than dropped silently.
TEST(CatalogIncludes, LocalCopyWinsACollisionAndTheLossIsReported) {
    auto f = rootIncluding(
        json::array({json{{"repo", kBRepo}}}),
        json::array({packageOf("shared",
            json::array({versionFrom("root", "shared", "1.0.0", "h_root")}))}));
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("shared", json::array({versionFrom("b", "shared", "1.0.0", "h_b")}))}));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    const json e = catalogEntry(lib, "shared");
    ASSERT_EQ(e["versions"].size(), 1u);
    EXPECT_EQ(e["versions"][0].value("rootHash", ""), "h_root");

    const std::string errs = lib.refreshCatalogs();
    EXPECT_NE(errs.find("shared 1.0.0"), std::string::npos);
    EXPECT_NE(errs.find("shadowed"), std::string::npos);
}

// A -> B -> A must terminate. A per-path check, not a global one, so a diamond
// still resolves.
TEST(CatalogIncludes, CycleTerminates) {
    auto f = rootIncluding(json::array({json{{"repo", kBRepo}}}),
                           json::array({packageOf("root_module",
                               json::array({versionFrom("root", "root_module", "1.0.0", "h_r")}))}));
    f->byUrl[kBRepo]     = repoDoc("b", kBIndex, kBIncludes);
    f->byUrl[kBIncludes] =
        includesDoc(json::array({json{{"repo", lgpd::kDefaultRepositoryUrl}}}));
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("b_one", json::array({versionFrom("b", "b_one", "1.0.0", "h_b1")}))}));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    const auto got = catalogVersions(lib);
    EXPECT_EQ(got.size(), 2u);
    EXPECT_EQ(got.count("root_module"), 1u);
    EXPECT_EQ(got.count("b_one"), 1u);

    const json r = repoByUrl(lib, lgpd::kDefaultRepositoryUrl);
    bool sawCycleWarning = false;
    for (const auto& w : r.value("includeWarnings", json::array()))
        if (w.get<std::string>().find("cycle") != std::string::npos) sawCycleWarning = true;
    EXPECT_TRUE(sawCycleWarning);
}

// Two includes that both reach the same catalog is legitimate: the packages
// resolve once, not zero times.
TEST(CatalogIncludes, DiamondStillResolves) {
    auto f = rootIncluding(
        json::array({json{{"repo", kBRepo}}, json{{"repo", kCRepo}}}), json::array());
    // Both B and C include D; D is served at b.local's sibling URL.
    const char* kDRepo  = "https://d.local/logos-repo.json";
    const char* kDIndex = "https://d.local/index.json";
    f->byUrl[kBRepo]     = repoDoc("b", kBIndex, kBIncludes);
    f->byUrl[kBIncludes] = includesDoc(json::array({json{{"repo", kDRepo}}}));
    f->byUrl[kBIndex]    = indexDoc("b", json::array());
    f->byUrl[kCRepo]     = repoDoc("c", kCIndex, kCIncludes);
    f->byUrl[kCIncludes] = includesDoc(json::array({json{{"repo", kDRepo}}}));
    f->byUrl[kCIndex]    = indexDoc("c", json::array());
    f->byUrl[kDRepo]  = repoDoc("d", kDIndex);
    f->byUrl[kDIndex] = indexDoc("d", json::array({
        packageOf("d_one", json::array({versionFrom("d", "d_one", "1.0.0", "h_d")}))}));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    // Reached twice, listed once: the second copy collides on name+version and
    // is merged away.
    const json e = catalogEntry(lib, "d_one");
    ASSERT_EQ(e["versions"].size(), 1u);
}

// A catalog the walk cannot read degrades to a recorded error. It must not take
// the including catalog down with it.
TEST(CatalogIncludes, UnreachableIncludeDoesNotBlackoutTheRoot) {
    auto f = rootIncluding(json::array({json{{"repo", kBRepo}}}),
                           json::array({packageOf("root_module",
                               json::array({versionFrom("root", "root_module", "1.0.0", "h_r")}))}));
    // kBRepo is deliberately not served.

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    EXPECT_EQ(catalogVersions(lib).count("root_module"), 1u);

    const json r = repoByUrl(lib, lgpd::kDefaultRepositoryUrl);
    ASSERT_EQ(r.value("includes", json::array()).size(), 1u);
    EXPECT_EQ(r["includes"][0].value("url", ""), kBRepo);
    EXPECT_FALSE(r["includes"][0].value("resolveError", "").empty());
    EXPECT_TRUE(r.value("resolveError", "x").empty());
}

// An include is a delegation. A user who does not want it can refuse the whole
// mechanism and see only the catalogs they configured themselves.
TEST(CatalogIncludes, FollowIncludesOffKeepsOnlyConfiguredCatalogs) {
    auto f = rootIncluding(json::array({json{{"repo", kBRepo}}}),
                           json::array({packageOf("root_module",
                               json::array({versionFrom("root", "root_module", "1.0.0", "h_r")}))}));
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("b_one", json::array({versionFrom("b", "b_one", "1.0.0", "h_b1")}))}));

    lgpd::PackageDownloaderLib lib;
    lib.registry().setFollowIncludes(false);
    lib.setFetcher(f);

    const auto got = catalogVersions(lib);
    EXPECT_EQ(got.size(), 1u);
    EXPECT_EQ(got.count("root_module"), 1u);
}

// A malformed include entry is a warning, not a parse failure: refusing the
// whole logos-repo.json would take a working catalog offline over a typo in a
// purely additive field.
TEST(CatalogIncludes, MalformedEntriesWarnWithoutBreakingTheCatalog) {
    auto f = rootIncluding(
        json::array({
            json{{"repo", "http://insecure.local/logos-repo.json"}},
            json{{"packages", json::array({"x"})}},          // no `repo`
            json{{"repo", kBRepo}, {"packages", json::array()}},  // selects nothing
            json{{"repo", kBRepo}},                          // the good one
        }),
        json::array({packageOf("root_module",
            json::array({versionFrom("root", "root_module", "1.0.0", "h_r")}))}));
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("b_one", json::array({versionFrom("b", "b_one", "1.0.0", "h_b1")}))}));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    const auto got = catalogVersions(lib);
    EXPECT_EQ(got.count("root_module"), 1u);
    EXPECT_EQ(got.count("b_one"), 1u);

    const json r = repoByUrl(lib, lgpd::kDefaultRepositoryUrl);
    EXPECT_TRUE(r.value("resolveError", "x").empty());
    EXPECT_EQ(r.value("includeWarnings", json::array()).size(), 3u);
}

// Browse and install have to agree: a version the include's filter excluded is
// not installable by name either, or the pin would be advice rather than a rule.
TEST(CatalogIncludes, DownloadHonoursTheIncludeFilter) {
    auto seed = new UrlCapturingFetcher;
    auto f = rootIncluding(
        json::array({json{{"repo", kBRepo},
                          {"packages", json::array({json{{"name", "b_two"},
                                                         {"version", "1.0.0"}}})}}}),
        json::array(), seed);
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("b_two", json::array({versionFrom("b", "b_two", "2.0.0", "h_b2"),
                                        versionFrom("b", "b_two", "1.0.0", "h_b1")}))}));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    std::string err;
    EXPECT_TRUE(lib.downloadPackage("", "b_two", err, "2.0.0").empty());
    EXPECT_NE(err.find("2.0.0"), std::string::npos);
    EXPECT_TRUE(seed->seenUrl.empty());

    // The pinned version still installs, straight from the catalog that
    // published it.
    err.clear();
    lib.downloadPackage("", "b_two", err);
    EXPECT_EQ(seed->seenUrl, "https://b.local/b_two-1.0.0.lgx");
}

// `--repo <configured>` covers what that repository offers, includes and all.
// `--repo <included>` scopes to that catalog's own slice.
TEST(CatalogIncludes, RepoScopeResolvesRootAndOriginDifferently) {
    auto f = rootIncluding(json::array({json{{"repo", kBRepo}}}),
                           json::array({packageOf("root_module",
                               json::array({versionFrom("root", "root_module", "1.0.0", "h_r")}))}));
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("b_one", json::array({versionFrom("b", "b_one", "1.0.0", "h_b1")}))}));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    const json viaRoot = json::parse(lib.getCatalogForRepoJson("root"));
    EXPECT_EQ(viaRoot.size(), 2u);

    const json viaOrigin = json::parse(lib.getCatalogForRepoJson("b"));
    ASSERT_EQ(viaOrigin.size(), 1u);
    EXPECT_EQ(viaOrigin[0].value("name", ""), "b_one");
}

// The graph is third-party input, so it has to be bounded. A chain deeper than
// the cap stops, and says so.
TEST(CatalogIncludes, DepthIsCapped) {
    auto f = rootIncluding(json::array({json{{"repo", "https://lvl1.local/logos-repo.json"}}}),
                           json::array());
    // Six levels, each including the next; the cap is four.
    for (int i = 1; i <= 6; ++i) {
        const std::string base  = "https://lvl" + std::to_string(i) + ".local";
        const std::string next  = "https://lvl" + std::to_string(i + 1) + ".local/logos-repo.json";
        const std::string name  = "lvl" + std::to_string(i);
        const std::string index = base + "/index.json";
        const std::string incUrl = base + "/includes.json";
        f->byUrl[base + "/logos-repo.json"] =
            repoDoc(name.c_str(), index.c_str(), i < 6 ? incUrl : std::string{});
        if (i < 6)
            f->byUrl[incUrl] = includesDoc(json::array({json{{"repo", next}}}));
        f->byUrl[index] = indexDoc(name.c_str(), json::array({
            packageOf(name.c_str(),
                      json::array({versionFrom(name, name.c_str(), "1.0.0", "h")}))}));
    }

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    const auto got = catalogVersions(lib);
    EXPECT_EQ(got.count("lvl4"), 1u);
    EXPECT_EQ(got.count("lvl5"), 0u);

    const json r = repoByUrl(lib, lgpd::kDefaultRepositoryUrl);
    bool sawDepthWarning = false;
    for (const auto& w : r.value("includeWarnings", json::array()))
        if (w.get<std::string>().find("deeper than") != std::string::npos) sawDepthWarning = true;
    EXPECT_TRUE(sawDepthWarning);
}

// `list` and `download` have to name the same release. Selection used to stop
// at the first candidate that could serve the name, so an older copy in the
// including catalog beat a newer one in an included catalog: the catalog
// advertised 1.2.0 and the download fetched 1.0.0.
TEST(CatalogIncludes, DownloadPicksTheVersionTheCatalogAdvertises) {
    auto seed = new UrlCapturingFetcher;
    auto f = rootIncluding(
        json::array({json{{"repo", kBRepo}}}),
        json::array({packageOf("shared",
            json::array({versionFrom("root", "shared", "1.0.0", "h_root")}))}),
        seed);
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("shared", json::array({versionFrom("b", "shared", "1.2.0", "h_b")}))}));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    // What the catalog advertises as latest.
    const json e = catalogEntry(lib, "shared");
    ASSERT_FALSE(e["versions"].empty());
    EXPECT_EQ(e["versions"][0]["manifest"].value("version", ""), "1.2.0");

    // What an unpinned download actually fetches.
    std::string err;
    lib.downloadPackage("", "shared", err);
    EXPECT_EQ(seed->seenUrl, "https://b.local/shared-1.2.0.lgx");
}

// Ranking must not undo the merge's precedence. Same version in both catalogs
// means the including one keeps it, and the download has to agree.
TEST(CatalogIncludes, DownloadPrefersTheLocalCopyOnAnExactTie) {
    auto seed = new UrlCapturingFetcher;
    auto f = rootIncluding(
        json::array({json{{"repo", kBRepo}}}),
        json::array({packageOf("shared",
            json::array({versionFrom("root", "shared", "1.0.0", "h_root")}))}),
        seed);
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("shared", json::array({versionFrom("b", "shared", "1.0.0", "h_b")}))}));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    std::string err;
    lib.downloadPackage("", "shared", err);
    EXPECT_EQ(seed->seenUrl, "https://root.local/shared-1.0.0.lgx");
}

// ─── the includes document ────────────────────────────────────────────────────
//
// `includesUrl` is a second fetch, so it is a second thing that can fail. None
// of these may cost the catalog its own packages: an unreadable composition
// list says nothing about what the catalog itself publishes.

TEST(IncludesDocument, UnreachableDocumentIsAWarningNotAnError) {
    auto f = rootIncluding(json::array({json{{"repo", kBRepo}}}),
                           json::array({packageOf("root_module",
                               json::array({versionFrom("root", "root_module", "1.0.0", "h_r")}))}));
    f->byUrl.erase(kRootIncludes);  // declared, not served

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    EXPECT_EQ(catalogVersions(lib).count("root_module"), 1u);

    const json r = repoByUrl(lib, lgpd::kDefaultRepositoryUrl);
    EXPECT_TRUE(r.value("resolveError", "x").empty());
    EXPECT_EQ(r.value("includes", json::array()).size(), 0u);
    ASSERT_EQ(r.value("includeWarnings", json::array()).size(), 1u);
    EXPECT_NE(r["includeWarnings"][0].get<std::string>().find("unavailable"),
              std::string::npos);
}

TEST(IncludesDocument, MalformedDocumentIsAWarningNotAnError) {
    auto f = rootIncluding(json::array(),
                           json::array({packageOf("root_module",
                               json::array({versionFrom("root", "root_module", "1.0.0", "h_r")}))}));
    f->byUrl[kRootIncludes] = "{ not json";

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    EXPECT_EQ(catalogVersions(lib).count("root_module"), 1u);
    const json r = repoByUrl(lib, lgpd::kDefaultRepositoryUrl);
    EXPECT_TRUE(r.value("resolveError", "x").empty());
    EXPECT_EQ(r.value("includeWarnings", json::array()).size(), 1u);
}

// The wrapper is what makes the document versionable. A bare array — the shape
// the list had while it lived inline — is not it.
TEST(IncludesDocument, DocumentWithoutAnIncludesArrayWarns) {
    auto f = rootIncluding(json::array(), json::array());
    f->byUrl[kRootIncludes] = json::array({json{{"repo", kBRepo}}}).dump();

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    const json r = repoByUrl(lib, lgpd::kDefaultRepositoryUrl);
    ASSERT_EQ(r.value("includeWarnings", json::array()).size(), 1u);
    EXPECT_NE(r["includeWarnings"][0].get<std::string>().find("bare array"),
              std::string::npos);
}

// The other shape of the same mistake: an object that simply forgot the key.
TEST(IncludesDocument, ObjectWithoutAnIncludesKeyWarns) {
    auto f = rootIncluding(json::array(), json::array());
    f->byUrl[kRootIncludes] = json{{"schemaVersion", 1}}.dump();

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    const json r = repoByUrl(lib, lgpd::kDefaultRepositoryUrl);
    ASSERT_EQ(r.value("includeWarnings", json::array()).size(), 1u);
    EXPECT_NE(r["includeWarnings"][0].get<std::string>().find("'includes' array"),
              std::string::npos);
}

// schemaVersion is advisory here, as it is everywhere else in this format. A
// document that omits it still resolves rather than silently contributing
// nothing.
TEST(IncludesDocument, SchemaVersionIsAdvisory) {
    auto f = rootIncluding(json::array(), json::array());
    f->byUrl[kRootIncludes] =
        json{{"includes", json::array({json{{"repo", kBRepo}}})}}.dump();
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("b_one", json::array({versionFrom("b", "b_one", "1.0.0", "h_b1")}))}));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    EXPECT_EQ(catalogVersions(lib).count("b_one"), 1u);
}

TEST(IncludesDocument, NonHttpsUrlIsRefusedWithAWarning) {
    auto f = rootIncluding(json::array(), json::array());
    f->repoJson = repoDoc("root", kIndexUrl, "http://insecure.local/includes.json");

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    const json r = repoByUrl(lib, lgpd::kDefaultRepositoryUrl);
    EXPECT_TRUE(r.value("resolveError", "x").empty());
    ASSERT_EQ(r.value("includeWarnings", json::array()).size(), 1u);
    EXPECT_NE(r["includeWarnings"][0].get<std::string>().find("https"),
              std::string::npos);
}

// A non-string here used to throw out of the whole logos-repo.json parse and
// drop a repository that was otherwise fine — the same shape as the bug where
// one array-valued manifest field discarded an entire catalog.
TEST(IncludesDocument, NonStringIncludesUrlDoesNotDropTheRepository) {
    auto f = rootIncluding(json::array(),
                           json::array({packageOf("root_module",
                               json::array({versionFrom("root", "root_module", "1.0.0", "h_r")}))}));
    json repo = json::parse(f->repoJson);
    repo["includesUrl"] = json::array({"https://b.local/includes.json"});
    f->repoJson = repo.dump();

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    EXPECT_EQ(catalogVersions(lib).count("root_module"), 1u);
    const json r = repoByUrl(lib, lgpd::kDefaultRepositoryUrl);
    EXPECT_TRUE(r.value("resolveError", "x").empty());
    EXPECT_EQ(r.value("includeWarnings", json::array()).size(), 1u);
}

// The declared URL is reported whether or not anything resolved from it —
// otherwise a catalog that meant to draw from others looks like one that never
// tried.
TEST(IncludesDocument, DeclaredUrlIsReportedEvenWhenItResolvesToNothing) {
    auto f = rootIncluding(json::array(), json::array());
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);

    const json r = repoByUrl(lib, lgpd::kDefaultRepositoryUrl);
    EXPECT_EQ(r.value("includesUrl", ""), kRootIncludes);
    EXPECT_EQ(r.value("includes", json::array()).size(), 0u);
}

// ─── Download source ─────────────────────────────────────────────────────────

namespace {

// blockchain_module 0.2.0 over HTTP only, 0.1.0 on Logos Storage only.
std::shared_ptr<MockFetcher> splitSourceCatalogFetcher() {
    auto f = catalogFetcher(json::parse(uiDep));
    json idx = json::parse(f->indexJson);
    for (auto& pkg : idx["packages"]) {
        if (pkg["name"] != packageName) continue;
        for (auto& v : pkg["versions"]) {
            if (v["manifest"]["version"] != "0.1.0") continue;
            v.erase("url");
            v["urls"] = json::array({storageUrl});
        }
    }
    f->indexJson = idx.dump();
    return f;
}

// One release of blockchain_module out of getCatalogJson.
json catalogRelease(lgpd::PackageDownloaderLib& lib, const std::string& ver) {
    for (const auto& pkg : json::parse(lib.getCatalogJson())) {
        if (pkg.value("name", "") != packageName) continue;
        for (const auto& v : pkg["versions"]) {
            if (v["manifest"].value("version", "") == ver) return v;
        }
    }
    return json::object();
}

}  // namespace

TEST(DownloadSource, NamesRoundTrip) {
    for (auto s : {lgpd::DownloadSource::Any, lgpd::DownloadSource::Logos,
                   lgpd::DownloadSource::Http}) {
        const auto parsed = lgpd::parseDownloadSource(lgpd::downloadSourceName(s));
        ASSERT_TRUE(parsed.has_value());
        EXPECT_TRUE(*parsed == s);
    }
    EXPECT_FALSE(lgpd::parseDownloadSource("https").has_value());
    EXPECT_FALSE(lgpd::parseDownloadSource("").has_value());
}

TEST(DownloadSource, DefaultsToAnyAndPersists) {
    fs::path cfg = fs::temp_directory_path() / ("lgpd_test_src_" + std::to_string(std::rand()) + ".json");
    {
        lgpd::PackageDownloaderLib lib(cfg.string());
        EXPECT_TRUE(lib.registry().downloadSource() == lgpd::DownloadSource::Any);
        const auto err = lib.registry().setDownloadSource(lgpd::DownloadSource::Logos);
        EXPECT_TRUE(err.empty()) << err;
    }
    {
        std::ifstream in(cfg);
        json j; in >> j;
        EXPECT_EQ(j.value("downloadSource", ""), "logos");

        lgpd::PackageDownloaderLib lib2(cfg.string());
        EXPECT_TRUE(lib2.registry().downloadSource() == lgpd::DownloadSource::Logos);
    }
    std::error_code ec; fs::remove(cfg, ec);
}

// An unknown value must not cost the user their repositories.
TEST(DownloadSource, AnUnknownValueKeepsAnyAndTheRepositories) {
    fs::path cfg = fs::temp_directory_path() / ("lgpd_test_src_bad_" + std::to_string(std::rand()) + ".json");
    {
        std::ofstream out(cfg);
        out << json{{"schemaVersion", 1}, {"downloadSource", "ftp"},
                    {"repositories", json::array({json{{"url", "https://example.com/logos-repo.json"},
                                                       {"enabled", true}}})}}.dump();
    }
    lgpd::PackageDownloaderLib lib(cfg.string());

    EXPECT_TRUE(lib.registry().downloadSource() == lgpd::DownloadSource::Any);
    EXPECT_EQ(lib.registry().list().size(), 2u);
    std::error_code ec; fs::remove(cfg, ec);
}

TEST(DownloadSource, TheCatalogMarksReleasesTheSourceCannotServe) {
    auto http = storageCatalogFetcher();   // 0.2.0 on both, 0.1.0 over HTTP only
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.registry().setDownloadSource(lgpd::DownloadSource::Logos);

    const json both = catalogRelease(lib, "0.2.0");
    EXPECT_EQ(both["sources"], json::array({"logos", "http"}));
    EXPECT_EQ(both["allowedSources"], json::array({"logos"}));
    EXPECT_TRUE(both.value("sourceAvailable", false));
    EXPECT_FALSE(both.contains("sourceUnavailableReason"));

    const json httpOnly = catalogRelease(lib, "0.1.0");
    EXPECT_EQ(httpOnly["sources"], json::array({"http"}));
    EXPECT_EQ(httpOnly["allowedSources"], json::array());
    EXPECT_FALSE(httpOnly.value("sourceAvailable", true));
    EXPECT_EQ(httpOnly.value("requiredSource", ""), "logos");
    EXPECT_NE(httpOnly.value("sourceUnavailableReason", "").find("Logos Storage"), std::string::npos);
}

TEST(DownloadSource, AnyMarksEveryReleaseAvailable) {
    auto http = storageCatalogFetcher();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);

    const json v = catalogRelease(lib, "0.1.0");
    EXPECT_TRUE(v.value("sourceAvailable", false));
    EXPECT_EQ(v["allowedSources"], json::array({"http"}));
    EXPECT_FALSE(v.contains("requiredSource"));
}

TEST(DownloadSource, AReleaseTheStorageNodeCanFetchIsUsableOverStorage) {
    auto http = storageCatalogFetcher();   // 0.2.0 on both, 0.1.0 over HTTP only
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.setStorageFetcher(std::make_shared<StorageFetcher>(network, true));

    const json v = catalogRelease(lib, "0.2.0");
    EXPECT_EQ(v.value("usableSources", json()), json::array({"logos", "http"}));
}

TEST(DownloadSource, AStorageNodeOnAnotherNetworkLeavesOnlyHttpUsable) {
    auto http = storageCatalogFetcher();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.setStorageFetcher(std::make_shared<StorageFetcher>("logos.dev", true));

    const json v = catalogRelease(lib, "0.2.0");
    EXPECT_EQ(v.value("usableSources", json()), json::array({"http"}));
}

TEST(DownloadSource, HttpOnlyLeavesStorageUnusable) {
    auto http = storageCatalogFetcher();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.setStorageFetcher(std::make_shared<StorageFetcher>(network, true));
    lib.registry().setDownloadSource(lgpd::DownloadSource::Http);

    const json v = catalogRelease(lib, "0.2.0");
    EXPECT_EQ(v.value("usableSources", json()), json::array({"http"}));
}

TEST(DownloadSource, WithoutAStorageNodeOnlyHttpIsUsable) {
    auto http = storageCatalogFetcher();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);

    const json v = catalogRelease(lib, "0.2.0");
    EXPECT_EQ(v.value("usableSources", json()), json::array({"http"}));
}

TEST(DownloadSource, LogosOnlyWithTheNodeOnAnotherNetworkLeavesNothingUsable) {
    auto http = storageCatalogFetcher();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.setStorageFetcher(std::make_shared<StorageFetcher>("logos.dev", true));
    lib.registry().setDownloadSource(lgpd::DownloadSource::Logos);

    const json v = catalogRelease(lib, "0.2.0");
    EXPECT_EQ(v.value("usableSources", json()), json::array());
}

TEST(DownloadSource, ACatalogReadAsksTheStorageNodeOnce) {
    auto http = storageCatalogFetcher();
    json idx = json::parse(http->indexJson);
    for (auto& pkg : idx["packages"]) {
        if (pkg["name"] != packageName) continue;
        for (auto& v : pkg["versions"]) {
            if (v["manifest"]["version"] == "0.1.0") v["urls"] = json::array({storageUrl});
        }
    }
    http->indexJson = idx.dump();   // 0.2.0 and 0.1.0 both on Logos Storage

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    auto storage = std::make_shared<StorageFetcher>(network, true);
    lib.setStorageFetcher(storage);

    lib.getCatalogJson();
    EXPECT_EQ(storage->nodeQueries, 1);
}

// One ask per listing, not one per catalog: a root with 100 includes would
// otherwise ask the storage node 101 times.
TEST(DownloadSource, ACatalogWithIncludesAsksTheStorageNodeOnce) {
    auto f = rootIncluding(json::array({json{{"repo", kBRepo}}}),
                           json::array({packageOf("root_module",
                               json::array({versionFrom("root", "root_module", "1.0.0", "h_r")}))}));
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("b_one", json::array({versionFrom("b", "b_one", "1.0.0", "h_b1")})),
    }));

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    auto storage = std::make_shared<StorageFetcher>(network, true);
    lib.setStorageFetcher(storage);

    lib.getCatalogJson();
    EXPECT_EQ(storage->nodeQueries, 1);
}

TEST(DownloadSource, LogosOnlyNeverFallsBackToHttp) {
    auto http = storageCatalogFetcher();
    http->fileGetSucceeds = true;
    auto storage = std::make_shared<StorageFetcher>(network, false);

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.setStorageFetcher(storage);
    lib.registry().setDownloadSource(lgpd::DownloadSource::Logos);
    std::string err;
    const std::string path =
        lib.downloadPackage(repoUrl, packageName, err, version, rootHash, outputDir);

    EXPECT_TRUE(path.empty());
    EXPECT_EQ(storage->attempts, std::vector<std::string>{storageUrl});
    EXPECT_TRUE(http->fileGets.empty());
    EXPECT_NE(err.find("HTTP is not tried"), std::string::npos) << err;
}

TEST(DownloadSource, HttpOnlyNeverAsksTheStorageNode) {
    auto http = storageCatalogFetcher();
    auto storage = std::make_shared<StorageFetcher>(network, true);

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.setStorageFetcher(storage);
    lib.registry().setDownloadSource(lgpd::DownloadSource::Http);
    std::string err;
    lib.downloadPackage(repoUrl, packageName, err, version, rootHash, outputDir);

    EXPECT_TRUE(storage->attempts.empty());
    EXPECT_EQ(http->fileGets, std::vector<std::string>{lgxStorageUrl});
}

TEST(DownloadSource, LogosOnlyPicksTheNewestReleaseOnStorage) {
    auto http = splitSourceCatalogFetcher();
    auto storage = std::make_shared<StorageFetcher>(network, true);

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.setStorageFetcher(storage);
    lib.registry().setDownloadSource(lgpd::DownloadSource::Logos);
    std::string err;
    lib.downloadPackage(repoUrl, packageName, err, "", rootHash, outputDir);

    // 0.2.0 is newer but over HTTP only; 0.1.0 is the release on Logos Storage.
    EXPECT_EQ(storage->fileGets, std::vector<std::string>{storageUrl});
    EXPECT_TRUE(http->fileGets.empty());
}

TEST(DownloadSource, APinnedReleaseTheSourceCannotServeFailsWithTheReason) {
    auto http = storageCatalogFetcher();
    auto storage = std::make_shared<StorageFetcher>(network, true);

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.setStorageFetcher(storage);
    lib.registry().setDownloadSource(lgpd::DownloadSource::Logos);
    std::string err;
    const std::string path =
        lib.downloadPackage(repoUrl, packageName, err, "0.1.0", rootHash, outputDir);

    EXPECT_TRUE(path.empty());
    EXPECT_TRUE(storage->attempts.empty());
    EXPECT_TRUE(http->fileGets.empty());
    EXPECT_NE(err.find("download source logos"), std::string::npos) << err;
    EXPECT_NE(err.find("Not on Logos Storage"), std::string::npos) << err;
}

TEST(DownloadSource, LogosOnlyNeedsAStorageNodeThatCanFetchIt) {
    auto http = storageCatalogFetcher();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.registry().setDownloadSource(lgpd::DownloadSource::Logos);
    std::string err;
    lib.downloadPackage(repoUrl, packageName, err, version, rootHash, outputDir);

    EXPECT_TRUE(http->fileGets.empty());
    EXPECT_NE(err.find("storage node cannot fetch it"), std::string::npos) << err;
}

TEST(DownloadSource, TheResolverOnlyPicksReleasesTheSourceCanServe) {
    auto http = splitSourceCatalogFetcher();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    const std::string input = json::array({packageName}).dump();

    lib.registry().setDownloadSource(lgpd::DownloadSource::Logos);
    EXPECT_EQ(resolvedVersions(lib.resolveDependenciesJson(input))[packageName],
              std::vector<std::string>{"0.1.0"});

    lib.registry().setDownloadSource(lgpd::DownloadSource::Http);
    EXPECT_EQ(resolvedVersions(lib.resolveDependenciesJson(input))[packageName],
              std::vector<std::string>{"0.2.0"});
}

TEST(DownloadSource, TheResolverSaysWhenTheSourceExcludesEveryRelease) {
    auto http = storageCatalogFetcher();   // blockchain_ui is over HTTP only
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(http);
    lib.registry().setDownloadSource(lgpd::DownloadSource::Logos);

    const json out = json::parse(lib.resolveDependenciesJson(json::array({"blockchain_ui"}).dump()));

    ASSERT_FALSE(out.empty());
    EXPECT_NE(out[0].value("error", "").find("download source logos"), std::string::npos) << out.dump();
}

namespace {

// Serves the committed signed package as the download, whatever the URL.
class FixtureFetcher : public MockFetcher {
public:
    std::vector<std::string> fetched;  // URLs downloaded, in order
    lgpd::FetchResult getToFile(const std::string& url, const std::string& path) override {
        fetched.push_back(url);
        fs::copy_file(std::string(LGPD_TEST_FIXTURES) + "/signed-with-backend.lgx", path,
                      fs::copy_options::overwrite_existing);
        return {true, {}};
    }
};

}  // namespace

// After a download the signature is checked with lgx_verify_signature, which
// verifies the manifest as the linked logos-package re-serialises it. A
// logos-package older than manifest 0.7.0 drops `backend`, so a correctly
// signed ui_qml app with a module backend failed the signer binding and its
// install was refused. The fixture was signed by logos-package 0.7.0.
TEST(SignedPackage, DownloadWithBackendInManifestVerifies) {
    auto f = std::make_shared<FixtureFetcher>();
    f->repoJson = json{{"schemaVersion", 1}, {"name", "test"}, {"displayName", "Test"},
                       {"indexUrl", kIndexUrl}, {"trustedSigners", json::array()}}.dump();
    json v = {
        {"releasedAt", "2026-01-01T00:00:00Z"},
        {"url", "https://test.local/fixture_app.lgx"},
        {"rootHash", "6678411306a16f25eb54e93069f992c77d395dd8adda47484c638e419cbb29ab"},
        {"manifest", {
            {"manifestVersion", "0.7.0"}, {"name", "fixture_app"}, {"version", "0.0.1"},
            {"type", "ui_qml"}, {"dependencies", json::array()},
            {"main", {{"linux-x86_64", "Main.qml"}}}, {"backend", "fixture_app_backend"},
        }},
        {"signature", {{"did", "did:jwk:eyJjcnYiOiJFZDI1NTE5Iiwia3R5IjoiT0tQIiwieCI6Ilg5TURyblRyQm5jZkJTRmdrT3RxWlRJSHNBdE9LM01ZSWdZT1VzWklOM0UifQ"}}},
    };
    f->indexJson = json{
        {"schemaVersion", 2}, {"repositoryName", "test"},
        {"packages", json::array({json{{"name", "fixture_app"}, {"versions", json::array({v})}}})},
    }.dump();

    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    const fs::path out = fs::temp_directory_path() / "lgpd-signed-with-backend";
    fs::create_directories(out);
    std::string err;
    const std::string path = lib.downloadPackage("", "fixture_app", err, "", "", out.string());
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_FALSE(path.empty());
}

namespace {

// The committed fixture's manifest and signer, as an index entry advertises
// them, named `name`.
json fixtureRelease(const std::string& name, const char* releasedAt, const char* url) {
    return {
        {"releasedAt", releasedAt},
        {"url", url},
        {"rootHash", "6678411306a16f25eb54e93069f992c77d395dd8adda47484c638e419cbb29ab"},
        {"manifest", {
            {"manifestVersion", "0.7.0"}, {"name", name}, {"version", "0.0.1"},
            {"type", "ui_qml"}, {"dependencies", json::array()},
            {"main", {{"linux-x86_64", "Main.qml"}}}, {"backend", "fixture_app_backend"},
        }},
        {"signature", {{"did", "did:jwk:eyJjcnYiOiJFZDI1NTE5Iiwia3R5IjoiT0tQIiwieCI6Ilg5TURyblRyQm5jZkJTRmdrT3RxWlRJSHNBdE9LM01ZSWdZT1VzWklOM0UifQ"}}},
    };
}

std::shared_ptr<FixtureFetcher> fixtureCatalog(const json& packages) {
    auto f = std::make_shared<FixtureFetcher>();
    f->repoJson = json{{"schemaVersion", 1}, {"name", "test"}, {"displayName", "Test"},
                       {"indexUrl", kIndexUrl}, {"trustedSigners", json::array()}}.dump();
    f->indexJson = json{{"schemaVersion", 2}, {"repositoryName", "test"}, {"packages", packages}}.dump();
    return f;
}

}  // namespace

// A release installs under its manifest's name, and its root hash covers the
// content, not the manifest. A second `cool` entry, dated later, with the
// listed release's version and root hash but fixture_app's manifest and
// signature, used to be the one downloaded: asked for cool, the caller got a
// package that installs as fixture_app.
TEST(DownloadBinding, AnEntryNamingAnotherPackageIsNeverTheDownload) {
    lgpd::PackageDownloaderLib lib;
    auto f = fixtureCatalog(json::array({
        json{{"name", "cool"}, {"versions", json::array({
            fixtureRelease("cool", "2026-01-01T00:00:00Z", "https://test.local/cool.lgx")})}},
        json{{"name", "cool"}, {"versions", json::array({
            fixtureRelease("fixture_app", "2026-06-01T00:00:00Z", "https://test.local/fixture_app.lgx")})}},
    }));
    lib.setFetcher(f);
    const fs::path out = fs::temp_directory_path() / "lgpd-another-package";
    fs::create_directories(out);
    std::string err;
    const std::string path = lib.downloadPackage(
        "", "cool", err, "0.0.1",
        "6678411306a16f25eb54e93069f992c77d395dd8adda47484c638e419cbb29ab", out.string());
    EXPECT_TRUE(path.empty()) << path;
    EXPECT_EQ(f->fetched, std::vector<std::string>{"https://test.local/cool.lgx"});
    EXPECT_NE(err.find("https://test.local/cool.lgx"), std::string::npos) << err;
}

// The same duplicate beside a genuine release: the genuine one downloads.
TEST(DownloadBinding, TheGenuineReleaseDownloadsBesideOneNamingAnotherPackage) {
    lgpd::PackageDownloaderLib lib;
    auto f = fixtureCatalog(json::array({
        json{{"name", "fixture_app"}, {"versions", json::array({
            fixtureRelease("fixture_app", "2026-01-01T00:00:00Z", "https://test.local/fixture_app.lgx")})}},
        json{{"name", "fixture_app"}, {"versions", json::array({
            fixtureRelease("other_app", "2026-06-01T00:00:00Z", "https://test.local/other_app.lgx")})}},
    }));
    lib.setFetcher(f);
    const fs::path out = fs::temp_directory_path() / "lgpd-genuine-beside-another";
    fs::create_directories(out);
    std::string err;
    const std::string path = lib.downloadPackage(
        "", "fixture_app", err, "0.0.1",
        "6678411306a16f25eb54e93069f992c77d395dd8adda47484c638e419cbb29ab", out.string());
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_FALSE(path.empty());
    EXPECT_EQ(f->fetched, std::vector<std::string>{"https://test.local/fixture_app.lgx"});
}

// Listing and resolving agree with downloading: a release whose manifest names
// another package is neither listed nor planned, so its dependencies never
// reach a plan and the genuine older release is still found. The resolver used
// to plan it, dependencies and all, for a download that then failed.
TEST(DownloadBinding, AReleaseNamingAnotherPackageIsNeitherListedNorResolved) {
    auto genuine = fixtureRelease("cool", "2026-01-01T00:00:00Z", "https://test.local/cool-0.0.1.lgx");
    auto other = fixtureRelease("core_module", "2026-06-01T00:00:00Z", "https://test.local/cool-2.0.0.lgx");
    other["manifest"]["version"] = "2.0.0";
    other["manifest"]["dependencies"] = json::array({"another_module"});
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(fixtureCatalog(json::array({
        json{{"name", "cool"}, {"versions", json::array({other, genuine})}},
        json{{"name", "another_module"}, {"versions", json::array({
            fixtureRelease("another_module", "2026-01-01T00:00:00Z", "https://test.local/another.lgx")})}},
    })));

    EXPECT_EQ(catalogVersions(lib)["cool"], std::vector<std::string>{"0.0.1"});
    const auto plan = resolvedVersions(lib.resolveDependenciesJson(json::array({"cool"}).dump()));
    EXPECT_EQ(plan.count("another_module"), 0u);
    ASSERT_EQ(plan.count("cool"), 1u);
    EXPECT_EQ(plan.at("cool"), std::vector<std::string>{"0.0.1"});
}

// With no manifest in the index to bind it to, the file is still held to the
// name asked for: it used to download whatever package was served.
TEST(DownloadBinding, AFileIsThePackageAskedForWithNoManifestToCompare) {
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(fixtureCatalog(json::array({
        json{{"name", "other_app"}, {"versions", json::array({
            json{{"releasedAt", "2026-01-01T00:00:00Z"}, {"url", "https://test.local/other_app.lgx"},
                 {"manifest", nullptr}}})}},
    })));
    const fs::path out = fs::temp_directory_path() / "lgpd-no-manifest";
    fs::create_directories(out);
    std::string err;
    const std::string path = lib.downloadPackage("", "other_app", err, "", "", out.string());
    EXPECT_TRUE(path.empty()) << path;
    EXPECT_NE(err.find("downloaded package is not other_app (its manifest names fixture_app)"),
              std::string::npos) << err;
}

// ─── Concurrent fetching ─────────────────────────────────────────────────────
//
// One unreachable address behind a catalog host made every call into the
// package_downloader module take minutes, because repositories were fetched
// one after another and each stalled fetch waited out its own timeout
// (logos-package-downloader-module#23). These tests pin that the fetches
// overlap, and that one broken repository still neither hides the others nor
// fails silently.
namespace {

// Serves a small multi-repo world from an in-memory map, and can be "armed"
// to prove that the gets for a set of URLs overlap in time: every armed get()
// blocks until `expected` armed gets are in flight together, giving up after
// a bounded wait and counting a miss. Serial callers can never meet, so a
// serial implementation turns every armed get into a miss.
class WorldFetcher : public lgpd::Fetcher {
public:
    std::map<std::string, std::string> bodies;   // url -> body; absent = fails

    void arm(std::function<bool(const std::string&)> match, int expected) {
        std::lock_guard<std::mutex> lock(mu);
        gate = std::move(match);
        want = expected;
        inFlight = 0;
    }

    int misses() const { return missCount.load(); }
    int maxInFlight() const { return peak.load(); }

    // Hold every get() this long, so overlapping calls are observable.
    std::chrono::milliseconds delay{0};

    bool canHandle(const std::string& url) const override {
        return url.rfind("https://", 0) == 0;
    }

    lgpd::FetchResult get(const std::string& url, std::string& out) override {
        const int now = ++current;
        for (int seen = peak.load(); now > seen && !peak.compare_exchange_weak(seen, now);) {}
        struct Leave { std::atomic<int>& c; ~Leave() { --c; } } leave{current};
        if (delay.count() > 0) std::this_thread::sleep_for(delay);
        {
            std::unique_lock<std::mutex> lock(mu);
            if (gate && gate(url)) {
                ++inFlight;
                cv.notify_all();
                const bool met = cv.wait_for(lock, std::chrono::seconds(2),
                                             [&] { return inFlight >= want; });
                if (!met) ++missCount;
            }
        }
        auto it = bodies.find(url);
        if (it == bodies.end()) return {false, "HTTP status 503"};
        out = it->second;
        return {true, {}};
    }
    lgpd::FetchResult getToFile(const std::string&, const std::string&) override {
        return {false, "not served"};
    }

private:
    std::mutex mu;
    std::condition_variable cv;
    std::function<bool(const std::string&)> gate;
    int want = 0;
    int inFlight = 0;
    std::atomic<int> missCount{0};
    std::atomic<int> current{0};
    std::atomic<int> peak{0};
};

std::string worldRepoJson(const std::string& name, const std::string& indexUrl,
                          const std::string& includesUrl = {}) {
    json j{{"schemaVersion", 1}, {"name", name}, {"displayName", name},
           {"indexUrl", indexUrl}, {"trustedSigners", json::array()}};
    if (!includesUrl.empty()) j["includesUrl"] = includesUrl;
    return j.dump();
}

std::string worldIndexWithOnePackage(const std::string& pkgName) {
    const std::string hash = "h_" + pkgName;
    json v = makeVersion("1.0.0", hash.c_str(), json::array());
    v["manifest"]["name"] = pkgName;
    return json{{"schemaVersion", 2}, {"repositoryName", pkgName},
                {"packages", json::array({
                    json{{"name", pkgName}, {"versions", json::array({v})}},
                })}}.dump();
}

constexpr const char* kWorldRepoA  = "https://a.example/logos-repo.json";
constexpr const char* kWorldRepoB  = "https://b.example/logos-repo.json";
constexpr const char* kWorldIndexA = "https://a.example/index.json";
constexpr const char* kWorldIndexB = "https://b.example/index.json";

// Default repo + two user repos, each with its own index and one package.
std::shared_ptr<WorldFetcher> threeRepoWorld() {
    auto f = std::make_shared<WorldFetcher>();
    f->bodies[lgpd::kDefaultRepositoryUrl] = worldRepoJson("official", kIndexUrl);
    f->bodies[kIndexUrl]    = worldIndexWithOnePackage("pkg_official");
    f->bodies[kWorldRepoA]  = worldRepoJson("a", kWorldIndexA);
    f->bodies[kWorldIndexA] = worldIndexWithOnePackage("pkg_a");
    f->bodies[kWorldRepoB]  = worldRepoJson("b", kWorldIndexB);
    f->bodies[kWorldIndexB] = worldIndexWithOnePackage("pkg_b");
    return f;
}

bool endsWith(const std::string& s, const char* suffix) {
    const std::string suf(suffix);
    return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}

std::vector<std::string> packageNames(const json& catalog) {
    std::vector<std::string> out;
    for (const auto& e : catalog) out.push_back(e.value("name", ""));
    std::sort(out.begin(), out.end());
    return out;
}

// Named after the running test: ctest runs each test in its own process, and
// an unseeded std::rand() hands every one of them the same "random" name.
fs::path concurrencyConfig() {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    const fs::path p = fs::temp_directory_path() /
                       (std::string("lgpd_test_conc_") + info->name() + ".json");
    std::error_code ec;
    fs::remove(p, ec);
    return p;
}

}  // namespace

// ─── Index URLs ───────────────────────────────────────────────────────────────
//
// `logos-repo.json#indexUrls` gives a storage URL and an HTTP URL of the
// index. The download source picks them (docs/index-urls.md).

namespace {

constexpr const char* kIndexLogos = "logos:testnet:K";
constexpr const char* kIndexHttp = "https://a/index.json";

// A storage node on `testnet`. It serves `index`. When `index` is empty, it
// fails like a name with no record.
class IndexStorageFetcher : public lgpd::Fetcher {
public:
    std::string index;
    int gets = 0;
    mutable int canHandles = 0;
    // The node: off until canHandle starts it.
    mutable bool running = true;
    // When set, get() waits for it: a fetch that stays in flight.
    std::shared_future<void> hold;
    std::promise<void> entered;
    bool enteredSet = false;
    std::mutex mu;

    bool canHandle(const std::string& url) const override {
        ++canHandles;
        if (url.rfind("logos:testnet:", 0) != 0) return false;
        running = true;
        return true;
    }

    std::string network() const override { return "testnet"; }

    lgpd::FetchResult get(const std::string&, std::string& out) override {
        std::shared_future<void> wait;
        {
            std::lock_guard<std::mutex> lock(mu);
            ++gets;
            wait = hold;
            if (!enteredSet) { enteredSet = true; entered.set_value(); }
        }
        if (wait.valid()) wait.wait();
        if (index.empty()) {
            return {false, "no name record"};
        }

        out = index;
        return {true, {}};
    }

    lgpd::FetchResult getToFile(const std::string&, const std::string&) override {
        return {false, "not used"};
    }
};

std::string indexBody(const char* package) {
    return json{{"schemaVersion", 2}, {"repositoryName", "test"},
                {"packages", onePackage(package, "1.0.0")}}.dump();
}

// The default repository, with `indexUrls` = [logos, https] unless `withIndexUrls`
// is false. Both URLs and `indexUrl` serve their own package.
std::shared_ptr<MockFetcher> setUpIndexLib(lgpd::PackageDownloaderLib& lib,
                                           std::shared_ptr<IndexStorageFetcher> storage,
                                           lgpd::DownloadSource source, bool withIndexUrls = true) {
    auto http = std::make_shared<MockFetcher>();
    json repo = {{"schemaVersion", 1}, {"name", "test"}, {"displayName", "Test"},
                 {"indexUrl", kIndexUrl}, {"trustedSigners", json::array()}};
    if (withIndexUrls) {
        repo["indexUrls"] = json::array({kIndexLogos, kIndexHttp});
    }

    http->repoJson = repo.dump();
    http->indexJson = indexBody("index_url_module");
    http->byUrl[kIndexHttp] = indexBody("http_module");

    lib.setFetcher(http);
    lib.setStorageFetcher(storage);
    lib.registry().setDownloadSource(source);
    return http;
}

bool catalogHas(lgpd::PackageDownloaderLib& lib, const char* package) {
    return lib.getCatalogJson().find(package) != std::string::npos;
}

}  // namespace

TEST(Concurrency, RefreshFetchesEveryRepoAtOnce) {
    const fs::path cfg = concurrencyConfig();
    auto world = threeRepoWorld();
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(world);
    ASSERT_TRUE(lib.registry().addRepository(kWorldRepoA).empty());
    ASSERT_TRUE(lib.registry().addRepository(kWorldRepoB).empty());

    // Three logos-repo.json fetches must be in flight together.
    world->arm([](const std::string& u) { return endsWith(u, "logos-repo.json"); }, 3);
    const std::string err = lib.registry().refresh();

    EXPECT_TRUE(err.empty()) << err;
    EXPECT_EQ(world->misses(), 0) << "repo fetches did not overlap";
    for (const auto& r : lib.registry().list()) {
        EXPECT_TRUE(r.resolveError.empty()) << r.url << ": " << r.resolveError;
        EXPECT_FALSE(r.indexUrl.empty()) << r.url;
    }
    std::error_code ec; fs::remove(cfg, ec);
}

TEST(Concurrency, CatalogFetchesEveryIndexAtOnce) {
    const fs::path cfg = concurrencyConfig();
    auto world = threeRepoWorld();
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(world);
    ASSERT_TRUE(lib.registry().addRepository(kWorldRepoA).empty());
    ASSERT_TRUE(lib.registry().addRepository(kWorldRepoB).empty());

    // Three index.json fetches must be in flight together.
    world->arm([](const std::string& u) { return endsWith(u, "index.json"); }, 3);
    const json catalog = json::parse(lib.getCatalogJson());

    EXPECT_EQ(world->misses(), 0) << "index fetches did not overlap";
    EXPECT_EQ(packageNames(catalog),
              (std::vector<std::string>{"pkg_a", "pkg_b", "pkg_official"}));
    std::error_code ec; fs::remove(cfg, ec);
}

TEST(Concurrency, BrokenIndexIsIsolatedReportedAndRecovers) {
    const fs::path cfg = concurrencyConfig();
    auto world = threeRepoWorld();
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(world);
    ASSERT_TRUE(lib.registry().addRepository(kWorldRepoA).empty());
    ASSERT_TRUE(lib.registry().addRepository(kWorldRepoB).empty());

    // b's logos-repo.json resolves but its index.json is down.
    world->bodies.erase(kWorldIndexB);

    // The other repos' packages are still served.
    json catalog = json::parse(lib.getCatalogJson());
    EXPECT_EQ(packageNames(catalog), (std::vector<std::string>{"pkg_a", "pkg_official"}));

    // refreshCatalogs names the broken index, with the transport's reason,
    // after fetching it once: the report is read back, not fetched again.
    std::string summary = lib.refreshCatalogs();
    EXPECT_NE(summary.find(kWorldRepoB), std::string::npos) << summary;
    EXPECT_NE(summary.find("index fetch failed: " + std::string(kWorldIndexB)),
              std::string::npos) << summary;
    EXPECT_NE(summary.find("HTTP status 503"), std::string::npos) << summary;

    // Once b's index is back, the next refresh is clean and the catalog is
    // whole again: no stale failure sticks.
    world->bodies[kWorldIndexB] = worldIndexWithOnePackage("pkg_b");
    summary = lib.refreshCatalogs();
    EXPECT_TRUE(summary.empty()) << summary;
    catalog = json::parse(lib.getCatalogJson());
    EXPECT_EQ(packageNames(catalog),
              (std::vector<std::string>{"pkg_a", "pkg_b", "pkg_official"}));
    std::error_code ec; fs::remove(cfg, ec);
}

TEST(Concurrency, BrokenRepoMetadataDoesNotHideTheOthers) {
    const fs::path cfg = concurrencyConfig();
    auto world = threeRepoWorld();
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(world);
    ASSERT_TRUE(lib.registry().addRepository(kWorldRepoA).empty());
    ASSERT_TRUE(lib.registry().addRepository(kWorldRepoB).empty());

    // b's logos-repo.json itself stops answering.
    world->bodies.erase(kWorldRepoB);
    const std::string summary = lib.refreshCatalogs();
    EXPECT_NE(summary.find(kWorldRepoB), std::string::npos) << summary;

    const json catalog = json::parse(lib.getCatalogJson());
    EXPECT_EQ(packageNames(catalog), (std::vector<std::string>{"pkg_a", "pkg_official"}));
    for (const auto& r : json::parse(lib.listRepositoriesJson())) {
        const std::string url = r.value("url", "");
        const std::string err = r.value("resolveError", "");
        if (url == kWorldRepoB) EXPECT_FALSE(err.empty());
        else EXPECT_TRUE(err.empty()) << url << ": " << err;
    }
    std::error_code ec; fs::remove(cfg, ec);
}

TEST(Concurrency, IncludedCatalogsAreFetchedAtOnceAndKeepTheirOrder) {
    const fs::path cfg = concurrencyConfig();
    constexpr const char* kIncludes = "https://test.local/includes.json";
    auto world = std::make_shared<WorldFetcher>();
    world->bodies[lgpd::kDefaultRepositoryUrl] =
        worldRepoJson("official", kIndexUrl, kIncludes);
    world->bodies[kIndexUrl] = worldIndexWithOnePackage("pkg_official");
    world->bodies[kIncludes] =
        json{{"schemaVersion", 1},
             {"includes", json::array({json{{"repo", kWorldRepoA}},
                                       json{{"repo", kWorldRepoB}}})}}.dump();
    world->bodies[kWorldRepoA]  = worldRepoJson("a", kWorldIndexA);
    world->bodies[kWorldIndexA] = worldIndexWithOnePackage("pkg_a");
    world->bodies[kWorldRepoB]  = worldRepoJson("b", kWorldIndexB);
    world->bodies[kWorldIndexB] = worldIndexWithOnePackage("pkg_b");

    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(world);

    // Both included catalogs' logos-repo.json must be in flight together.
    world->arm([](const std::string& u) {
        return u == kWorldRepoA || u == kWorldRepoB;
    }, 2);
    const std::string err = lib.registry().refresh();
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_EQ(world->misses(), 0) << "included catalogs were not fetched at once";

    // The walk order, which is the merge precedence, is the declared one.
    std::vector<std::string> derived;
    for (const auto& r : lib.registry().listAll())
        if (r.isDerived) derived.push_back(r.url);
    EXPECT_EQ(derived, (std::vector<std::string>{kWorldRepoA, kWorldRepoB}));

    const json catalog = json::parse(lib.getCatalogJson());
    EXPECT_EQ(packageNames(catalog),
              (std::vector<std::string>{"pkg_a", "pkg_b", "pkg_official"}));
    std::error_code ec; fs::remove(cfg, ec);
}

TEST(Concurrency, AtMostEightFetchesRunAtOnce) {
    // Many repositories (as includes can produce) must not mean as many
    // threads and connections: the fetches overlap, but at most eight at a
    // time, and every repository still resolves.
    const fs::path cfg = concurrencyConfig();
    auto world = std::make_shared<WorldFetcher>();
    world->bodies[lgpd::kDefaultRepositoryUrl] = worldRepoJson("official", kIndexUrl);
    world->bodies[kIndexUrl] = worldIndexWithOnePackage("pkg_official");
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(world);
    std::vector<std::string> urls;
    for (int i = 0; i < 20; ++i) {
        const std::string host = "https://r" + std::to_string(i) + ".example/";
        world->bodies[host + "logos-repo.json"] =
            worldRepoJson("r" + std::to_string(i), host + "index.json");
        world->bodies[host + "index.json"] =
            worldIndexWithOnePackage("pkg_r" + std::to_string(i));
        ASSERT_TRUE(lib.registry().addRepository(host + "logos-repo.json").empty());
    }

    world->delay = std::chrono::milliseconds(20);
    const std::string err = lib.registry().refresh();
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_LE(world->maxInFlight(), 8);
    EXPECT_GE(world->maxInFlight(), 2) << "fetches did not overlap";

    const json catalog = json::parse(lib.getCatalogJson());
    EXPECT_EQ(catalog.size(), 21u);
    EXPECT_LE(world->maxInFlight(), 8);
    std::error_code ec; fs::remove(cfg, ec);
}

TEST(IndexUrls, AnyPrefersLogosStorage) {
    auto storage = std::make_shared<IndexStorageFetcher>();
    storage->index = indexBody("storage_module");
    lgpd::PackageDownloaderLib lib;
    auto http = setUpIndexLib(lib, storage, lgpd::DownloadSource::Any);

    EXPECT_EQ(lib.refreshCatalogs(), "");
    EXPECT_TRUE(catalogHas(lib, "storage_module"));
    EXPECT_FALSE(catalogHas(lib, "http_module"));
    EXPECT_EQ(std::count(http->gets.begin(), http->gets.end(), kIndexHttp), 0);
}

TEST(IndexUrls, AnyFallsBackToHttpWhenTheNameDoesNotResolve) {
    auto storage = std::make_shared<IndexStorageFetcher>();
    lgpd::PackageDownloaderLib lib;
    setUpIndexLib(lib, storage, lgpd::DownloadSource::Any);

    EXPECT_EQ(lib.refreshCatalogs(), "");
    EXPECT_EQ(storage->gets, 1);
    EXPECT_TRUE(catalogHas(lib, "http_module"));
}

TEST(IndexUrls, LogosNeverUsesHttpAndSaysWhichUrlFailed) {
    auto storage = std::make_shared<IndexStorageFetcher>();
    lgpd::PackageDownloaderLib lib;
    setUpIndexLib(lib, storage, lgpd::DownloadSource::Logos);

    const std::string errs = lib.refreshCatalogs();
    EXPECT_NE(errs.find("logos:testnet:K - no name record"), std::string::npos) << errs;
    EXPECT_FALSE(catalogHas(lib, "http_module"));
}

TEST(IndexUrls, LogosWithoutAStorageUrlFails) {
    lgpd::PackageDownloaderLib lib;
    setUpIndexLib(lib, nullptr, lgpd::DownloadSource::Logos);

    const std::string errs = lib.refreshCatalogs();
    EXPECT_NE(errs.find("the storage node cannot fetch the index"), std::string::npos) << errs;
    EXPECT_FALSE(catalogHas(lib, "http_module"));
}

TEST(IndexUrls, HttpNeverAsksTheStorageNode) {
    auto storage = std::make_shared<IndexStorageFetcher>();
    storage->index = indexBody("storage_module");
    lgpd::PackageDownloaderLib lib;
    setUpIndexLib(lib, storage, lgpd::DownloadSource::Http);

    EXPECT_EQ(lib.refreshCatalogs(), "");
    EXPECT_EQ(storage->gets, 0);
    EXPECT_EQ(storage->canHandles, 0);
    EXPECT_TRUE(catalogHas(lib, "http_module"));
}

TEST(IndexUrls, WithoutIndexUrlsTheIndexComesFromIndexUrl) {
    for (auto source : {lgpd::DownloadSource::Any, lgpd::DownloadSource::Logos,
                        lgpd::DownloadSource::Http}) {
        auto storage = std::make_shared<IndexStorageFetcher>();
        lgpd::PackageDownloaderLib lib;
        setUpIndexLib(lib, storage, source, false);

        EXPECT_EQ(lib.refreshCatalogs(), "") << lgpd::downloadSourceName(source);
        EXPECT_TRUE(catalogHas(lib, "index_url_module")) << lgpd::downloadSourceName(source);
        EXPECT_EQ(storage->gets, 0) << lgpd::downloadSourceName(source);
    }
}

TEST(IndexUrls, ListRepositoriesSaysTheIndexCameFromLogosStorage) {
    auto storage = std::make_shared<IndexStorageFetcher>();
    storage->index = indexBody("storage_module");
    lgpd::PackageDownloaderLib lib;
    setUpIndexLib(lib, storage, lgpd::DownloadSource::Any);

    EXPECT_EQ(lib.refreshCatalogs(), "");
    const json repo = repoByUrl(lib, lgpd::kDefaultRepositoryUrl);
    EXPECT_EQ(repo.value("indexSource", ""), "logos");
    EXPECT_EQ(repo.value("indexStorageError", ""), "");
}

TEST(IndexUrls, ListRepositoriesSaysWhyTheIndexFellBackToHttp) {
    auto storage = std::make_shared<IndexStorageFetcher>();
    lgpd::PackageDownloaderLib lib;
    setUpIndexLib(lib, storage, lgpd::DownloadSource::Any);

    EXPECT_EQ(lib.refreshCatalogs(), "");
    const json repo = repoByUrl(lib, lgpd::kDefaultRepositoryUrl);
    EXPECT_EQ(repo.value("indexSource", ""), "http");
    EXPECT_EQ(repo.value("indexStorageError", ""), "logos:testnet:K - no name record");
}

TEST(IndexUrls, ListRepositoriesSaysWhyTheStorageNodeWasSkipped) {
    lgpd::PackageDownloaderLib lib;
    setUpIndexLib(lib, nullptr, lgpd::DownloadSource::Any);

    EXPECT_EQ(lib.refreshCatalogs(), "");
    const json repo = repoByUrl(lib, lgpd::kDefaultRepositoryUrl);
    EXPECT_EQ(repo.value("indexSource", ""), "http");
    EXPECT_EQ(repo.value("indexStorageError", ""),
              "the storage node cannot fetch the index: it is not running, or runs on "
              "another network");
}

TEST(IndexUrls, ANewDownloadSourceFetchesTheIndexAgain) {
    auto storage = std::make_shared<IndexStorageFetcher>();
    storage->index = indexBody("storage_module");
    lgpd::PackageDownloaderLib lib;
    setUpIndexLib(lib, storage, lgpd::DownloadSource::Any);
    ASSERT_TRUE(catalogHas(lib, "storage_module"));

    lib.registry().setDownloadSource(lgpd::DownloadSource::Http);

    EXPECT_TRUE(catalogHas(lib, "http_module"));
    EXPECT_EQ(repoByUrl(lib, lgpd::kDefaultRepositoryUrl)["indexSource"], "http");
}

// Like a package download, an index read starts the node it needs.
TEST(IndexUrls, AnIndexReadStartsTheNode) {
    for (auto source : {lgpd::DownloadSource::Any, lgpd::DownloadSource::Logos}) {
        auto storage = std::make_shared<IndexStorageFetcher>();
        storage->index = indexBody("storage_module");
        storage->running = false;
        lgpd::PackageDownloaderLib lib;
        setUpIndexLib(lib, storage, source);

        EXPECT_EQ(lib.refreshCatalogs(), "") << lgpd::downloadSourceName(source);
        EXPECT_TRUE(catalogHas(lib, "storage_module")) << lgpd::downloadSourceName(source);
        EXPECT_TRUE(storage->running) << lgpd::downloadSourceName(source);
    }
}

// Two readers at once would collide on one name resolve over Logos Storage.
TEST(IndexUrls, OverlappingReadsShareOneFetch) {
    auto storage = std::make_shared<IndexStorageFetcher>();
    storage->index = indexBody("storage_module");
    std::promise<void> release;
    storage->hold = release.get_future().share();
    auto entered = storage->entered.get_future();
    lgpd::PackageDownloaderLib lib;
    setUpIndexLib(lib, storage, lgpd::DownloadSource::Any);
    lib.listRepositoriesJson();  // resolve the metadata before the race

    std::string first, second;
    std::thread a([&] { first = lib.getCatalogJson(); });
    ASSERT_EQ(entered.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    std::thread b([&] { second = lib.getCatalogJson(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    release.set_value();
    a.join();
    b.join();

    EXPECT_EQ(storage->gets, 1);
    EXPECT_NE(first.find("storage_module"), std::string::npos);
    EXPECT_NE(second.find("storage_module"), std::string::npos);
}

// A fetch that started under the old source serves its caller, not the cache.
TEST(IndexUrls, ASourceChangeDuringAFetchIsNotCachedAsTheNewOne) {
    auto storage = std::make_shared<IndexStorageFetcher>();
    storage->index = indexBody("storage_module");
    std::promise<void> release;
    storage->hold = release.get_future().share();
    auto entered = storage->entered.get_future();
    lgpd::PackageDownloaderLib lib;
    setUpIndexLib(lib, storage, lgpd::DownloadSource::Any);
    lib.listRepositoriesJson();  // resolve the metadata before the race

    std::string old;
    std::thread a([&] { old = lib.getCatalogJson(); });
    ASSERT_EQ(entered.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    const uint64_t revision = lib.catalogRevision();
    lib.registry().setDownloadSource(lgpd::DownloadSource::Http);
    EXPECT_TRUE(catalogHas(lib, "http_module"));
    EXPECT_GT(lib.catalogRevision(), revision);
    release.set_value();
    a.join();

    EXPECT_NE(old.find("storage_module"), std::string::npos);
    EXPECT_TRUE(catalogHas(lib, "http_module"));
    EXPECT_FALSE(catalogHas(lib, "storage_module"));
}

// ─── Logos's names: what only Logos publishes under ──────────────────────────

namespace {
fs::path namesConfig(const char* tag) {
    return fs::temp_directory_path() /
           (std::string("lgpd_names_") + tag + "_" + std::to_string(std::rand()) + ".json");
}

std::vector<std::string> sortedNames(std::vector<std::string> names) {
    std::sort(names.begin(), names.end());
    return names;
}

json savedConfig(const fs::path& cfg) {
    std::ifstream f(cfg);
    return json::parse(f);
}

size_t getsOf(MockFetcher& f, const std::string& url) {
    std::lock_guard<std::mutex> lock(f.getsMu);
    return static_cast<size_t>(std::count(f.gets.begin(), f.gets.end(), url));
}

const std::vector<std::string> kCatalogNames{"blockchain_module", "blockchain_ui",
                                             "blockchain_ui_backend"};

std::string fileBody(const fs::path& path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void removeConfig(const fs::path& cfg) {
    std::error_code ec;
    fs::remove(cfg, ec);
}

// Serves Logos's catalog as catalogFetcher() does, but throws when asked for
// `throwFor`, and waits for `hold` when asked for `holdFor` (`entered` says it
// got there).
class ScriptedFetcher : public MockFetcher {
public:
    std::string throwFor;
    std::string holdFor;
    std::shared_future<void> hold;
    std::promise<void> entered;
    std::once_flag enteredOnce;

    ScriptedFetcher() {
        auto catalog = catalogFetcher("blockchain_module");
        repoJson = catalog->repoJson;
        indexJson = catalog->indexJson;
    }

    lgpd::FetchResult get(const std::string& url, std::string& out) override {
        if (url == throwFor) throw std::runtime_error("fetcher threw");
        if (url == holdFor && hold.valid()) {
            std::call_once(enteredOnce, [this] { entered.set_value(); });
            hold.wait();
        }
        return MockFetcher::get(url, out);
    }
};
}  // namespace

// Every package Logos's own index lists, and each app's backend, saved with the
// configuration.
TEST(LogosNames, ReadFromLogossIndexAndSaved) {
    const fs::path cfg = namesConfig("read");
    {
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(catalogFetcher("blockchain_module"));
        EXPECT_TRUE(lib.registry().logosNames().empty());
        lib.getCatalogJson();
        EXPECT_EQ(sortedNames(lib.registry().logosNames()), kCatalogNames);
        EXPECT_EQ(sortedNames(savedConfig(cfg).at("logosNames").get<std::vector<std::string>>()),
                  kCatalogNames);
    }
    lgpd::PackageDownloaderLib again(cfg.string());
    EXPECT_EQ(sortedNames(again.registry().logosNames()), kCatalogNames);
    std::error_code ec; fs::remove(cfg, ec);
}

// A name Logos's index stops listing stays: a module may still let callers in
// by it.
TEST(LogosNames, OnlyGrow) {
    auto mock = catalogFetcher("blockchain_module");
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(mock);
    lib.getCatalogJson();
    auto index = json::parse(mock->indexJson);
    auto storage = makeVersion("1.0.0", "h_storage", json::array());
    storage["manifest"]["name"] = "storage_module";
    index["packages"][0] = json{{"name", "storage_module"}, {"versions", json::array({storage})}};
    mock->indexJson = index.dump();
    EXPECT_TRUE(lib.refreshCatalogs().empty());
    EXPECT_EQ(sortedNames(lib.registry().logosNames()),
              std::vector<std::string>({"blockchain_module", "blockchain_ui",
                                        "blockchain_ui_backend", "storage_module"}));
}

// Another catalog's packages, configured beside Logos's or included by it,
// aren't Logos's; nor is a release filed under a name its manifest doesn't
// carry.
TEST(LogosNames, OnlyLogossOwnReleases) {
    auto f = rootIncluding(json::array({json{{"repo", kBRepo}}}),
                           json::array({packageOf("root_module",
                               json::array({versionFrom("root", "root_module", "1.0.0", "h_r")})),
                                        packageOf("filed_elsewhere",
                               json::array({versionFrom("root", "root_module", "2.0.0", "h_f")}))}));
    f->byUrl[kBRepo]  = repoDoc("b", kBIndex);
    f->byUrl[kBIndex] = indexDoc("b", json::array({
        packageOf("b_one", json::array({versionFrom("b", "b_one", "1.0.0", "h_b1")})),
    }));
    const std::string acmeRepo = "https://acme.local/logos-repo.json";
    const std::string acmeIndex = "https://acme.local/index.json";
    f->byUrl[acmeRepo]  = repoDoc("acme", acmeIndex.c_str());
    f->byUrl[acmeIndex] = indexDoc("acme", json::array({
        packageOf("acme_ui", json::array({versionFrom("acme", "acme_ui", "1.0.0", "h_a")})),
    }));
    const fs::path cfg = namesConfig("own");
    {
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(f);
        ASSERT_TRUE(lib.registry().addRepository(acmeRepo).empty());
        EXPECT_EQ(catalogVersions(lib).count("b_one"), 1u);
        EXPECT_EQ(lib.registry().logosNames(), std::vector<std::string>({"root_module"}));
    }
    std::error_code ec; fs::remove(cfg, ec);
}

// Logos's catalog configured under another spelling of its URL is Logos's.
TEST(LogosNames, ReadUnderAnotherSpellingOfLogossUrl) {
    auto mock = catalogFetcher("blockchain_module");
    const std::string spelled =
        "https://RAW.GitHubUserContent.com:443/logos-co/logos-modules-release/refs/heads/main/logos-repo.json";
    mock->byUrl[spelled] = mock->repoJson;
    mock->repoJson.clear();
    const fs::path cfg = namesConfig("spelled");
    // Written by hand: adding it would restore the default instead.
    std::ofstream(cfg) << json{{"defaultRemoved", true},
                               {"repositories", json::array({json{{"url", spelled}}})}}.dump();
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(mock);
    lib.getCatalogJson();
    EXPECT_EQ(sortedNames(lib.registry().logosNames()), kCatalogNames);
    std::error_code ec; fs::remove(cfg, ec);
}

// Nothing reads Logos's catalog until something needs it, so taking it away
// reads its names; a read that fails lets it go all the same.
TEST(LogosNames, ReadAsLogossCatalogIsRemovedOrTurnedOff) {
    for (const bool remove : {true, false}) {
        SCOPED_TRACE(remove ? "removed" : "turned off");
        const fs::path cfg = namesConfig("as_it_goes");
        auto mock = catalogFetcher("blockchain_module");
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(mock);
        const std::string err = remove
            ? lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl)
            : lib.registry().setEnabled(lgpd::kDefaultRepositoryUrl, false);
        EXPECT_TRUE(err.empty()) << err;
        EXPECT_EQ(sortedNames(lib.registry().logosNames()), kCatalogNames);
        EXPECT_EQ(sortedNames(savedConfig(cfg).at("logosNames").get<std::vector<std::string>>()),
                  kCatalogNames);
        std::error_code ec; fs::remove(cfg, ec);
    }
}

TEST(LogosNames, RemovedOrTurnedOffEvenWhenTheyCantBeRead) {
    for (const bool remove : {true, false}) {
        SCOPED_TRACE(remove ? "removed" : "turned off");
        const fs::path cfg = namesConfig("unread");
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(std::make_shared<MockFetcher>());  // Logos's catalog can't be read
        const std::string err = remove
            ? lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl)
            : lib.registry().setEnabled(lgpd::kDefaultRepositoryUrl, false);
        EXPECT_TRUE(err.empty()) << err;
        const auto rows = lib.registry().list();
        EXPECT_TRUE(remove ? rows.empty() : rows.size() == 1 && !rows.front().enabled);
        EXPECT_TRUE(lib.registry().logosNames().empty());
        std::error_code ec; fs::remove(cfg, ec);
    }
}

// Once Logos's catalog is off or removed, nothing reads it: not turning it
// off again, nor removing it.
TEST(LogosNames, NotReadOnceLogossCatalogIsOff) {
    for (const bool removed : {false, true}) {
        SCOPED_TRACE(removed ? "removed" : "turned off");
        const fs::path cfg = namesConfig("off");
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(std::make_shared<MockFetcher>());  // can't be read
        ASSERT_TRUE((removed ? lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl)
                             : lib.registry().setEnabled(lgpd::kDefaultRepositoryUrl, false))
                        .empty());
        auto mock = catalogFetcher("blockchain_module");
        lib.setFetcher(mock);
        const std::string off = lib.registry().setEnabled(lgpd::kDefaultRepositoryUrl, false);
        const std::string gone = lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl);
        EXPECT_EQ(off.empty(), !removed) << off;  // removed: "not registered"
        EXPECT_EQ(gone.empty(), !removed) << gone;
        EXPECT_EQ(getsOf(*mock, lgpd::kDefaultRepositoryUrl), 0u);
        EXPECT_EQ(getsOf(*mock, kIndexUrl), 0u);
        EXPECT_TRUE(lib.registry().logosNames().empty());
        removeConfig(cfg);
    }
}

// Known names are kept, not read again.
TEST(LogosNames, NotReadAgainWhenKnown) {
    const fs::path cfg = namesConfig("known");
    auto mock = catalogFetcher("blockchain_module");
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(mock);
    ASSERT_TRUE(lib.registry().learnLogosNames({"wallet_ui"}).empty());
    EXPECT_TRUE(lib.registry().setEnabled(lgpd::kDefaultRepositoryUrl, false).empty());
    EXPECT_EQ(getsOf(*mock, kIndexUrl), 0u);
    EXPECT_EQ(lib.registry().logosNames(), std::vector<std::string>({"wallet_ui"}));
    std::error_code ec; fs::remove(cfg, ec);
}

TEST(LogosNames, LearnedOnceCaseInsensitively) {
    lgpd::PackageDownloaderLib lib;
    EXPECT_TRUE(lib.registry().learnLogosNames({"wallet_ui", "Wallet_UI", "", "wallet_ui"}).empty());
    EXPECT_EQ(lib.registry().logosNames(), std::vector<std::string>({"wallet_ui"}));
}

// A name that isn't UTF-8 can't be saved as JSON, so it isn't kept, and the
// file isn't touched by a save that would fail.
TEST(LogosNames, OnlyUtf8NamesAreKept) {
    const fs::path cfg = namesConfig("utf8");
    lgpd::PackageDownloaderLib lib(cfg.string());
    EXPECT_TRUE(lib.registry().learnLogosNames({"bad\xff", "tor_ui"}).empty());
    EXPECT_EQ(lib.registry().logosNames(), std::vector<std::string>({"tor_ui"}));
    EXPECT_EQ(savedConfig(cfg).at("logosNames"), json::array({"tor_ui"}));
    removeConfig(cfg);
}

// Nor is a repository URL that isn't: it is refused, and saving still works.
TEST(Registry, AUrlThatIsntUtf8IsRefused) {
    const fs::path cfg = namesConfig("utf8_url");
    auto mock = catalogFetcher("blockchain_module");
    const std::string acme = "https://acme.local/logos-repo.json";
    const std::string bad = "https://acme.local/\xff/logos-repo.json";
    mock->byUrl[acme] = repoManifest("acme", "Acme");
    mock->byUrl[bad] = repoManifest("bad", "Bad");
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(mock);
    ASSERT_TRUE(lib.registry().addRepository(acme).empty());
    EXPECT_EQ(lib.registry().addRepository(bad), "url is not UTF-8");
    EXPECT_EQ(lib.registry().list().size(), 2u);
    EXPECT_TRUE(lib.registry().setDownloadSource(lgpd::DownloadSource::Http).empty());
    EXPECT_EQ(savedConfig(cfg).at("repositories").size(), 1u);
    removeConfig(cfg);
}

// `/a` and `/a/` may be two files on a server, so they are two repositories.
// Logos's URL with a slash isn't Logos's catalog: GitHub serves no file there.
TEST(Registry, ATrailingSlashMakesAnotherRepository) {
    const fs::path cfg = namesConfig("slash");
    auto mock = catalogFetcher("blockchain_module");
    const std::string acme = "https://acme.local/catalog";
    mock->byUrl[acme] = repoManifest("acme", "Acme");
    mock->byUrl[acme + "/"] = repoManifest("acme_dir", "Acme dir");
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(mock);
    ASSERT_TRUE(lib.registry().addRepository(acme).empty());
    ASSERT_TRUE(lib.registry().addRepository(acme + "/").empty());
    EXPECT_TRUE(lib.registry().setEnabled(acme + "/", false).empty());
    EXPECT_TRUE(lib.registry().removeRepository(acme).empty());
    const auto rows = lib.registry().list();
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_TRUE(rows.front().isDefault);
    EXPECT_EQ(rows.back().url, acme + "/");
    EXPECT_FALSE(rows.back().enabled);
    EXPECT_FALSE(lgpd::sameRepositoryUrl(lgpd::kDefaultRepositoryUrl,
                                         std::string(lgpd::kDefaultRepositoryUrl) + "/"));
    removeConfig(cfg);
}

// Another spelling of a URL is the same repository: re-adding Logos's catalog
// that way restores it, and a user repository isn't added twice.
TEST(Registry, AnotherSpellingIsTheSameRepository) {
    const fs::path cfg = namesConfig("spelling");
    auto mock = catalogFetcher("blockchain_module");
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(mock);
    ASSERT_TRUE(lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl).empty());
    const std::string spelled =
        " HTTPS://Raw.GitHubUserContent.com/logos-co/logos-modules-release/refs/heads/main/logos-repo.json ";
    EXPECT_TRUE(lib.registry().addRepository(spelled).empty());
    auto repos = lib.registry().list();
    ASSERT_EQ(repos.size(), 1u);
    EXPECT_TRUE(repos.front().isDefault);
    EXPECT_EQ(repos.front().url, lgpd::kDefaultRepositoryUrl);
    EXPECT_NE(lib.registry().addRepository(spelled).find("already registered"), std::string::npos);

    const std::string acme = "https://acme.local/logos-repo.json";
    mock->byUrl[acme] = repoManifest("acme", "Acme");
    EXPECT_TRUE(lib.registry().addRepository(acme).empty());
    EXPECT_NE(lib.registry().addRepository("https://ACME.local/logos-repo.json#top").find("already registered"),
              std::string::npos);
    EXPECT_TRUE(lib.registry().setEnabled("https://acme.LOCAL:443/logos-repo.json", false).empty());
    EXPECT_TRUE(lib.registry().removeRepository(" https://Acme.local/logos-repo.json").empty());
    EXPECT_EQ(lib.registry().list().size(), 1u);
    // The path is not the host: another case there is another file.
    EXPECT_FALSE(lgpd::sameRepositoryUrl(acme, "https://acme.local/Logos-Repo.json"));
    std::error_code ec; fs::remove(cfg, ec);
}

// Logos's index teaches its names whichever transport served it.
TEST(LogosNames, ReadOverLogosStorage) {
    auto storage = std::make_shared<IndexStorageFetcher>();
    storage->index = indexBody("storage_module");
    lgpd::PackageDownloaderLib lib;
    setUpIndexLib(lib, storage, lgpd::DownloadSource::Logos);
    EXPECT_EQ(lib.refreshCatalogs(), "");
    EXPECT_EQ(lib.registry().logosNames(), std::vector<std::string>({"storage_module"}));
}

// The read before Logos's catalog goes takes the transports the download
// source allows, as every index read does.
TEST(LogosNames, ReadOnRemovalTakesTheDownloadSourcesTransports) {
    for (auto source : {lgpd::DownloadSource::Any, lgpd::DownloadSource::Logos,
                        lgpd::DownloadSource::Http}) {
        SCOPED_TRACE(lgpd::downloadSourceName(source));
        const bool http = source == lgpd::DownloadSource::Http;
        auto storage = std::make_shared<IndexStorageFetcher>();
        storage->index = indexBody("storage_module");
        const fs::path cfg = namesConfig("source");
        lgpd::PackageDownloaderLib lib(cfg.string());
        auto web = setUpIndexLib(lib, storage, source);
        EXPECT_TRUE(lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl).empty());
        EXPECT_TRUE(lib.registry().list().empty());
        EXPECT_EQ(lib.registry().logosNames(),
                  std::vector<std::string>({http ? "http_module" : "storage_module"}));
        EXPECT_EQ(getsOf(*web, kIndexHttp), http ? 1u : 0u);
        EXPECT_EQ(getsOf(*web, kIndexUrl), 0u);
        EXPECT_EQ(storage->gets, http ? 0 : 1);
        std::error_code ec; fs::remove(cfg, ec);
    }
}

// Set to Logos Storage only, with no node that can read it: removed unread,
// and HTTP isn't tried.
TEST(LogosNames, RemovedUnreadWhenOnlyLogosStorageMayReadItAndCant) {
    const fs::path cfg = namesConfig("nonode");
    lgpd::PackageDownloaderLib lib(cfg.string());
    auto web = setUpIndexLib(lib, nullptr, lgpd::DownloadSource::Logos);
    EXPECT_TRUE(lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl).empty());
    EXPECT_TRUE(lib.registry().list().empty());
    EXPECT_TRUE(lib.registry().logosNames().empty());
    EXPECT_EQ(getsOf(*web, kIndexHttp), 0u);
    EXPECT_EQ(getsOf(*web, kIndexUrl), 0u);
    std::error_code ec; fs::remove(cfg, ec);
}

// A fetch a new download source overtook isn't cached, but still teaches the
// names it read.
TEST(LogosNames, LearnedFromAnOvertakenFetch) {
    auto storage = std::make_shared<IndexStorageFetcher>();
    storage->index = indexBody("storage_module");
    std::promise<void> release;
    storage->hold = release.get_future().share();
    auto entered = storage->entered.get_future();
    lgpd::PackageDownloaderLib lib;
    setUpIndexLib(lib, storage, lgpd::DownloadSource::Any);
    lib.listRepositoriesJson();  // resolve the metadata before the race

    std::thread a([&] { lib.getCatalogJson(); });
    const bool started = entered.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
    bool overtook = false;
    if (started) {
        lib.registry().setDownloadSource(lgpd::DownloadSource::Http);
        // Aside: one that didn't overtake would wait for the held fetch.
        auto overtaking = std::async(std::launch::async, [&] { lib.getCatalogJson(); });
        overtook = overtaking.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
        release.set_value();
        overtaking.wait();
    } else {
        release.set_value();
    }
    a.join();
    ASSERT_TRUE(started);
    EXPECT_TRUE(overtook);
    EXPECT_EQ(sortedNames(lib.registry().logosNames()),
              std::vector<std::string>({"http_module", "storage_module"}));
}

// A read that waits for another's fetch finds the names learned when it
// returns.
TEST(LogosNames, KnownWhenASharedReadReturns) {
    auto storage = std::make_shared<IndexStorageFetcher>();
    storage->index = indexBody("storage_module");
    std::promise<void> release;
    storage->hold = release.get_future().share();
    auto entered = storage->entered.get_future();
    lgpd::PackageDownloaderLib lib;
    setUpIndexLib(lib, storage, lgpd::DownloadSource::Any);
    lib.listRepositoriesJson();  // resolve the metadata before the race

    std::vector<std::string> seen;
    std::thread a([&] { lib.getCatalogJson(); });
    const bool started = entered.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
    std::thread b;
    if (started) {
        b = std::thread([&] {
            lib.getCatalogJson();
            seen = lib.registry().logosNames();
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    release.set_value();
    a.join();
    if (b.joinable()) b.join();
    ASSERT_TRUE(started);
    EXPECT_EQ(storage->gets, 1);
    EXPECT_EQ(seen, std::vector<std::string>({"storage_module"}));
}

// Only well-formed entries count, each by a release of its own, and an app's
// backend only by a ui_qml release of its own.
TEST(LogosNames, OnlyWellFormedEntriesByReleasesOfTheirOwn) {
    auto release = [](const char* name, const char* type, const char* hash) {
        json v = makeVersion("1.0.0", hash, json::array());
        v["manifest"]["name"] = name;
        if (type) v["manifest"]["type"] = type; else v["manifest"].erase("type");
        return v;
    };
    auto f = std::make_shared<MockFetcher>();
    f->repoJson = repoManifest("test", "Test");
    f->indexJson = json{{"schemaVersion", 2}, {"repositoryName", "test"},
        {"packages", json::array({
            5, "junk", json{{"name", 7}}, json{{"name", "no_versions"}},
            json{{"name", "odd_versions"}, {"versions", 3}},
            packageOf("untyped_module", json::array({release("untyped_module", nullptr, "h_t")})),
            packageOf("real_ui", json::array({release("real_ui", "ui_qml", "h_r")})),
            packageOf("filed_ui", json::array({release("other_ui", "ui_qml", "h_o"),
                                               release("filed_ui", "core", "h_f")})),
        })}}.dump();
    lgpd::PackageDownloaderLib lib;
    lib.setFetcher(f);
    lib.getCatalogJson();
    EXPECT_EQ(sortedNames(lib.registry().logosNames()),
              std::vector<std::string>({"filed_ui", "real_ui", "real_ui_backend",
                                        "untyped_module"}));
}

// Logos's catalog teaches its names when another catalog includes it, too.
TEST(LogosNames, LearnedFromLogossCatalogIncludedByAnother) {
    auto f = catalogFetcher("blockchain_module");
    f->byUrl[kBRepo] = repoDoc("b", kBIndex, kBIncludes);
    f->byUrl[kBIndex] = indexDoc("b", json::array());
    f->byUrl[kBIncludes] = includesDoc(json::array({json{{"repo", lgpd::kDefaultRepositoryUrl}}}));
    const fs::path cfg = namesConfig("included");
    std::ofstream(cfg) << json{{"defaultRemoved", true},
                               {"repositories", json::array({json{{"url", kBRepo}}})}}.dump();
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(f);
    lib.getCatalogJson();
    EXPECT_EQ(sortedNames(lib.registry().logosNames()), kCatalogNames);
    std::error_code ec; fs::remove(cfg, ec);
}

// Only non-empty strings load, each once whatever its case, and before a
// field of the wrong type stops the rest.
TEST(LogosNames, LoadedOnceEachAndOnlyStrings) {
    const fs::path cfg = namesConfig("load");
    std::ofstream(cfg) << json{{"logosNames", json::array({"wallet_ui", 5, "", "Wallet_UI",
                                                           nullptr, "tor_ui"})},
                               {"defaultDisabled", "yes"}}.dump();
    lgpd::PackageDownloaderLib lib(cfg.string());
    EXPECT_EQ(lib.registry().logosNames(), std::vector<std::string>({"wallet_ui", "tor_ui"}));
    std::error_code ec; fs::remove(cfg, ec);
}

// A read that adds names writes only them: not a setting this run only holds
// (`lgpd --no-includes`), nor over what another instance saved meanwhile.
TEST(LogosNames, SavingThemWritesNothingElse) {
    const fs::path cfg = namesConfig("only");
    std::ofstream(cfg) << json{{"followIncludes", true}, {"unknownKey", 1}}.dump();
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(catalogFetcher("blockchain_module"));
    lib.registry().setFollowIncludes(false);
    std::ofstream(cfg) << json{{"followIncludes", true}, {"unknownKey", 1},
                               {"repositories", json::array({json{{"url", kBRepo}}})}}.dump();
    lib.getCatalogJson();
    const json saved = savedConfig(cfg);
    EXPECT_TRUE(saved.at("followIncludes").get<bool>());
    EXPECT_EQ(saved.at("unknownKey"), 1);
    EXPECT_EQ(saved.at("repositories").size(), 1u);
    EXPECT_EQ(sortedNames(saved.at("logosNames").get<std::vector<std::string>>()), kCatalogNames);
    std::error_code ec; fs::remove(cfg, ec);
}

// A config file that can't be read, or holds JSON that isn't an object, isn't
// replaced by a read: the names wait in memory and are saved once it can be.
TEST(LogosNames, AnUnreadableConfigIsLeftAlone) {
    for (const char* body : {"{ not json", "[]"}) {
        SCOPED_TRACE(body);
        const fs::path cfg = namesConfig("junk");
        std::ofstream(cfg) << body;
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(catalogFetcher("blockchain_module"));
        lib.getCatalogJson();
        EXPECT_EQ(sortedNames(lib.registry().logosNames()), kCatalogNames);
        EXPECT_EQ(fileBody(cfg), body);
        std::ofstream(cfg) << json{{"repositories", json::array({json{{"url", kBRepo}}})}}.dump();
        EXPECT_TRUE(lib.registry().learnLogosNames({}).empty());
        const json saved = savedConfig(cfg);
        EXPECT_EQ(saved.at("repositories").size(), 1u);
        EXPECT_EQ(sortedNames(saved.at("logosNames").get<std::vector<std::string>>()), kCatalogNames);
        removeConfig(cfg);
    }
}

// A read that adds no names writes nothing.
TEST(LogosNames, NothingWrittenWhenNoneAreAdded) {
    const fs::path cfg = namesConfig("none_added");
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(catalogFetcher("blockchain_module"));
    ASSERT_TRUE(lib.registry().learnLogosNames(kCatalogNames).empty());
    const std::string marker = json{{"marker", 1}}.dump();
    std::ofstream(cfg) << marker;
    EXPECT_TRUE(lib.registry().learnLogosNames({"Blockchain_UI", ""}).empty());
    lib.getCatalogJson();
    EXPECT_EQ(fileBody(cfg), marker);
    removeConfig(cfg);
}

// An instance that saves its settings keeps the names another saved meanwhile.
TEST(LogosNames, KeptWhenAnotherInstanceSavesItsCopy) {
    const fs::path cfg = namesConfig("instances");
    lgpd::PackageDownloaderLib older(cfg.string());
    lgpd::PackageDownloaderLib newer(cfg.string());
    ASSERT_TRUE(newer.registry().learnLogosNames({"wallet_ui"}).empty());
    ASSERT_TRUE(older.registry().setDownloadSource(lgpd::DownloadSource::Http).empty());
    EXPECT_EQ(savedConfig(cfg).at("logosNames"), json::array({"wallet_ui"}));
    EXPECT_EQ(older.registry().logosNames(), std::vector<std::string>({"wallet_ui"}));
    std::error_code ec; fs::remove(cfg, ec);
}

// Instances that learn names in turn keep each other's: each save takes in
// what is on disk.
TEST(LogosNames, KeptWhenInstancesLearnInTurn) {
    const fs::path cfg = namesConfig("together");
    lgpd::PackageDownloaderLib one(cfg.string());
    lgpd::PackageDownloaderLib two(cfg.string());
    ASSERT_TRUE(one.registry().learnLogosNames({"wallet_ui"}).empty());
    ASSERT_TRUE(two.registry().learnLogosNames({"tor_ui"}).empty());
    EXPECT_EQ(sortedNames(savedConfig(cfg).at("logosNames").get<std::vector<std::string>>()),
              std::vector<std::string>({"tor_ui", "wallet_ui"}));
    EXPECT_EQ(sortedNames(two.registry().logosNames()),
              std::vector<std::string>({"tor_ui", "wallet_ui"}));
    removeConfig(cfg);
}

// The registry answers while Logos's catalog is read before it goes: its
// logos-repo.json, then its index. Until the read is done the catalog stays
// on, in the registry and the file: a call stopped there leaves it on, to be
// read another time.
TEST(LogosNames, RegistryAnswersWhileTheReadRuns) {
    for (const char* held : {lgpd::kDefaultRepositoryUrl, kIndexUrl}) {
        SCOPED_TRACE(held);
        auto f = std::make_shared<ScriptedFetcher>();
        std::promise<void> release;
        f->holdFor = held;
        f->hold = release.get_future().share();
        auto entered = f->entered.get_future();
        const fs::path cfg = namesConfig("unlocked");
        std::ofstream(cfg) << json{{"followIncludes", true}}.dump();
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(f);

        std::string err = "unset";
        std::thread remover([&] { err = lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl); });
        const bool started = entered.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
        bool answered = false;
        std::vector<lgpd::Repository> rows;
        bool savedOn = false;
        if (started) {
            auto listed = std::async(std::launch::async, [&] { return lib.registry().list(); });
            answered = listed.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
            savedOn = !savedConfig(cfg).value("defaultRemoved", false);
            release.set_value();
            rows = listed.get();
        } else {
            release.set_value();
        }
        remover.join();
        ASSERT_TRUE(started);
        ASSERT_TRUE(answered);
        EXPECT_EQ(rows.size(), 1u);
        EXPECT_TRUE(savedOn);
        EXPECT_TRUE(err.empty()) << err;
        EXPECT_TRUE(lib.registry().list().empty());
        EXPECT_EQ(sortedNames(lib.registry().logosNames()), kCatalogNames);
        removeConfig(cfg);
    }
}

// A change made while another reads Logos's names waits for it, so the later
// one stays: an add or an enable that has returned isn't undone by the older
// removal or disable landing after it.
TEST(LogosNames, AChangeMadeDuringTheReadLandsAfterIt) {
    for (const bool remove : {true, false}) {
        SCOPED_TRACE(remove ? "removed, then added" : "turned off, then on");
        auto f = std::make_shared<ScriptedFetcher>();
        std::promise<void> release;
        f->holdFor = kIndexUrl;
        f->hold = release.get_future().share();
        auto entered = f->entered.get_future();
        const fs::path cfg = namesConfig("order");
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(f);
        lgpd::RepositoryRegistry& registry = lib.registry();

        std::string first = "unset";
        std::thread older([&] {
            first = remove ? registry.removeRepository(lgpd::kDefaultRepositoryUrl)
                           : registry.setEnabled(lgpd::kDefaultRepositoryUrl, false);
        });
        const bool reading = entered.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
        auto later = std::async(std::launch::async, [&] {
            return remove ? registry.addRepository(lgpd::kDefaultRepositoryUrl)
                          : registry.setEnabled(lgpd::kDefaultRepositoryUrl, true);
        });
        const bool overtook =
            later.wait_for(std::chrono::milliseconds(300)) == std::future_status::ready;
        release.set_value();
        older.join();
        const std::string second = later.get();
        ASSERT_TRUE(reading);
        EXPECT_FALSE(overtook);
        EXPECT_TRUE(first.empty()) << first;
        EXPECT_TRUE(second.empty()) << second;
        const auto rows = registry.list();
        ASSERT_EQ(rows.size(), 1u);
        EXPECT_TRUE(rows.front().enabled);
        const json saved = savedConfig(cfg);
        EXPECT_FALSE(saved.value("defaultRemoved", false));
        EXPECT_FALSE(saved.value("defaultDisabled", false));
        EXPECT_EQ(sortedNames(registry.logosNames()), kCatalogNames);
        removeConfig(cfg);
    }
}

// A fetcher or reader that throws doesn't stop Logos's catalog going.
TEST(LogosNames, RemovedOrTurnedOffWhenTheReadThrows) {
    for (const char* url : {lgpd::kDefaultRepositoryUrl, kIndexUrl}) {
        for (const bool remove : {true, false}) {
            SCOPED_TRACE(std::string(url) + (remove ? ", removed" : ", turned off"));
            auto f = std::make_shared<ScriptedFetcher>();
            f->throwFor = url;
            const fs::path cfg = namesConfig("throws");
            lgpd::PackageDownloaderLib lib(cfg.string());
            lib.setFetcher(f);
            const std::string err = remove
                ? lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl)
                : lib.registry().setEnabled(lgpd::kDefaultRepositoryUrl, false);
            EXPECT_TRUE(err.empty()) << err;
            const auto rows = lib.registry().list();
            EXPECT_TRUE(remove ? rows.empty() : rows.size() == 1 && !rows.front().enabled);
            EXPECT_TRUE(lib.registry().logosNames().empty());
            removeConfig(cfg);
        }
    }
    const fs::path cfg = namesConfig("reader_throws");
    lgpd::RepositoryRegistry registry(cfg.string());
    registry.setFetcher(catalogFetcher("blockchain_module"));
    registry.setIndexReader([](const lgpd::Repository&) -> std::string {
        throw std::runtime_error("reader threw");
    });
    EXPECT_TRUE(registry.removeRepository(lgpd::kDefaultRepositoryUrl).empty());
    EXPECT_TRUE(registry.list().empty());
    EXPECT_TRUE(registry.logosNames().empty());
    removeConfig(cfg);
}

// A registry no library reads indexes for doesn't read Logos's before it goes.
TEST(LogosNames, NotReadWithoutAnIndexReader) {
    const fs::path cfg = namesConfig("noreader");
    auto mock = catalogFetcher("blockchain_module");
    lgpd::RepositoryRegistry registry(cfg.string());
    registry.setFetcher(mock);
    EXPECT_TRUE(registry.removeRepository(lgpd::kDefaultRepositoryUrl).empty());
    EXPECT_TRUE(registry.list().empty());
    EXPECT_EQ(getsOf(*mock, lgpd::kDefaultRepositoryUrl), 0u);
    EXPECT_EQ(getsOf(*mock, kIndexUrl), 0u);
    EXPECT_TRUE(registry.logosNames().empty());
    removeConfig(cfg);
}

// Logos's catalog saved by an older client as a user repository under
// another spelling of its URL is read before it goes too, from Logos's own
// URL, when it is the last way to Logos's catalog that is on.
TEST(LogosNames, ReadAsLogossCatalogGoesUnderAnotherSpelling) {
    const std::string spelled = std::string(lgpd::kDefaultRepositoryUrl) + "#catalog";
    for (const bool remove : {true, false}) {
        SCOPED_TRACE(remove ? "removed" : "turned off");
        const fs::path cfg = namesConfig("legacy");
        std::ofstream(cfg) << json{{"defaultRemoved", true},
                                   {"repositories", json::array({json{{"url", spelled}}})}}.dump();
        auto mock = catalogFetcher("blockchain_module");
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(mock);
        const std::string err = remove ? lib.registry().removeRepository(spelled)
                                       : lib.registry().setEnabled(spelled, false);
        EXPECT_TRUE(err.empty()) << err;
        const auto rows = lib.registry().list();
        EXPECT_TRUE(remove ? rows.empty() : rows.size() == 1 && !rows.front().enabled);
        EXPECT_EQ(sortedNames(lib.registry().logosNames()), kCatalogNames);
        EXPECT_EQ(getsOf(*mock, spelled), 0u);
        removeConfig(cfg);
    }
}

// Not while another way to Logos's catalog stays on, nor once it is off.
TEST(LogosNames, NotReadWhileAnotherWayToLogossCatalogStaysOn) {
    const std::string spelled = std::string(lgpd::kDefaultRepositoryUrl) + "#catalog";
    {
        const fs::path cfg = namesConfig("two_ways");
        std::ofstream(cfg) << json{{"repositories", json::array({json{{"url", spelled}}})}}.dump();
        auto mock = catalogFetcher("blockchain_module");
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(mock);
        EXPECT_TRUE(lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl).empty());
        EXPECT_EQ(getsOf(*mock, kIndexUrl), 0u);  // the row stays on
        EXPECT_TRUE(lib.registry().removeRepository(spelled).empty());
        EXPECT_EQ(getsOf(*mock, kIndexUrl), 1u);  // the last way to it
        EXPECT_EQ(sortedNames(lib.registry().logosNames()), kCatalogNames);
        removeConfig(cfg);
    }
    {
        const fs::path cfg = namesConfig("row_off");
        std::ofstream(cfg) << json{{"defaultRemoved", true},
                                   {"repositories", json::array({json{{"url", spelled},
                                                                      {"enabled", false}}})}}.dump();
        auto mock = catalogFetcher("blockchain_module");
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(mock);
        EXPECT_TRUE(lib.registry().removeRepository(spelled).empty());
        EXPECT_EQ(getsOf(*mock, kIndexUrl), 0u);
        EXPECT_TRUE(lib.registry().logosNames().empty());
        removeConfig(cfg);
    }
    {
        // The default removed: another catalog going, or one of two rows,
        // leaves a way on; the last one going reads.
        const std::string other = std::string(lgpd::kDefaultRepositoryUrl) + "#other";
        const std::string acme = "https://acme.local/logos-repo.json";
        const fs::path cfg = namesConfig("rows");
        std::ofstream(cfg) << json{{"defaultRemoved", true},
                                   {"repositories", json::array({json{{"url", spelled}},
                                                                 json{{"url", other}},
                                                                 json{{"url", acme}}})}}.dump();
        auto mock = catalogFetcher("blockchain_module");
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(mock);
        EXPECT_TRUE(lib.registry().removeRepository(acme).empty());
        EXPECT_TRUE(lib.registry().setEnabled(spelled, false).empty());
        EXPECT_EQ(getsOf(*mock, kIndexUrl), 0u);
        EXPECT_TRUE(lib.registry().removeRepository(other).empty());
        EXPECT_EQ(getsOf(*mock, kIndexUrl), 1u);
        EXPECT_EQ(sortedNames(lib.registry().logosNames()), kCatalogNames);
        std::map<std::string, bool> rows;
        for (const auto& r : lib.registry().list()) rows[r.url] = r.enabled;
        EXPECT_EQ(rows, (std::map<std::string, bool>{{spelled, false}}));
        removeConfig(cfg);
    }
}

// A row that can't be fetched isn't a way to Logos's catalog: removing the
// default with only such a row left reads the names.
TEST(LogosNames, ARowThatCantBeFetchedIsNoWayToLogossCatalog) {
    const std::string path = "/logos-co/logos-modules-release/refs/heads/main/logos-repo.json";
    for (const std::string& row : {"HTTPS://raw.githubusercontent.com" + path,
                                   "https://raw.githubusercontent.com" + path + " "}) {
        SCOPED_TRACE(row);
        ASSERT_TRUE(lgpd::sameRepositoryUrl(row, lgpd::kDefaultRepositoryUrl));
        const fs::path cfg = namesConfig("unfetchable");
        std::ofstream(cfg) << json{{"repositories", json::array({json{{"url", row}}})}}.dump();
        auto mock = catalogFetcher("blockchain_module");
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(mock);
        EXPECT_TRUE(lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl).empty());
        EXPECT_EQ(sortedNames(lib.registry().logosNames()), kCatalogNames);
        removeConfig(cfg);
    }
}

// A read that fails before Logos's catalog goes isn't tried again: it would
// only fail again, as slowly.
TEST(LogosNames, NotReadTwiceWhenTheReadFails) {
    const fs::path cfg = namesConfig("fails");
    auto mock = std::make_shared<MockFetcher>();
    mock->repoJson = catalogFetcher("blockchain_module")->repoJson;  // its index 404s
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(mock);
    EXPECT_TRUE(lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl).empty());
    EXPECT_TRUE(lib.registry().list().empty());
    EXPECT_EQ(getsOf(*mock, lgpd::kDefaultRepositoryUrl), 1u);
    EXPECT_EQ(getsOf(*mock, kIndexUrl), 1u);
    EXPECT_TRUE(lib.registry().logosNames().empty());
    removeConfig(cfg);
}

// Two calls that take away the last two ways to Logos's catalog at once: one
// of them is the last, and reads its names first.
TEST(LogosNames, ReadWhenTheLastTwoWaysGoAtOnce) {
    const std::string spelled = std::string(lgpd::kDefaultRepositoryUrl) + "#catalog";
    for (int round = 0; round < 200; ++round) {
        const fs::path cfg = namesConfig("race");
        std::ofstream(cfg) << json{{"repositories", json::array({json{{"url", spelled}}})}}.dump();
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(catalogFetcher("blockchain_module"));
        std::promise<void> go;
        const std::shared_future<void> start = go.get_future().share();
        std::thread a([&] {
            start.wait();
            lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl);
        });
        std::thread b([&] {
            start.wait();
            lib.registry().setEnabled(spelled, false);
        });
        go.set_value();
        a.join();
        b.join();
        const auto names = sortedNames(lib.registry().logosNames());
        removeConfig(cfg);
        ASSERT_EQ(names, kCatalogNames) << "round " << round;
    }
}

// Removing or turning off another catalog doesn't read Logos's.
TEST(LogosNames, NotReadWhenAnotherCatalogGoes) {
    const fs::path cfg = namesConfig("other");
    auto mock = catalogFetcher("blockchain_module");
    const std::string acme = "https://acme.local/logos-repo.json";
    mock->byUrl[acme] = repoManifest("acme", "Acme");
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(mock);
    ASSERT_TRUE(lib.registry().addRepository(acme).empty());
    EXPECT_TRUE(lib.registry().setEnabled(acme, false).empty());
    EXPECT_TRUE(lib.registry().removeRepository(acme).empty());
    EXPECT_EQ(getsOf(*mock, kIndexUrl), 0u);
    EXPECT_TRUE(lib.registry().logosNames().empty());
    std::error_code ec; fs::remove(cfg, ec);
}

// The read before Logos's catalog goes fetches its index and not its
// includes document: one that can't be parsed doesn't stop the names being
// learned.
TEST(LogosNames, ReadOnRemovalSkipsTheIncludesDocument) {
    auto mock = catalogFetcher("blockchain_module");
    auto repo = json::parse(mock->repoJson);
    repo["includesUrl"] = kRootIncludes;
    mock->repoJson = repo.dump();
    // A selector whose version isn't a string: parsing it throws.
    mock->byUrl[kRootIncludes] = includesDoc(json::array({json{{"repo", kBRepo},
        {"packages", json::array({json{{"name", "b_one"}, {"version", 5}}})}}}));
    const fs::path cfg = namesConfig("includes");
    lgpd::PackageDownloaderLib lib(cfg.string());
    lib.setFetcher(mock);
    EXPECT_TRUE(lib.registry().removeRepository(lgpd::kDefaultRepositoryUrl).empty());
    EXPECT_TRUE(lib.registry().list().empty());
    EXPECT_EQ(sortedNames(lib.registry().logosNames()), kCatalogNames);
    EXPECT_EQ(getsOf(*mock, kRootIncludes), 0u);
    std::error_code ec; fs::remove(cfg, ec);
}

// A row stored under exactly the URL a call names is the one it changes, and
// a user row under another spelling comes before Logos's catalog: older
// clients compared URLs exactly, so a config can hold Logos's URL spelled
// another way as a row of its own, or two spellings of one catalog.
TEST(Registry, ARowStoredUnderExactlyTheUrlComesFirst) {
    const std::string path = "/logos-co/logos-modules-release/refs/heads/main/logos-repo.json";
    ASSERT_EQ(std::string(lgpd::kDefaultRepositoryUrl), "https://raw.githubusercontent.com" + path);
    const std::string spelled = "https://RAW.githubusercontent.com" + path;
    const std::string third = "https://raw.githubusercontent.com:443" + path;
    const std::string acme = "https://acme.local/logos-repo.json";
    const std::string acmeCase = "https://ACME.local/logos-repo.json";
    auto mock = catalogFetcher("blockchain_module");
    {
        const fs::path cfg = namesConfig("exact");
        std::ofstream(cfg) << json{{"repositories", json::array({json{{"url", spelled}},
                                                                 json{{"url", acme}},
                                                                 json{{"url", acmeCase}}})}}.dump();
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(mock);
        EXPECT_NE(lib.registry().addRepository(spelled).find("already registered"),
                  std::string::npos);
        EXPECT_TRUE(lib.registry().setEnabled(acmeCase, false).empty());
        EXPECT_TRUE(lib.registry().setEnabled(third, false).empty());  // the row, not the default
        EXPECT_TRUE(lib.registry().removeRepository(spelled).empty());
        std::map<std::string, bool> rows;
        for (const auto& r : lib.registry().list()) rows[r.url] = r.enabled;
        EXPECT_EQ(rows, (std::map<std::string, bool>{{lgpd::kDefaultRepositoryUrl, true},
                                                     {acme, true}, {acmeCase, false}}));
        EXPECT_EQ(getsOf(*mock, kIndexUrl), 0u);  // the default stayed on
        removeConfig(cfg);
    }
    {
        const fs::path cfg = namesConfig("exact_removed");
        std::ofstream(cfg) << json{{"defaultRemoved", true},
                                   {"repositories", json::array({json{{"url", spelled}}})}}.dump();
        lgpd::PackageDownloaderLib lib(cfg.string());
        lib.setFetcher(mock);
        EXPECT_TRUE(lib.registry().setEnabled(spelled, false).empty());
        EXPECT_TRUE(lib.registry().removeRepository(third).empty());
        EXPECT_TRUE(lib.registry().list().empty());
        removeConfig(cfg);
    }
}

TEST(Registry, UrlSpellings) {
    using lgpd::sameRepositoryUrl;
    const std::string u = "https://host.example/a/logos-repo.json";
    EXPECT_TRUE(sameRepositoryUrl(u, " HTTPS://Host.Example:443/a/logos-repo.json "));
    EXPECT_TRUE(sameRepositoryUrl(u, "https://host.example:/a/logos-repo.json"));
    EXPECT_TRUE(sameRepositoryUrl(u, u + "#top"));
    EXPECT_TRUE(sameRepositoryUrl(u + "?q=1", "HTTPS://HOST.example/a/logos-repo.json?q=1"));
    EXPECT_TRUE(sameRepositoryUrl("https://[::1]:443/x", "https://[::1]/x"));
    EXPECT_TRUE(sameRepositoryUrl("https://user@HOST.example/x", "https://user@host.example/x"));
    EXPECT_FALSE(sameRepositoryUrl(u + "?q=/", u + "?q="));
    EXPECT_FALSE(sameRepositoryUrl(u, u + "?q=1"));
    EXPECT_FALSE(sameRepositoryUrl(u, "https://host.example/A/logos-repo.json"));
    EXPECT_FALSE(sameRepositoryUrl(u, "https://user@host.example/a/logos-repo.json"));
    EXPECT_FALSE(sameRepositoryUrl("https://User@host.example/x", "https://user@host.example/x"));
    EXPECT_FALSE(sameRepositoryUrl(u, "http://host.example/a/logos-repo.json"));
    EXPECT_FALSE(sameRepositoryUrl(u, "https://host.example:8443/a/logos-repo.json"));
    EXPECT_FALSE(sameRepositoryUrl(u, u + "/"));
    EXPECT_FALSE(sameRepositoryUrl(u + "?q=1", "https://host.example/a/logos-repo.json/?q=1"));
    // An '@' after the host is the path's or the query's, not a user part.
    EXPECT_TRUE(sameRepositoryUrl("https://HOST.example/a@B/x", "https://host.example/a@B/x"));
    EXPECT_FALSE(sameRepositoryUrl("https://host.example/a@B/x", "https://host.example/a@b/x"));
    EXPECT_TRUE(sameRepositoryUrl("https://HOST.example?u=a@B", "https://host.example?u=a@B"));
    // A '#' before the '?' makes the rest the fragment.
    EXPECT_TRUE(sameRepositoryUrl("https://host.example/x#f?q=1", "https://host.example/x"));
    // Without a scheme, only the spaces and the fragment go.
    EXPECT_TRUE(sameRepositoryUrl(" host.example/x#f ", "host.example/x"));
    EXPECT_FALSE(sameRepositoryUrl("HOST.example/x", "host.example/x"));
    // :443 is https's alone.
    EXPECT_FALSE(sameRepositoryUrl("http://host.example:443/x", "http://host.example/x"));
    EXPECT_FALSE(sameRepositoryUrl("", ""));
    EXPECT_FALSE(sameRepositoryUrl(" ", "  "));
}
