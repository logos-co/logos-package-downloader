#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace lgpd {

/// Default repository URL (points to logos-co's logos-repo.json). Treated as
/// an opaque string by the rest of the code: the only reason it is wired up
/// at compile time is so the client always has *something* to talk to, even
/// when no config file is provided.
extern const char* kDefaultRepositoryUrl;

/// Whether `a` and `b` are one repository's URL: the case of the scheme and
/// host, an explicit :443 on https, an empty port, a fragment and surrounding
/// spaces don't make another one; the user part, path (a trailing slash too)
/// and query do.
bool sameRepositoryUrl(const std::string& a, const std::string& b);

struct FetchResult {
    bool ok = false;
    std::string error;
};

/// The transports that a download or an index fetch may use. A client setting, persisted with the
/// repositories.
enum class DownloadSource {
    Any,    ///< Logos Storage first, then HTTP.
    Logos,  ///< Logos Storage only: never falls back to HTTP.
    Http,   ///< HTTP only: never asks the storage node.
};

/// "any", "logos" or "http".
std::string downloadSourceName(DownloadSource source);

/// The source a name from downloadSourceName() stands for; nullopt otherwise.
std::optional<DownloadSource> parseDownloadSource(const std::string& name);

/// Byte-progress sink for one transfer. `total` is 0 for "size unknown" —
/// never divide by it.
using ProgressFn = std::function<void(std::uint64_t received, std::uint64_t total)>;

/// Return true after cancellation is requested. The callback must be safe to
/// call from the transfer thread and keep returning true for the lifetime of
/// the download; the HTTPS fetcher checks it even without a progress listener.
using CancelFn = std::function<bool()>;

/// The transport a download is about to try: "logos" (Logos Storage) or
/// "http" (HTTP(S)), the names the download source and the catalog's
/// `sources` already use. Called before each attempt, so a fallback from Logos Storage to
/// HTTP calls it twice. A progress sample of 0 bytes follows each call, so a
/// listener knows the transport before any byte arrives.
using TransportFn = std::function<void(const std::string& transport)>;

/// Minimal HTTP(S) fetcher abstraction. The concrete implementation in the
/// .cpp uses libcurl. Tests can inject their own implementation.
///
/// Thread-safety: the registry refresh and the catalog build call `get()`
/// for several repositories at once (up to 8), from different threads, on
/// ONE shared instance. Implementations must tolerate concurrent `get()`
/// calls.
class Fetcher {
public:
    virtual ~Fetcher() = default;

    /// Whether this fetcher can fetch `url`, with get or getToFile.
    virtual bool canHandle(const std::string& url) const = 0;

    /// The Logos Storage network this fetcher serves; empty when it serves none.
    virtual std::string network() const { return {}; }

    /// Fetches `url` into `out`. Over HTTP, succeeds on 2xx with the response body.
    /// May be called concurrently from several threads.
    virtual FetchResult get(const std::string& url, std::string& out) = 0;

    /// HTTP GET to a file. Succeeds on 2xx after writing all bytes.
    virtual FetchResult getToFile(const std::string& url, const std::string& path) = 0;

    /// Same, reporting byte progress as the body streams in. Defaulted to
    /// the progress-free overload so existing implementations still compile
    /// and simply report nothing.
    virtual FetchResult getToFile(const std::string& url,
                                  const std::string& path,
                                  const ProgressFn& onProgress) {
        (void)onProgress;
        return getToFile(url, path);
    }

    /// Cancel-aware transfer. Existing fetchers retain their old overload;
    /// transports with in-flight cancellation override this one.
    virtual FetchResult getToFile(const std::string& url,
                                  const std::string& path,
                                  const ProgressFn& onProgress,
                                  const CancelFn& isCancelled) {
        const auto cancelled = [&]() noexcept {
            try { return isCancelled && isCancelled(); }
            catch (...) { return true; }
        };
        if (cancelled()) return {false, "download cancelled"};
        FetchResult result = getToFile(url, path, onProgress);
        if (cancelled()) return {false, "download cancelled"};
        return result;
    }
};

/// Construct the default libcurl-backed fetcher. Also useful when a caller
/// needs to restore HTTPS after temporarily injecting another Fetcher.
std::shared_ptr<Fetcher> makeHttpsFetcher();

/// One package a catalog pulls in from another catalog, and how much of it.
///
/// `versionRange` and `rootHash` are independent narrowings; empty means "every
/// version" / "any build". A bare version (`"2.1.0"`) is an exact pin, because
/// that is what the npm range dialect already means by it — so the same
/// `semverRangeMatches` the dependency resolver uses covers both cases.
struct PackageSelector {
    std::string name;
    std::string versionRange;
    std::string rootHash;
};

/// One entry of the includes document's `includes[]`: another catalog this one
/// draws packages from. `allPackages` is true when the entry carries no
/// `packages` filter, i.e. "take the whole catalog".
struct IncludeSpec {
    std::string repoUrl;
    bool allPackages = true;
    std::vector<PackageSelector> packages;
};

/// One repository entry in the in-memory registry. The persisted form is
/// just `{ url, enabled }`; everything else is fetched at runtime from
/// `logos-repo.json`.
struct Repository {
    std::string url;          ///< URL of `logos-repo.json`
    bool enabled = true;
    bool isDefault = false;   ///< Synthesised at runtime, never persisted.

    // Resolved at runtime from logos-repo.json. Empty when fetch failed.
    std::string name;         ///< canonical id
    std::string displayName;
    std::string description;
    std::string homepage;
    std::string indexUrl;
    /// `indexUrls` from logos-repo.json: the URLs of the index, each one
    /// `logos:<network>:<key>` or an HTTP URL. When it has no HTTP URL, the
    /// client uses `indexUrl` as the HTTP URL.
    std::vector<std::string> indexUrls;
    /// `trustedSigners[].did` as ADVERTISED by the repository's own
    /// logos-repo.json. ADVISORY ONLY — parsed, stored, and echoed back in
    /// listRepositoriesJson(); consulted by nothing, deliberately.
    ///
    /// This is a repository's self-assertion about itself, and a downloaded
    /// claim establishes no trust anchor. Wiring it into an install decision
    /// would let a repository authorise its own packages, which is exactly the
    /// failure the name invites. The only anchor set is the LOCAL keyring
    /// (`lgx keyring`, and logos-package-manager's addTrustedKey /
    /// removeTrustedKey / listTrustedKeys), which nothing enters except by an
    /// explicit user act.
    ///
    /// Legitimate future use: an "this repository publishes as X — add to your
    /// keyring?" affordance in the UI, behind a user action that calls
    /// addTrustedKey. Never an auto-promotion, and never read by the installer.
    /// (The official catalog ships `"trustedSigners": []` today, so it vouches
    /// for nobody in any case.)
    std::vector<std::string> trustedSignerDids;
    std::string resolveError; ///< non-empty when the fetch / parse failed

    /// `includesUrl` from this repository's logos-repo.json: where its list of
    /// drawn-from catalogs is published. Empty when it declares none.
    ///
    /// A separate document for the same reason `indexUrl` is one: the identity
    /// card is hand-edited and changes almost never, while what a catalog
    /// composes from changes on its own cadence and may be generated.
    std::string includesUrl;

    /// The includes document's `includes[]`, as fetched from `includesUrl`.
    /// Empty for a catalog that draws in nothing, and also when the document
    /// could not be read — see `includeWarnings`.
    std::vector<IncludeSpec> includes;

    /// Non-fatal complaints about this repository's includes — an unreadable
    /// includes document, a malformed entry, a non-https URL, a cycle, a hit
    /// cap. Kept separate
    /// from `resolveError`, which means "drop this repository": one bad
    /// include must not blackout a catalog that is otherwise fine. Reported
    /// by listRepositoriesJson() and refreshCatalogs().
    std::vector<std::string> includeWarnings;

    // ─── Derived entries only ────────────────────────────────────────────────
    //
    // Set on an entry the registry reached by following an include. A
    // CONFIGURED repository leaves every field below at its default. Derived
    // entries are rebuilt from scratch on each refresh() and are never
    // persisted — the user's config must not grow a repository they did not
    // add. They are returned by listAll(), not by list().
    bool isDerived = false;
    std::string viaUrl;   ///< the repository whose includes[] named this one
    std::string rootUrl;  ///< the CONFIGURED repository this was reached from
    int depth = 0;        ///< 1 for a direct include, 2 for an include of one

    /// The filter from the IncludeSpec that named this node. `allPackages`
    /// true means take everything the included catalog publishes.
    bool allPackages = true;
    std::vector<PackageSelector> selectors;
};

/// Registry of repositories. Persists `{ url, enabled }`, the default's
/// `defaultDisabled` and `defaultRemoved` flags, the settings, and
/// logosNames(). When enabled, the default repo is listed first;
/// when disabled it is omitted from `list()` entirely. Only user repos are
/// written into `repositories[]`.
class RepositoryRegistry {
public:
    /// Construct an in-memory registry with no config-file backing. Mutating
    /// methods (add/remove/setEnabled) will return an error. The default
    /// repo is present (enabled).
    RepositoryRegistry();

    /// Construct backed by a JSON config file. The file is loaded if it
    /// exists. Missing parent dirs are created lazily on save.
    explicit RepositoryRegistry(std::string configPath);

    ~RepositoryRegistry();

    /// Set the fetcher used to populate resolved metadata. Defaults to a
    /// libcurl-backed `HttpsFetcher`.
    void setFetcher(std::shared_ptr<Fetcher> fetcher);

    /// Reads a repository's index: its body, or empty when it can't be read.
    using IndexReader = std::function<std::string(const Repository&)>;

    /// How removeRepository() and setEnabled() read Logos's index before its
    /// catalog goes. PackageDownloaderLib sets one that reads it as it reads
    /// every index, over the transports downloadSource() allows. Without one,
    /// nothing is read. It mustn't add, remove or enable repositories: those
    /// calls wait for the read.
    void setIndexReader(IndexReader read);

    /// Returns the in-memory list, default-first (when not disabled) then
    /// user repos in declared order. Each entry has its `enabled` flag and
    /// its resolved metadata (if `refresh()` has been called and the fetch
    /// succeeded).
    std::vector<Repository> list() const;

    /// `list()` plus every repository reached by following `includes[]`, each
    /// root immediately followed by its derived entries in resolution order.
    /// Derived entries carry `isDerived`, `rootUrl`, `viaUrl`, `depth` and the
    /// package filter that applies to them.
    ///
    /// This is what a catalog read should enumerate; `list()` remains the
    /// user's configured set, which is what Settings renders and what the
    /// config file holds.
    std::vector<Repository> listAll() const;

    /// Whether refresh() follows `includesUrl`. Default true. Turning it off
    /// confines the client to the catalogs the user configured themselves —
    /// an include is a real delegation, since the included catalog's operator
    /// chooses what appears under the including one.
    void setFollowIncludes(bool follow);
    bool followIncludes() const;

    /// The transports that downloads and index fetches may use. Default Any.
    DownloadSource downloadSource() const;

    /// Sets the download source and persists it when the registry has a
    /// config file. Returns an empty string on success or the save error.
    std::string setDownloadSource(DownloadSource source);

    /// Add a user repo by URL, or re-enable the default repo when `url` is
    /// `kDefaultRepositoryUrl` (sameRepositoryUrl(), as the add, remove and
    /// enable calls match every URL: a repo stored under exactly `url` first,
    /// then a user repo under another spelling, then the default). The URL
    /// must point to a `logos-repo.json`
    /// (or wherever the client can fetch one). On success persists the
    /// updated config to disk. Returns an empty string on success, or an
    /// error message.
    std::string addRepository(const std::string& url);

    /// Remove a user repo by URL, or permanently disable the default repo
    /// (sets `defaultRemoved`; `list()` omits it). Persists on success.
    /// When that turns Logos's catalog off (the default, or the last enabled
    /// user repo under a spelling of its URL that can be fetched) and no
    /// logosNames() are known yet, reads them from Logos's URL first
    /// (setIndexReader()); a read that fails doesn't stop it. Stopped during
    /// the read, it leaves the catalog on. Add, remove and enable calls made
    /// meanwhile wait for it, and land after it.
    std::string removeRepository(const std::string& url);

    /// Enable or disable a repo. Allowed for any entry. Toggling the
    /// default sets the `defaultDisabled` flag in the config file (same
    /// omit-from-list semantics as `removeRepository` on the default).
    /// Turning Logos's catalog off reads its names, as removing it does.
    std::string setEnabled(const std::string& url, bool enabled);

    /// The names only Logos publishes under: every package its own index lists
    /// with a release of its own (wherever that catalog is configured or
    /// included), and the backend (`<name>_backend`) of each app there. Saved
    /// with the config, and they only grow: a module may still let a caller in
    /// by one after Logos's catalog is gone. Empty until some are learned.
    std::vector<std::string> logosNames() const;

    /// Adds `names` to logosNames(), each once (case-insensitively), and saves
    /// them when that changed anything or an earlier save failed: only
    /// `logosNames` is written, into the config file as it is on disk, and a
    /// file there that can't be read is left alone. Returns the save error, if
    /// any.
    std::string learnLogosNames(const std::vector<std::string>& names);

    /// Re-fetch `logos-repo.json` for every configured repo (all but a
    /// removed default), then walk their includes. Repositories are fetched
    /// concurrently (a bounded number at a time) with the registry unlocked,
    /// so the call costs about the slowest fetch per batch rather than the
    /// sum, and the registry's own readers (`list()`, `findByUrlOrName()`)
    /// stay responsive meanwhile. `PackageDownloaderLib` still holds its own
    /// lock across the first refresh it triggers (see ensureMetadata), so
    /// other library calls wait for that one, as does reading Logos's names
    /// before its catalog goes. After calling, `list()` returns entries with
    /// resolved metadata fields populated. Returns an empty string on overall
    /// success or a summary of fetch errors (the registry is best-effort:
    /// failures are recorded per-entry in `resolveError` but do not abort).
    std::string refresh();

    /// Look up a repo by URL or by canonical name. Returns nullopt if no
    /// match.
    std::optional<Repository> findByUrlOrName(const std::string& urlOrName) const;

    /// Whether the registry was constructed with a config-file path.
    bool isPersistent() const;

    /// Path to the backing config file, or empty when in-memory only.
    std::string configPath() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// High-level operations on top of `RepositoryRegistry`.
///
/// The public API speaks JSON strings rather than typed structs so it is
/// trivially callable from a C wrapper, the package-downloader Logos
/// module, and tests. The JSON shapes mirror the schemas documented in
/// the plan (`index.json#packages[]` + a few synthesised fields).
class PackageDownloaderLib {
public:
    PackageDownloaderLib();
    explicit PackageDownloaderLib(std::string configPath);
    ~PackageDownloaderLib();

    PackageDownloaderLib(const PackageDownloaderLib&) = delete;
    PackageDownloaderLib& operator=(const PackageDownloaderLib&) = delete;

    void setFetcher(std::shared_ptr<Fetcher> fetcher);

    void setStorageFetcher(std::shared_ptr<Fetcher> fetcher);

    /// Returns the registry (mutable).
    RepositoryRegistry& registry();
    const RepositoryRegistry& registry() const;

    /// JSON array of the CONFIGURED repositories. Each element:
    /// `{ url, sourceOwner, sourceRepo, sourceHost, enabled, isDefault,
    ///    name, displayName, description, homepage, indexUrl,
    ///    trustedSignerDids[], resolveError, includesUrl, includes[],
    ///    includeWarnings[], indexSource, indexStorageError }`.
    ///
    /// `indexSource` says where the repository's index came from: "logos"
    /// (Logos Storage), "http", or "" when it was not fetched yet or the
    /// fetch failed. `indexStorageError` is the Logos Storage error when the
    /// index came from http after Logos Storage failed, otherwise "".
    ///
    /// `includes[]` lists the catalogs this one draws from AS RESOLVED, each
    /// `{ url, viaUrl, depth, name, displayName, indexUrl, allPackages,
    ///    packages[], resolveError }`. A declared include that could not be
    /// fetched appears here carrying its own `resolveError` — the merged
    /// catalog just has fewer packages in it, so this is the only place that
    /// failure is visible.
    std::string listRepositoriesJson();

    /// JSON array of all packages across all enabled repos, each repository's
    /// own packages merged with those of the catalogs it includes. Each
    /// element:
    /// `{ repositoryUrl, repositoryName, repositoryDisplayName,
    ///    originRepositoryUrl, originRepositoryName,
    ///    originRepositoryDisplayName, name, displayName, description, type,
    ///    category, author, manifestVersion, provides[], icon?,
    ///    versions: [...] }`.
    ///
    /// `repository*` names the repository the USER configured; `origin*` names
    /// the catalog that actually publishes the package, which differs only
    /// when the package arrived through an include.
    ///
    /// `versions[]` is sorted newest-first by SemVer precedence (`releasedAt`
    /// breaks ties between entries sharing a version) and contains
    /// `releasedAt, publisherRef, url, size, sha256, rootHash, manifest,
    /// signature?` exactly as in `index.json`, plus the synthesised
    /// `originRepository{Url,Name,DisplayName}` and `iconUrl?`.
    ///
    /// Each version also carries `sources` (the transports it is published
    /// on: "logos", "http"), `allowedSources` (those the download source lets
    /// a download use), `usableSources` (those allowed; "logos" only on the
    /// storage node's network) and `sourceAvailable`. When that is false, the
    /// version also has `requiredSource` ("logos" or "http") and a readable
    /// `sourceUnavailableReason`; downloads and the resolver skip it.
    std::string getCatalogJson();

    /// JSON array of all packages for one repo (URL or canonical name).
    /// Same shape as `getCatalogJson()` filtered to one source.
    std::string getCatalogForRepoJson(const std::string& urlOrName);

    /// Force re-fetch of every enabled repo's `logos-repo.json` and
    /// `index.json` (all repositories at once). Returns an empty string on
    /// success or a summary of errors, one line per failed repo.
    std::string refreshCatalogs();

    /// A counter for callers that keep a copy of the catalog: when it
    /// increases, they read the catalog again.
    /// It increases after a refreshCatalogs() that fetched something
    /// different, and after an index loads that failed to load before.
    /// It does not increase when the caller edits the registry
    /// (repositories, download source) or when the storage node changes
    /// network. The caller knows about these changes, so it reads the
    /// catalog again itself.
    uint64_t catalogRevision() const;

    /// Download a package. If `rootHash` is empty and multiple entries
    /// share the same `version`, pick the newest by `releasedAt`. If
    /// `version` is empty, pick the newest version. `repoUrlOrName` may be
    /// empty to mean "any enabled repo, in registry order".
    /// Returns the local path to the downloaded `.lgx`, or empty on error
    /// with the reason in `errorMessage`.
    ///
    /// An empty `outputDir` stages into a private per-user directory under
    /// the system temp dir, NOT the shared temp root: the published filename
    /// is derived from the package and version, so two accounts on one host
    /// would otherwise collide on a path neither can take from the other.
    ///
    /// `onProgress` runs on the calling thread, already rate-limited. `total`
    /// is the transport's Content-Length, else the catalog's advertised size,
    /// else 0. It covers the TRANSFER ONLY — index-binding verification runs
    /// after the last callback, so 100% is not "done".
    ///
    /// Tries Logos Storage first, then https, then the `url` entry. The
    /// download source narrows that: Logos never falls back to HTTP, Http
    /// never asks the storage node, and a release it cannot serve is not
    /// picked.
    ///
    /// `source` reports the source URL used to fetch the package.
    std::string downloadPackage(const std::string& repoUrlOrName,
                                const std::string& packageName,
                                std::string& errorMessage,
                                const std::string& version = "",
                                const std::string& rootHash = "",
                                const std::string& outputDir = "",
                                const ProgressFn& onProgress = {},
                                std::string* source = nullptr);

    /// Cancel-aware overload. `isCancelled` may be checked from the transfer
    /// thread; it must stay true once cancellation is requested. Cancellation
    /// removes the pending file, prevents an HTTPS fallback, and reports
    /// "download cancelled". The old overload stays available to compiled
    /// callers.
    std::string downloadPackage(const std::string& repoUrlOrName,
                                const std::string& packageName,
                                std::string& errorMessage,
                                const std::string& version,
                                const std::string& rootHash,
                                const std::string& outputDir,
                                const ProgressFn& onProgress,
                                std::string* source,
                                const CancelFn& isCancelled,
                                const TransportFn& onTransport = {});

    /// Cross-repo dependency resolution.
    ///
    /// Given a starting package's dependency list (one element per
    /// dependency, in the Dependency JSON form described by the manifest
    /// schema), returns a JSON array of resolved versions:
    ///   `[{ repositoryUrl, name, version, rootHash, url, size, topLevel }, ...]`
    /// in install order (deps before dependents, no duplicates).
    /// `size` is the advertised `.lgx` size in bytes (0 if the index omits
    /// it), so a caller can total a whole plan before any bytes move.
    /// `topLevel: true` marks entries that came from the input array (the
    /// packages the caller explicitly requested); other entries are
    /// transitive deps the resolver pulled in.
    /// A top-level entry carries `dependencyGraph`, mapping resolved package
    /// names to their chosen manifest's mandatory dependency entries, including
    /// satisfied installed nodes. Preview callers can use it to distinguish
    /// selected optional roots from the mandatory dependencies they introduce.
    /// A top-level entry may also carry `optionalDependencies`, an array of
    /// offers `{name, version, repositoryUrl, rootHash, requiredBy, request, versions}`.
    /// `versions` contains catalog entries from the selected repository that
    /// satisfy the optional dependency's constraints and have available
    /// required closures, ordered by the resolver's version ranking. A version
    /// picker must update both `request.version` and `request.rootHash` from
    /// its chosen entry, preserving the request's repository and signer pins.
    /// These are not executable plan entries. Add an offer's `request` to the
    /// input to select it and resolve its required closure. Unavailable offers
    /// carry `error` and never fail the required plan; packages already required
    /// by the plan are not offered. Installed optionals are offered with
    /// `installedVersion`/`installedRootHash`, defaulting to the installed release.
    /// An installed optional that satisfies its constraints but has no catalog
    /// release to offer (an embedded module) is offered with `installedOnly: true`,
    /// its installed version and empty `versions`; its request must not be sent.
    /// A request marked `"optional": true` stays listed as an offer, and is
    /// skipped if it no longer resolves.
    /// Each input's required closure is emitted in input order.
    ///
    /// `installedPackagesJson` is an optional `[{ name, version, rootHash }, ...]`
    /// describing what's currently on disk. When supplied, the resolver
    /// uses it to short-circuit TRANSITIVE deps that are already
    /// satisfied: if an installed copy's version meets the dep's
    /// range, that dep is omitted from the output entirely (no install
    /// or change needed). Top-level entries (from the input array) are
    /// always resolved against the catalog — the caller picked them
    /// explicitly. Empty/missing installedPackagesJson disables the
    /// short-circuit and reproduces the pre-installed-aware behaviour
    /// (every transitive dep resolves to a catalog pick).
    ///
    /// When a constraint cannot be satisfied, an entry of the form
    /// `{ error: "...", name: "..." }` is included at the unsatisfied
    /// position and resolution stops; callers should check for `error`.
    std::string resolveDependenciesJson(const std::string& dependenciesJson,
                                        const std::string& installedPackagesJson = "");

    /// True if the given semver range matches the given concrete version.
    /// Exposed for tests and for callers that want to filter without going
    /// through the full resolver.
    static bool semverMatches(const std::string& range, const std::string& version);

    /// Does a candidate whose catalog signature carries `candidateSignerDid`
    /// satisfy a dependency's `signer` pin?
    ///
    /// SELECTION, not authorization. A signer pin disambiguates among
    /// same-named candidates; satisfying it says nothing about whether the
    /// package may be installed, which is decided later and elsewhere by the
    /// trust-anchor policy in logos-package-manager. Keep the two apart.
    ///
    /// An empty pin never matches anything, and a candidate with no signature
    /// DID is never matched by anything. The predicate used to be a bare
    /// inequality, which made `"signer": ""` select exactly the UNSIGNED
    /// releases of a package rather than mean "unpinned".
    ///
    /// Exposed so the invariant can be tested without standing up a catalog.
    static bool signerPinMatches(const std::string& pin,
                                 const std::string& candidateSignerDid);

    /// Does a DOWNLOADED FILE satisfy the signer the catalog advertised for
    /// it? A different question from signerPinMatches, on a different input:
    /// that one compares two pieces of CATALOG metadata while choosing what to
    /// fetch; this one compares the catalog against the bytes that arrived.
    ///
    /// All three facts must line up: the file is signed, its signature
    /// VERIFIES, and the DID it verifies under is the advertised one.
    ///
    /// `fileSignatureValid` is the half that was missing. logos-package
    /// populates `signer_did` out of manifest.sig BEFORE running the Ed25519
    /// check, so a DID alone is a CLAIM — and the advertised DID is public
    /// catalog data. Without the validity term, substituting a package that
    /// merely NAMES the advertised DID in a hand-written manifest.sig passed
    /// the binding, no key required.
    ///
    /// Still not authorization: no keyring is consulted here, and none should
    /// be. This asks only whether the bytes we received are the ones the
    /// advertised publisher actually signed.
    ///
    /// Exposed, like signerPinMatches, so the invariant can be tested next to
    /// the comparison it constrains rather than only through a live download.
    static bool downloadedSignerBinds(bool fileSigned,
                                      bool fileSignatureValid,
                                      const std::string& fileSignerDid,
                                      const std::string& advertisedDid);

    /// The resolver's ranking rule: does the candidate outrank the incumbent?
    ///
    /// SemVer precedence decides; `releasedAt` only breaks ties between equal
    /// versions. The resolver used to rank on `releasedAt` alone, so a 1.2.x
    /// hotfix backported after 2.0.0 shipped — newer timestamp, older version —
    /// would be chosen over 2.0.0.
    ///
    /// Exposed so the rule can be tested without standing up a live catalog.
    static bool outranks(const std::string& candidateVersion, const std::string& candidateDate,
                         const std::string& incumbentVersion, const std::string& incumbentDate);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace lgpd

// ─────────────────────────────────────────────────────────────────────────────
// Backwards-compat C++ alias.
// ─────────────────────────────────────────────────────────────────────────────
// The historical public class name was `::PackageDownloaderLib`. The Logos
// module wrapper and existing CLI code use that. We re-export it here so the
// rewrite can land without breaking compile of every consumer in the same
// commit. New code should use `lgpd::PackageDownloaderLib`.
using ::lgpd::PackageDownloaderLib;
