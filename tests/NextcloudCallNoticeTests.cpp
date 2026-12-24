// NextcloudCallNoticeTests — #337-notify offline unit gates: the pure
// decision seam for Talk call lifecycle notices. The Nextcloud poll loop
// has no message-injection seam (RunLoop is a monolithic network loop), so
// the identifier + room token + config -> notice-or-drop decision lives in
// NextcloudAdapter::EvaluateCallNotice / FormatCallNotice (the
// DetectVoiceNote pattern: fixture-tested statics, network-free by design).
//
// Watermark note: in RunLoop the decision point sits AFTER the watermark
// advance (lastMsgId + config-store write) — for dropped AND noticed system
// messages alike — so filtered messages are never re-delivered; that
// ordering is unchanged from the pre-#337 drop behavior and visible in the
// diff. These tests gate the decision itself; live forwarding rides the
// existing poll loop path.
//
// Brief-required cases:
//   (a) call_started in a watched room with notify_calls=true -> one notice
//       carrying the room token and the join wording
//   (b) notify_calls false/absent -> dropped
//   (c) call_started in a non-watched room -> dropped
//   (d) non-call system message (user_added etc.) -> dropped
//   (e) call_ended forwarded when enabled

#include "animus_kernel/ChannelAdapters.h"
#include "animus_kernel/ChannelManager.h"

#include <json/json.h>

#include <iostream>
#include <string>

using animus::kernel::ChannelManager;
using animus::kernel::NextcloudAdapter;
using NCA = NextcloudAdapter::CallNotice;

namespace {
int failures = 0;

void check(bool ok, const std::string& what) {
    std::cout << (ok ? "[ok] " : "[FAIL] ") << what << "\n";
    if (!ok) ++failures;
}

size_t CountOccurrences(const std::string& haystack,
                        const std::string& needle) {
    if (needle.empty()) return 0;
    size_t n = 0;
    for (size_t p = haystack.find(needle); p != std::string::npos;
         p = haystack.find(needle, p + needle.size())) {
        ++n;
    }
    return n;
}

Json::Value Parse(const std::string& s) {
    Json::CharReaderBuilder rb;
    Json::Value v;
    std::istringstream ss(s);
    std::string err;
    Json::parseFromStream(rb, ss, &v, &err);
    return v;
}
} // namespace

int main() {
    const std::string kRoom = "vkyct946";
    const std::string kDisplay = "Dev Lane";

    // --- (a) call_started, watched, notify_calls=true -> Started, one
    //     notice with token + display name + join wording
    {
        check(NCA::Started == NextcloudAdapter::EvaluateCallNotice(
                                  "call_started", true, true),
              "(a) call_started + notify_calls=true + watched -> Started");

        const std::string notice = NextcloudAdapter::FormatCallNotice(
            NCA::Started, kDisplay, kRoom);
        check(notice.find(kRoom) != std::string::npos,
              "(a) notice carries the room token");
        check(notice.find(kDisplay) != std::string::npos,
              "(a) notice carries the display name");
        check(notice.find("plugin \"calls\"") != std::string::npos
                  && notice.find("action \"join\"") != std::string::npos
                  && notice.find("room \"" + kRoom + "\"")
                         != std::string::npos,
              "(a) notice names the join command with the token");
        // Exactly one notice: one started-sentence, not a duplicated
        // forward (the RunLoop branch dispatches at most once per message —
        // single continue-terminated branch; this gates the formatting
        // side of that invariant).
        check(CountOccurrences(notice, "A call started") == 1,
              "(a) exactly one started notice sentence");
        check(notice.rfind("A call started", 0) == 0,
              "(a) notice is the short single line (no preamble glue)");
    }

    // --- (b) notify_calls false / absent -> dropped
    {
        check(NCA::None == NextcloudAdapter::EvaluateCallNotice(
                               "call_started", false, true),
              "(b) notify_calls=false -> dropped");
        // "absent" parses to the same decision input: RunLoop reads the
        // key with a "false" default, so absent == false at this seam.
        check(NCA::None == NextcloudAdapter::EvaluateCallNotice(
                               "call_started", false, true),
              "(b) notify_calls absent (default false) -> dropped");
        check(NCA::None == NextcloudAdapter::EvaluateCallNotice(
                               "call_ended", false, true),
              "(b) call_ended + notify_calls=false -> dropped");
        check(NextcloudAdapter::FormatCallNotice(NCA::None, kDisplay, kRoom)
                  .empty(),
              "(b) None kind formats to no notice (nothing dispatched)");
    }

    // --- (c) call_started in a non-watched room -> dropped
    {
        check(NCA::None == NextcloudAdapter::EvaluateCallNotice(
                               "call_started", true, false),
              "(c) call_started + notify_calls=true + not watched -> dropped");
        check(NCA::None == NextcloudAdapter::EvaluateCallNotice(
                               "call_ended", true, false),
              "(c) call_ended + not watched -> dropped");
    }

    // --- (d) non-call system messages -> dropped (enabled or not)
    {
        const char* others[] = {
            "user_added", "user_removed", "call_missed", "call_left",
            "room_created", "reaction", ""};
        for (const char* id : others) {
            check(NCA::None == NextcloudAdapter::EvaluateCallNotice(
                                   id, true, true),
                  std::string("(d) non-call system message \"") + id
                      + "\" -> dropped");
        }
        // call_missed / call_left explicitly stay dropped even though they
        // are call-lifecycle identifiers (scope: start/end only).
        check(NCA::None == NextcloudAdapter::EvaluateCallNotice(
                               "call_missed", true, true),
              "(d) call_missed stays dropped");
        check(NCA::None == NextcloudAdapter::EvaluateCallNotice(
                               "call_left", true, true),
              "(d) call_left stays dropped");
    }

    // --- (e) call_ended forwarded when enabled (both end identifiers)
    {
        check(NCA::Ended == NextcloudAdapter::EvaluateCallNotice(
                                "call_ended", true, true),
              "(e) call_ended + enabled -> Ended");
        check(NCA::Ended == NextcloudAdapter::EvaluateCallNotice(
                                "call_ended_everyone", true, true),
              "(e) call_ended_everyone + enabled -> Ended");
        const std::string notice = NextcloudAdapter::FormatCallNotice(
            NCA::Ended, kDisplay, kRoom);
        check(notice.find(kRoom) != std::string::npos
                  && notice.find(kDisplay) != std::string::npos
                  && notice.find("ended") != std::string::npos,
              "(e) ended notice carries display name + token + ended");
        check(CountOccurrences(notice, "The call in") == 1,
              "(e) exactly one ended notice sentence");
    }

    // --- Config allowlist: notify_calls accepted; absent stays valid
    //     (opt-in default); watch_tokens already allowlisted (live
    //     instance carries it); unknown keys still fail loudly.
    {
        std::string err;
        Json::Value on = Parse(
            R"({"server_url":"https://nextcloud.example.com",)"
            R"("username":"seat","app_password":"pw",)"
            R"("notify_calls":"true",)"
            R"("watch_tokens":"[\"vkyct946\"]"})");
        check(ChannelManager::ValidateConfig("nextcloud", on, &err),
              "config: notify_calls=true accepted by the allowlist: " + err);

        Json::Value off = Parse(
            R"({"server_url":"https://nextcloud.example.com",)"
            R"("username":"seat","app_password":"pw"})");
        check(ChannelManager::ValidateConfig("nextcloud", off, &err),
              "config: notify_calls absent stays valid (default false): "
                  + err);

        Json::Value typo = on;
        typo["notifycalls"] = "true";  // typo'd key
        check(!ChannelManager::ValidateConfig("nextcloud", typo, &err)
                  && err.find("Unknown nextcloud channel config key")
                          != std::string::npos,
              "config: unknown key still fails loudly with notify_calls "
              "present");
    }

    if (failures > 0) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "All NextcloudCallNoticeTests checks passed\n";
    return 0;
}
