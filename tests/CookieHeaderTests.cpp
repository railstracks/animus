// CookieHeaderTests — #360 offline gates for BuildCookieHeader, the pure
// cookie-jar builder the calls adapter uses on the public (hello-v2) lane.
// Talk's room join answers with several Set-Cookie lines, and Talk's call
// join only resolves the participant when they are resent as one Cookie
// header. So the builder must keep every name=value pair, drop every
// attribute, keep wire order, and never repeat a name.
//
// No network: the input is the string list HttpClient::Response::
// set_cookie_headers carries. The transport side (curl handing over every
// Set-Cookie line, the adapter sending the header) is exercised by
// CallAdapterJoinTests against a loopback Talk fake.

#include "animus_kernel/tools/HttpClient.h"

#include <initializer_list>
#include <iostream>
#include <string>
#include <vector>

using animus::kernel::BuildCookieHeader;

namespace {
int failures = 0;

void check(bool ok, const std::string& what) {
    std::cout << (ok ? "[ok] " : "[FAIL] ") << what << "\n";
    if (!ok) ++failures;
}

std::vector<std::string> Lines(std::initializer_list<std::string> items) {
    return std::vector<std::string>(items);
}
} // namespace

int main() {
    // --- several cookies: every pair kept, wire order preserved
    {
        const std::string h = BuildCookieHeader(Lines({"a=1", "b=2", "c=3"}));
        check(h == "a=1; b=2; c=3",
              "several cookies -> one header, pairs joined by \"; \": " + h);
        const std::string r = BuildCookieHeader(Lines({"c=3", "a=1", "b=2"}));
        check(r == "c=3; a=1; b=2",
              "order is the wire order, not sorted or reversed: " + r);
    }

    // --- attributes stripped: the pair ends at the first ';'
    {
        check(BuildCookieHeader(Lines({"sid=abc; Path=/; Secure; HttpOnly"})) ==
                  "sid=abc",
              "Path/Secure/HttpOnly dropped");
        check(BuildCookieHeader(Lines({"sid=abc; path=/; secure; httponly"})) ==
                  "sid=abc",
              "attributes dropped whatever their case");
        check(BuildCookieHeader(Lines({"x=true; SameSite=Lax; Partitioned"})) ==
                  "x=true",
              "SameSite/Partitioned dropped");
        // Expires carries a comma and a colon: everything after the first
        // ';' is an attribute, whatever it contains.
        check(BuildCookieHeader(Lines({"x=true; path=/; expires=Thu, 31 Oct "
                                       "2030 07:28:00 GMT; Max-Age=3600; "
                                       "Domain=example.com"})) == "x=true",
              "Expires (comma + colon)/Max-Age/Domain dropped");
        check(BuildCookieHeader(Lines({"tok=abc==; Path=/"})) == "tok=abc==",
              "a value keeps its own '=' characters");
    }

    // --- empty input -> no header (callers then send no Cookie header)
    {
        check(BuildCookieHeader({}).empty(), "no lines -> empty string");
        check(BuildCookieHeader(Lines({})).empty(), "empty list -> empty string");
        check(BuildCookieHeader(Lines({"", "   ", ";", " ;; ;"})).empty(),
              "blank lines and lines that are only separators -> empty string");
    }

    // --- no duplicate names: a later set replaces the earlier value
    {
        // Redirect-chain shape: the same four names set twice.
        const std::string h =
            BuildCookieHeader(Lines({"a=1; Path=/", "b=2", "a=3; Path=/", "b=4"}));
        check(h == "a=3; b=4",
              "a name set again keeps its first position and takes the latest "
              "value: " + h);
        check(BuildCookieHeader(Lines({"a=1", "a=1"})) == "a=1",
              "an identical re-set stays one pair");
        const std::string three =
            BuildCookieHeader(Lines({"a=1", "b=2", "c=3", "b=9", "a=8"}));
        check(three == "a=8; b=9; c=3",
              "three names, two re-set: first-seen order, latest values: " + three);
    }

    // --- lines without a name=value pair are skipped
    {
        check(BuildCookieHeader(Lines({"Secure", " HttpOnly", "just-a-name",
                                       "=value", "  =value", "a=1"})) == "a=1",
              "name-only and empty-name lines skipped");
        // A bare "Path=/" is a cookie named Path, not an attribute: by the
        // cookie grammar (RFC 6265 5.2) the text before the first ';' is the
        // name-value pair whatever its name. It cannot occur as a Set-Cookie
        // value, where the pair always comes first, so it is kept rather than
        // guessed at.
        check(BuildCookieHeader(Lines({"Path=/"})) == "Path=/",
              "a bare name=value line is a cookie, not a guessed attribute");
    }

    // --- the live instance's four names (Dec 3 2026 probe; values invented)
    {
        const std::string h = BuildCookieHeader(Lines({
            "oc_sessionPassphrase=pw-1; path=/; secure; HttpOnly",
            "__Host-nc_sameSiteCookielax=true; path=/; secure; SameSite=lax",
            "__Host-nc_sameSiteCookiestrict=false; path=/; secure; SameSite=strict",
            "ocinst1ab2cd3ef4=sess-1; path=/; secure; HttpOnly",
        }));
        check(h == "oc_sessionPassphrase=pw-1; __Host-nc_sameSiteCookielax=true; "
                  "__Host-nc_sameSiteCookiestrict=false; ocinst1ab2cd3ef4=sess-1",
              "Talk room-join shape: four pairs, names verbatim incl. __Host-: " + h);
    }

    // --- tolerant input forms
    {
        check(BuildCookieHeader(Lines({"Set-Cookie: a=1; Path=/",
                                       "set-cookie: b=2"})) == "a=1; b=2",
              "a whole header line (with the Set-Cookie: prefix) is accepted");
        check(BuildCookieHeader(Lines({"  a = 1 ; Path=/  "})) == "a=1",
              "padding around the name, value and line is trimmed");
    }

    if (failures > 0) {
        std::cout << "COOKIE HEADER TESTS FAILED (" << failures << ")\n";
        return 1;
    }
    std::cout << "ALL COOKIE HEADER TESTS PASSED\n";
    return 0;
}
