// NextcloudOwnMessageTests — offline unit gates for the account-identity
// seam the Talk poll loop uses to recognise its own messages and its own
// mentions (#337 follow-up: own-message skip by user id).
//
// Nextcloud binds an app password to the login name it was created under.
// When that login name is the account's e-mail address it never equals the
// user id Talk puts on the wire (`actorId`, and `messageParameters[].id`
// for mentions), so the poll loop's login-name-only comparison matched
// nothing: own posts were not skipped and own mentions were not recognised.
//
// The poll loop has no message-injection seam (RunLoop is a monolithic
// network loop), so the two decisions are fixture-tested statics
// (DetectVoiceNote / EvaluateCallNotice pattern). The loop wiring — one
// GET /ocs/v2.php/cloud/user before the first room sync, retried at
// room-sync cadence while unresolved, then IsSelfId at the three former
// `== username` sites — is visible in the diff.
//
// Cases:
//   ParseUserIdentity
//     (a) the OCS identity payload -> the user id
//     (b) non-200 -> empty, whatever the payload says
//     (c) connection failure (status 0) -> empty
//     (d) non-JSON body (an HTML login page), empty body, top-level array
//     (e) ocs.data missing or not an object (OCS error payloads use [])
//     (f) id absent, null, number, empty string, array
//   IsSelfId
//     (g) the user id when it differs from the login name (the live case)
//     (h) the login name, with and without a resolved user id
//     (i) someone else -> not self; ids compare exactly
//     (j) unresolved user id -> login-name-only, the old behavior
//     (k) an empty id is never self, even with an unresolved user id
#include "animus_kernel/ChannelAdapters.h"

#include <iostream>
#include <string>

using animus::kernel::NextcloudAdapter;

namespace {
int failures = 0;

void check(bool ok, const std::string& what) {
    std::cout << (ok ? "[ok] " : "[FAIL] ") << what << "\n";
    if (!ok) ++failures;
}

// The identity payload as the wire carries it (live shape, Dec 3 2026). A
// real response also holds displayname, e-mail, quota and profile keys,
// with lower-case key names; only `id` is read. All values are made up.
std::string Payload(const std::string& idJson) {
    return "{\"ocs\":{\"meta\":{\"status\":\"ok\",\"statuscode\":200,"
           "\"message\":\"OK\"},\"data\":{\"id\":" +
           idJson +
           ",\"displayname\":\"Seat\",\"enabled\":true,\"groups\":[\"seat\"]}}}";
}
} // namespace

int main() {
    // The live case: the login name is the account's e-mail address, and
    // the user id is something else.
    const std::string kLogin = "seat@example.com";
    const std::string kUserId = "seat";

    // --- ParseUserIdentity -------------------------------------------------
    // (a) the OCS identity payload
    check(NextcloudAdapter::ParseUserIdentity(200, Payload("\"seat\"")) ==
              "seat",
          "(a) 200 + the identity payload -> the user id");

    // (b) non-200: an error payload can still carry a data object
    check(NextcloudAdapter::ParseUserIdentity(401, Payload("\"seat\""))
              .empty(),
          "(b) 401 -> empty, whatever the payload says");
    check(NextcloudAdapter::ParseUserIdentity(500, Payload("\"seat\""))
              .empty(),
          "(b) 500 -> empty");
    check(NextcloudAdapter::ParseUserIdentity(302, "").empty(),
          "(b) 302 -> empty");

    // (c) connection failure
    check(NextcloudAdapter::ParseUserIdentity(0, "").empty(),
          "(c) connection failure (status 0) -> empty");

    // (d) bodies that are not the payload
    check(NextcloudAdapter::ParseUserIdentity(
              200, "<!DOCTYPE html><html><body>Please log in</body></html>")
              .empty(),
          "(d) HTML body -> empty");
    check(NextcloudAdapter::ParseUserIdentity(200, "").empty(),
          "(d) empty body -> empty");
    check(NextcloudAdapter::ParseUserIdentity(200, "[]").empty(),
          "(d) top-level array -> empty");

    // (e) ocs.data missing or not an object
    check(NextcloudAdapter::ParseUserIdentity(
              200,
              "{\"ocs\":{\"meta\":{\"status\":\"failure\"},\"data\":[]}}")
              .empty(),
          "(e) OCS error payload (data = []) -> empty");
    check(NextcloudAdapter::ParseUserIdentity(
              200, "{\"ocs\":{\"meta\":{\"status\":\"ok\"}}}")
              .empty(),
          "(e) no data member -> empty");
    check(NextcloudAdapter::ParseUserIdentity(200, "{\"result\":{}}").empty(),
          "(e) no ocs member -> empty");

    // (f) id absent, or not a non-empty string
    check(NextcloudAdapter::ParseUserIdentity(
              200, "{\"ocs\":{\"data\":{\"displayname\":\"Seat\"}}}")
              .empty(),
          "(f) id absent -> empty");
    check(NextcloudAdapter::ParseUserIdentity(200, Payload("null")).empty(),
          "(f) id null -> empty");
    check(NextcloudAdapter::ParseUserIdentity(200, Payload("17")).empty(),
          "(f) id number -> empty");
    check(NextcloudAdapter::ParseUserIdentity(200, Payload("\"\"")).empty(),
          "(f) id empty string -> empty");
    check(NextcloudAdapter::ParseUserIdentity(200, Payload("[]")).empty(),
          "(f) id array -> empty");

    // --- IsSelfId ----------------------------------------------------------
    // (g) the user id differs from the login name: the live case
    check(NextcloudAdapter::IsSelfId("seat", kLogin, kUserId),
          "(g) the user id, when the login name is the e-mail -> self");

    // (h) the login name
    check(NextcloudAdapter::IsSelfId(kLogin, kLogin, kUserId),
          "(h) the login name -> self (user id resolved)");
    check(NextcloudAdapter::IsSelfId("owner", "owner", "owner"),
          "(h) the login name, when it equals the user id -> self");

    // (i) someone else
    check(!NextcloudAdapter::IsSelfId("owner", kLogin, kUserId),
          "(i) another user -> not self (resolved)");
    check(!NextcloudAdapter::IsSelfId("owner", kLogin, ""),
          "(i) another user -> not self (unresolved)");
    check(!NextcloudAdapter::IsSelfId("seat2", kLogin, kUserId),
          "(i) a longer id that contains the user id -> not self");
    check(!NextcloudAdapter::IsSelfId("Seat", kLogin, kUserId),
          "(i) different case -> not self (ids compare exactly)");

    // (j) unresolved user id: login-name-only, the old behavior
    check(NextcloudAdapter::IsSelfId(kLogin, kLogin, ""),
          "(j) unresolved: the login name -> self");
    check(!NextcloudAdapter::IsSelfId("seat", kLogin, ""),
          "(j) unresolved: the user id alone -> not self (old behavior)");

    // (k) an empty id is never self
    check(!NextcloudAdapter::IsSelfId("", kLogin, ""),
          "(k) empty id, unresolved user id -> not self");
    check(!NextcloudAdapter::IsSelfId("", kLogin, kUserId),
          "(k) empty id -> not self");
    check(!NextcloudAdapter::IsSelfId("", "", ""),
          "(k) everything empty -> not self");

    if (failures == 0) {
        std::cout << "NextcloudOwnMessageTests: all checks passed\n";
        return 0;
    }
    std::cout << "NextcloudOwnMessageTests: " << failures << " FAILED\n";
    return 1;
}
