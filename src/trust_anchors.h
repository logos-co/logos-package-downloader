// What HTTPS transfers trust, and how they report a failure. Internal: not
// installed; the library and its tests include it.
#pragma once

#include <curl/curl.h>

#include <string>
#include <string_view>

namespace lgpd::detail {

// Root certificates compiled in from LGPD_CA_BUNDLE (PEM), or "" when the
// build has none. Windows builds always have them.
std::string_view bundledRoots();

// Trust the PEM roots in `pem` for transfers on `c`. libcurl copies them.
// CURLE_OK when added or `pem` is empty, else why libcurl refused them.
CURLcode trustRoots(CURL* c, std::string_view pem);

// Why a transfer failed: libcurl's error and code plus the detail it left in
// `errbuf` (CURLOPT_ERRORBUFFER), else the non-2xx HTTP status.
std::string curlFailDetail(CURLcode res, long httpCode, const char* errbuf);

} // namespace lgpd::detail
