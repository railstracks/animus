#include "animus_kernel/tools/HttpClient.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <sstream>

#include <curl/curl.h>

namespace animus::kernel {

namespace {

// Curl write callback — appends data to a string.
size_t WriteCallback(void* contents, size_t size, size_t nmemb, void* userp) {
    std::string* str = static_cast<std::string*>(userp);
    size_t totalSize = size * nmemb;
    str->append(static_cast<char*>(contents), totalSize);
    return totalSize;
}

// Where the header callback files what it reads. `headers` is keyed by
// lower-cased name, so a header that repeats keeps only its last line
// there; every Set-Cookie line is also kept on its own, in wire order.
struct HeaderSink {
    std::map<std::string, std::string>* headers;
    std::vector<std::string>* setCookies;
};

// Header callback — collects response headers into a map.
size_t HeaderCallback(char* buffer, size_t size, size_t nitems, void* userdata) {
    auto* sink = static_cast<HeaderSink*>(userdata);
    size_t totalSize = size * nitems;
    std::string line(buffer, totalSize);

    // Remove trailing \r\n
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
        line.pop_back();
    }

    auto colonPos = line.find(": ");
    if (colonPos != std::string::npos) {
        std::string key = line.substr(0, colonPos);
        std::string value = line.substr(colonPos + 2);
        // Convert header key to lowercase for consistent lookup
        std::transform(key.begin(), key.end(), key.begin(), ::tolower);
        if (key == "set-cookie") sink->setCookies->push_back(value);
        (*sink->headers)[key] = value;
    }

    return totalSize;
}

std::string TrimWhitespace(const std::string& s) {
    const auto notSpace = [](unsigned char c) { return !std::isspace(c); };
    const auto begin = std::find_if(s.begin(), s.end(), notSpace);
    if (begin == s.end()) return std::string();
    const auto end = std::find_if(s.rbegin(), s.rend(), notSpace).base();
    return std::string(begin, end);
}

// Simple glob pattern matching for URL allowlist/denylist.
// Supports * as wildcard. Case-insensitive.
bool GlobMatch(const std::string& text, const std::string& pattern) {
    std::string s = text;
    std::string p = pattern;
    std::transform(s.begin(), s.end(), s.begin(), ::tolower);
    std::transform(p.begin(), p.end(), p.begin(), ::tolower);

    // DP approach for glob matching
    const auto n = s.size();
    const auto m = p.size();
    std::vector<std::vector<bool>> dp(n + 1, std::vector<bool>(m + 1, false));
    dp[0][0] = true;

    // Handle leading *s
    for (size_t j = 1; j <= m && p[j - 1] == '*'; ++j) {
        dp[0][j] = true;
    }

    for (size_t i = 1; i <= n; ++i) {
        for (size_t j = 1; j <= m; ++j) {
            if (p[j - 1] == '*') {
                dp[i][j] = dp[i][j - 1] || dp[i - 1][j];
            } else if (p[j - 1] == '?' || p[j - 1] == s[i - 1]) {
                dp[i][j] = dp[i - 1][j - 1];
            }
        }
    }

    return dp[n][m];
}

} // anonymous namespace

// ============================================================================
// Execute
// ============================================================================

HttpClient::Response HttpClient::Execute(const Request& request) {
    Response response;

    // SSRF check
    if (!IsUrlAllowed(request.url)) {
        response.error = "URL blocked by security policy: " + request.url;
        return response;
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        response.error = "Failed to initialize curl handle";
        return response;
    }

    auto startTime = std::chrono::steady_clock::now();

    // URL
    curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());

    // Method
    if (request.method == "POST") {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
    } else if (request.method == "PUT") {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
    } else if (request.method == "PATCH") {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PATCH");
    } else if (request.method == "DELETE") {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "DELETE");
    } else if (request.method == "HEAD") {
        curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    } else if (request.method == "GET") {
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    } else {
        // Any other verb (WebDAV PROPFIND/REPORT, MKCOL, …) goes out
        // verbatim — never silently downgraded to GET. Found by the #293
        // suite: a declared PROPFIND reached the transport but the wire
        // method was GET (NC answers GET on a DAV path with HTML, not a
        // multistatus — every WebDAV read would have broken silently).
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, request.method.c_str());
    }

    // Body (for POST/PUT/PATCH and body-carrying custom verbs e.g. REPORT)
    if (!request.body.empty()) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request.body.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(request.body.size()));
    }

    // Headers
    curl_slist* headerList = nullptr;
    for (const auto& [key, value] : request.headers) {
        std::string header = key + ": " + value;
        headerList = curl_slist_append(headerList, header.c_str());
    }
    if (headerList) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headerList);
    }

    // Timeouts
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 10000L); // 10s connect timeout
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(request.timeout_seconds) * 1000L);

    // Redirects
    if (request.follow_redirects) {
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, static_cast<long>(request.max_redirects));
    }

    // Response body
    std::string responseBody;
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &responseBody);

    // Response headers
    std::map<std::string, std::string> responseHeaders;
    std::vector<std::string> responseSetCookies;
    HeaderSink headerSink{&responseHeaders, &responseSetCookies};
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, HeaderCallback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &headerSink);

    // User-Agent
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Animus/1.0");

    // TLS verification — secure by default, configurable via kernel config
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, m_tlsVerify ? 1L : 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, m_tlsVerify ? 2L : 0L);

    // Perform
    CURLcode res = curl_easy_perform(curl);

    auto endTime = std::chrono::steady_clock::now();
    response.elapsed_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(endTime - startTime).count());

    if (res != CURLE_OK) {
        response.error = "HTTP request failed: " + std::string(curl_easy_strerror(res));
        curl_slist_free_all(headerList);
        curl_easy_cleanup(curl);
        return response;
    }

    // Status code
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    response.status_code = static_cast<int>(httpCode);

    // Content-Type
    char* contentType = nullptr;
    curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &contentType);
    if (contentType) {
        response.content_type = contentType;
    }

    // Body size limit
    if (responseBody.size() > m_maxBodySize) {
        responseBody.resize(m_maxBodySize);
        responseBody += "\n... (truncated at " + std::to_string(m_maxBodySize) + " bytes)";
    }

    response.body = std::move(responseBody);
    response.headers = std::move(responseHeaders);
    response.set_cookie_headers = std::move(responseSetCookies);

    curl_slist_free_all(headerList);
    curl_easy_cleanup(curl);

    return response;
}

// ============================================================================
// Cookie header
// ============================================================================

std::string BuildCookieHeader(
    const std::vector<std::string>& setCookieValues) {
    // One slot per name, in the order the name was first set; a later
    // line for a known name overwrites its value in place.
    std::vector<std::string> names;
    std::vector<std::string> pairs;
    for (const std::string& raw : setCookieValues) {
        std::string line = TrimWhitespace(raw);
        // Accept a whole header line as well as the bare value.
        static const std::string kPrefix = "set-cookie:";
        if (line.size() > kPrefix.size() &&
            std::equal(kPrefix.begin(), kPrefix.end(), line.begin(),
                       [](char a, char b) {
                           return static_cast<unsigned char>(a) ==
                                  std::tolower(static_cast<unsigned char>(b));
                       })) {
            line = TrimWhitespace(line.substr(kPrefix.size()));
        }
        // The pair ends at the first ';'; everything after it is an
        // attribute (Path, Secure, HttpOnly, SameSite, Expires, ...).
        const auto semi = line.find(';');
        const std::string pair =
            TrimWhitespace(semi == std::string::npos ? line : line.substr(0, semi));
        const auto eq = pair.find('=');
        if (eq == std::string::npos) continue; // no name=value pair
        const std::string name = TrimWhitespace(pair.substr(0, eq));
        if (name.empty()) continue;
        const std::string nameValue = name + "=" + TrimWhitespace(pair.substr(eq + 1));
        const auto slot = std::find(names.begin(), names.end(), name);
        if (slot == names.end()) {
            names.push_back(name);
            pairs.push_back(nameValue);
        } else {
            pairs[static_cast<size_t>(slot - names.begin())] = nameValue;
        }
    }
    std::string out;
    for (const std::string& nv : pairs) {
        if (!out.empty()) out += "; ";
        out += nv;
    }
    return out;
}

// ============================================================================
// SSRF protection
// ============================================================================

void HttpClient::SetAllowlist(const std::vector<std::string>& patterns) {
    m_allowlist = patterns;
}

void HttpClient::SetDenylist(const std::vector<std::string>& patterns) {
    m_denylist = patterns;
}

bool HttpClient::IsUrlAllowed(const std::string& url) const {
    // If allowlist is set, URL must match at least one pattern
    if (!m_allowlist.empty()) {
        bool allowed = false;
        for (const auto& pattern : m_allowlist) {
            if (MatchPattern(url, pattern)) {
                allowed = true;
                break;
            }
        }
        if (!allowed) return false;
    }

    // If denylist is set, URL must not match any pattern
    for (const auto& pattern : m_denylist) {
        if (MatchPattern(url, pattern)) {
            return false;
        }
    }

    // SSRF protection: check hostname against private/internal address ranges.
    // Extract hostname from URL and validate it's not a private address.
    if (!m_allowPrivateAddresses) {
        std::string hostname = ExtractHostname(url);
        if (IsPrivateHostname(hostname)) {
            // Private address — only allowed if explicitly in allowlist
            if (!m_allowlist.empty()) {
                for (const auto& pattern : m_allowlist) {
                    if (MatchPattern(url, pattern)) return true;
                }
            }
            return false;
        }
    }

    return true;
}

bool HttpClient::MatchPattern(const std::string& url, const std::string& pattern) const {
    return GlobMatch(url, pattern);
}

void HttpClient::SetMaxBodySize(std::size_t bytes) {
    m_maxBodySize = bytes;
}

std::size_t HttpClient::GetMaxBodySize() const {
    return m_maxBodySize;
}


// ============================================================================
// TLS and private address configuration
// ============================================================================

void HttpClient::SetTlsVerify(bool verify) {
    m_tlsVerify = verify;
}

bool HttpClient::GetTlsVerify() const {
    return m_tlsVerify;
}

void HttpClient::SetAllowPrivateAddresses(bool allow) {
    m_allowPrivateAddresses = allow;
}

bool HttpClient::GetAllowPrivateAddresses() const {
    return m_allowPrivateAddresses;
}

// ============================================================================
// URL hostname extraction and private address detection
// ============================================================================

std::string HttpClient::ExtractHostname(const std::string& url) const {
    // Extract hostname from URL: scheme://host:port/path
    // Find the start of the host (after ://)
    auto schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) {
        // No scheme — treat entire string as host (defensive)
        return url;
    }

    std::size_t hostStart = schemeEnd + 3;

    // Skip userinfo (user:pass@host) if present
    auto atPos = url.find('@', hostStart);
    if (atPos != std::string::npos && atPos < url.find('/', hostStart)) {
        hostStart = atPos + 1;
    }

    // Find end of host (first of : / ? # or end of string)
    std::size_t hostEnd = url.size();
    for (std::size_t i = hostStart; i < url.size(); ++i) {
        char c = url[i];
        if (c == ':' || c == '/' || c == '?' || c == '#') {
            hostEnd = i;
            break;
        }
    }

    return url.substr(hostStart, hostEnd - hostStart);
}

bool HttpClient::IsPrivateHostname(const std::string& hostname) const {
    if (hostname.empty()) return false;

    // Lowercase for comparison
    std::string lower = hostname;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);

    // Loopback
    if (lower == "localhost" || lower == "127.0.0.1" || lower == "::1" ||
        lower == "0.0.0.0" || lower == "[::1]") {
        return true;
    }

    // 127.x.x.x — entire loopback range
    if (lower.substr(0, 4) == "127.") {
        return true;
    }

    // 10.x.x.x — RFC 1918
    if (lower.substr(0, 3) == "10.") {
        return true;
    }

    // 172.16-31.x.x — RFC 1918
    if (lower.substr(0, 4) == "172.") {
        // Check second octet: 16-31
        auto parts = lower.substr(4);
        auto dotPos = parts.find('.');
        if (dotPos != std::string::npos) {
            try {
                int secondOctet = std::stoi(parts.substr(0, dotPos));
                if (secondOctet >= 16 && secondOctet <= 31) return true;
            } catch (...) {}
        }
    }

    // 192.168.x.x — RFC 1918
    if (lower.substr(0, 8) == "192.168.") {
        return true;
    }

    // 169.254.x.x — link-local / cloud metadata (AWS, GCP, Azure)
    if (lower.substr(0, 8) == "169.254.") {
        return true;
    }

    // 100.64-127.x.x — Carrier-grade NAT (RFC 6598)
    if (lower.substr(0, 4) == "100.") {
        auto parts = lower.substr(4);
        auto dotPos = parts.find('.');
        if (dotPos != std::string::npos) {
            try {
                int secondOctet = std::stoi(parts.substr(0, dotPos));
                if (secondOctet >= 64 && secondOctet <= 127) return true;
            } catch (...) {}
        }
    }

    // fc00::/7 — IPv6 unique local
    if (lower.substr(0, 3) == "fc" || lower.substr(0, 3) == "fd") {
        // More precise check: fc00-fcff or fd00-fdff
        if (lower.size() >= 4 && lower[3] == ':') {
            char hex1 = lower[2];
            if ((hex1 >= '0' && hex1 <= '9') || (hex1 >= 'a' && hex1 <= 'f')) {
                return true;
            }
        }
    }

    // fe80:: — IPv6 link-local
    if (lower.substr(0, 5) == "fe80:") {
        return true;
    }

    // ::1 — IPv6 loopback (already handled above but defensive)
    if (lower == "::1" || lower == "0:0:0:0:0:0:0:1") {
        return true;
    }

    return false;
}

} // namespace animus::kernel