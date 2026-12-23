#include "animus_kernel/ChannelHelpers.h"

#include <iostream>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace animus::kernel;
using channel_detail::SplitForLimit;

namespace {

int g_failures = 0;

void Assert(bool condition, const std::string& msg) {
    if (!condition) {
        std::cerr << "  ASSERT FAILED: " << msg << "\n";
        g_failures++;
    }
}

bool AllWithinLimit(const std::vector<std::string>& chunks, size_t limit) {
    for (const auto& c : chunks) if (c.size() > limit) return false;
    return true;
}

size_t CountFences(const std::string& s) {
    size_t n = 0;
    for (size_t f = s.find("```"); f != std::string::npos; f = s.find("```", f + 3)) ++n;
    return n;
}

std::string Join(const std::vector<std::string>& chunks) {
    std::string out;
    for (const auto& c : chunks) out += c;
    return out;
}

// Reassembly invariant: the only bytes the splitter ADDS are fence-surgery
// markers, and a synthetic close ("\n```", chunk-final) is always immediately
// followed in the join by a synthetic reopen ("```\n", chunk-initial) — the
// exact 8-byte pair "\n``````\n". Removing those pairs from the joined
// chunks must reproduce the original byte-for-byte (nothing dropped, nothing
// invented). Test corpora avoid legitimate empty-line code blocks so the pair
// is unambiguous.
std::string JoinMinusSurgery(const std::vector<std::string>& chunks) {
    std::string out = Join(chunks);
    const std::string pair = "\n``````\n";
    for (size_t f = out.find(pair); f != std::string::npos; f = out.find(pair, f)) {
        out.erase(f, pair.size());
    }
    return out;
}

std::string Paragraphs(int count, int paraSize) {
    std::string out;
    for (int p = 0; p < count; ++p) {
        for (int i = 0; i < paraSize; ++i) out += "word ";
        out += "\n\n";
    }
    return out;
}

} // anonymous namespace

// ============================================================================
// Short text passes through untouched
// ============================================================================
void TestPassthrough() {
    std::cerr << "  TestPassthrough...";
    auto r = SplitForLimit("hello world", 2000);
    Assert(r.size() == 1 && r[0] == "hello world", "short text must pass through");
    std::cerr << " done\n";
}

// ============================================================================
// Exact-limit text is a single chunk
// ============================================================================
void TestExactLimit() {
    std::cerr << "  TestExactLimit...";
    std::string text(2000, 'a');
    auto r = SplitForLimit(text, 2000);
    Assert(r.size() == 1, "exact-limit text must not split, got " + std::to_string(r.size()));
    std::cerr << " done\n";
}

// ============================================================================
// Breaks at paragraph boundaries when available
// ============================================================================
void TestParagraphBoundary() {
    std::cerr << "  TestParagraphBoundary...";
    const std::string text = Paragraphs(3, 5) + "tail paragraph that will not fit\n\n";
    // ~27 bytes per paragraph: boundaries at ~27/54/81; limit 60 breaks at 54.
    auto r = SplitForLimit(text, 60);
    Assert(r.size() >= 2, "should split");
    Assert(AllWithinLimit(r, 60), "all chunks within limit");
    Assert(r[0].size() >= 2 && r[0].substr(r[0].size() - 2) == "\n\n",
           "first chunk should end at a paragraph boundary");
    Assert(Join(r) == text, "prose reassembly must be byte-identical");
    std::cerr << " done\n";
}

// ============================================================================
// No boundaries: hard cuts, all within limit, always advances
// ============================================================================
void TestHardCutUnbroken() {
    std::cerr << "  TestHardCutUnbroken...";
    const std::string text(5000, 'x');  // no whitespace at all
    auto r = SplitForLimit(text, 2000);
    Assert(r.size() >= 3, "5000 unbroken bytes at limit 2000 need >=3 chunks, got " + std::to_string(r.size()));
    Assert(AllWithinLimit(r, 2000), "all chunks within limit");
    Assert(Join(r) == text, "reassembly must be byte-identical even for hard cuts");
    std::cerr << " done\n";
}

// ============================================================================
// Code fence spanning a chunk boundary is closed and reopened
// ============================================================================
void TestFenceSpanningChunks() {
    std::cerr << "  TestFenceSpanningChunks...";
    // Fence at the very start so the split is forced inside it (no earlier
    // boundary to prefer).
    const std::string fenceBody(3500, 'c');
    const std::string text = "```rust\n" + fenceBody + "\n```\n\noutro";
    auto r = SplitForLimit(text, 2000);
    Assert(r.size() >= 2, "must split");
    Assert(AllWithinLimit(r, 2000), "all chunks within limit despite fence surgery");
    Assert(r[0].size() >= 4 && r[0].substr(r[0].size() - 4) == "\n```",
           "chunk 1 must close the fence when split mid-fence");
    Assert(r[1].rfind("```", 0) == 0, "chunk 2 must reopen the fence");
    Assert(JoinMinusSurgery(r) == text, "reassembly minus fence surgery must equal original");
    std::cerr << " done\n";
}

// ============================================================================
// A break BEFORE a whole fence is preferred over mid-fence surgery when a
// paragraph boundary makes it available.
// ============================================================================
void TestPrefersBreakBeforeFence() {
    std::cerr << "  TestPrefersBreakBeforeFence...";
    // Prose sized so the natural break lands right after the opener line of a
    // SHORT fence: the guard pulls the break back to before the opener, the
    // whole fence rides in the next chunk, no surgery anywhere.
    const std::string text = Paragraphs(47, 8)          // 1974 bytes ending "\n\n"
        + "```rust\n" + std::string(100, 'c') + "\n```\n\noutro";
    auto r = SplitForLimit(text, 2000);
    Assert(AllWithinLimit(r, 2000), "all chunks within limit");
    Assert(Join(r) == text, "no surgery needed: reassembly identical");
    Assert(r.size() == 2, "expected exactly 2 chunks, got " + std::to_string(r.size()));
    Assert(r[0].find("```") == std::string::npos,
           "chunk 1 should end before the fence opens");
    Assert(r[1].rfind("```rust", 0) == 0,
           "chunk 2 should start with the whole fence");
    std::cerr << " done\n";
}

// ============================================================================
// Fence opened in a later chunk keeps state across boundaries
// ============================================================================
void TestFenceStateAcrossChunks() {
    std::cerr << "  TestFenceStateAcrossChunks...";
    // Prose chunk 1, fence starts late in chunk 1 and runs into chunk 2,
    // closes in chunk 2, more prose after.
    std::string text = Paragraphs(6, 30);            // ~960 bytes of prose
    text += "```\n";                                  // fence opens near the end
    text += std::string(2500, 'k');                  // fence body crosses the boundary
    text += "\n```\n\nfinal prose paragraph here\n\n";
    auto r = SplitForLimit(text, 1000);
    Assert(AllWithinLimit(r, 1000), "all chunks within limit");
    bool sawReopen = false;
    for (size_t i = 1; i < r.size(); ++i) {
        if (r[i].rfind("```\n", 0) == 0) { sawReopen = true; break; }
    }
    Assert(sawReopen, "a later chunk must reopen a fence carried across a boundary");
    Assert(JoinMinusSurgery(r) == text, "reassembly minus surgery equals original");
    // Every chunk except possibly the last must have balanced fences.
    for (size_t i = 0; i + 1 < r.size(); ++i) {
        Assert(CountFences(r[i]) % 2 == 0,
               "chunk " + std::to_string(i) + " must have balanced fences");
    }
    std::cerr << " done\n";
}

// ============================================================================
// The #30 acceptance shape: 5k Discord message, paragraphs + code block,
// arrives as ~3 sequential chunks, nothing dropped, code intact.
// ============================================================================
void TestAcceptanceFiveKDiscord() {
    std::cerr << "  TestAcceptanceFiveKDiscord...";
    std::string text = Paragraphs(8, 40);                   // ~1616 bytes prose
    text += "```cpp\nint main() {\n    return 0;\n}\n```\n\n";  // small fence
    text += Paragraphs(8, 40);                              // ~1616 bytes prose
    text += "```\n" + std::string(1400, 'z') + "\n```\n\n";  // big fence, forces split inside it
    text += "closing prose\n\n";
    Assert(text.size() > 4600, "test corpus must actually be ~5k, got " + std::to_string(text.size()));

    auto r = SplitForLimit(text, 2000);
    Assert(r.size() >= 3, "5k message should yield ~3+ chunks, got " + std::to_string(r.size()));
    Assert(AllWithinLimit(r, 2000), "all chunks within Discord's 2000 cap");
    Assert(JoinMinusSurgery(r) == text, "nothing dropped: reassembly equals original");
    for (size_t i = 0; i + 1 < r.size(); ++i) {
        Assert(CountFences(r[i]) % 2 == 0, "non-final chunks must be fence-balanced");
    }
    std::cerr << " done\n";
}

// ============================================================================
// Small limits are respected down to the 16-byte floor
// ============================================================================
void TestSmallLimitFloor() {
    std::cerr << "  TestSmallLimitFloor...";
    const std::string text(300, 'q');
    auto r = SplitForLimit(text, 40);
    Assert(r.size() >= 7, "300 bytes at limit 40 need >=7 chunks");
    Assert(AllWithinLimit(r, 40), "all chunks within the small limit");
    Assert(Join(r) == text, "reassembly identical");

    auto tiny = SplitForLimit(text, 10);  // below floor: clamped to 16
    Assert(AllWithinLimit(tiny, 16), "sub-floor limit clamps to 16");
    Assert(Join(tiny) == text, "reassembly identical even below the floor");
    std::cerr << " done\n";
}

// ============================================================================
// Fence that never closes (author's unterminated fence) — no surgery on the
// final chunk, bytes preserved verbatim
// ============================================================================
void TestUnterminatedFenceFinalChunk() {
    std::cerr << "  TestUnterminatedFenceFinalChunk...";
    std::string text = Paragraphs(4, 30);
    text += "```\n" + std::string(900, 'u');  // unterminated, near the end
    auto r = SplitForLimit(text, 500);
    Assert(AllWithinLimit(r, 500), "all chunks within limit");
    const std::string last = r.back();
    Assert(last.substr(last.size() - 4) != "\n```",
           "final chunk must not gain a synthetic close");
    Assert(JoinMinusSurgery(r) == text, "bytes preserved verbatim");
    std::cerr << " done\n";
}

// ============================================================================
// Email poll cursor helpers (2026-12-04 replay guard): the pure logic under
// the EmailAdapter's persisted position — stamp parsing, the message key and
// its total order, the cursor's encoded form, the listing walk and
// enrollment. All header-inline, so nothing here needs the kernel library.
// ============================================================================

using channel_detail::CompareEmailKeys;
using channel_detail::CompareEmailStamps;
using channel_detail::DecodeEmailCursor;
using channel_detail::EmailCursorAllows;
using channel_detail::EmailCursor;
using channel_detail::EmailEnrollResult;
using channel_detail::EmailKeyFromMessage;
using channel_detail::EmailListingPage;
using channel_detail::EmailMessageKey;
using channel_detail::EmailWalkResult;
using channel_detail::EmailWalkStop;
using channel_detail::EncodeEmailCursor;
using channel_detail::FindNewestEmail;
using channel_detail::GetString;
using channel_detail::IsOwnEmail;
using channel_detail::kEmailPollMaxPages;
using channel_detail::ParseIso8601Utc;
using channel_detail::ParseJson;
using channel_detail::WalkEmailListing;

// A listing entry; ids and stamps are the server's, verbatim.
Json::Value MailEntry(const std::string& id, const std::string& stamp,
                      const std::string& from = "t@revicoat.com",
                      const std::string& label = "received") {
    Json::Value m(Json::objectValue);
    m["message_id"] = id;
    m["thread_id"] = "thr-" + id;
    m["from"] = from;
    m["subject"] = "s " + id;
    m["created_at"] = stamp;
    Json::Value labels(Json::arrayValue);
    if (!label.empty()) labels.append(label);
    m["labels"] = labels;
    m["preview"] = "preview " + id;
    return m;
}

EmailMessageKey MailKey(const Json::Value& entry) {
    EmailMessageKey k;
    Assert(EmailKeyFromMessage(entry, k), "fixture: every entry is positionable");
    return k;
}

// A cursor sitting on `entry`.
EmailCursor MailCursorAt(const Json::Value& entry) {
    EmailCursor c;
    c.enrolled = true;
    c.key = MailKey(entry);
    return c;
}

EmailListingPage MailPage(std::initializer_list<Json::Value> entries,
                          const std::string& nextToken = "") {
    EmailListingPage p;
    p.ok = true;
    p.messages.assign(entries);
    p.nextPageToken = nextToken;
    return p;
}

// A listing that answers the same page to every request.
auto MailOnePage(const EmailListingPage& page) {
    return [page](const std::string&) { return page; };
}

// A listing keyed by page token ("" = the first page). A token it was never
// given is an unreadable page, so an unexpected request cannot pass silently.
auto MailByToken(std::map<std::string, EmailListingPage> pages) {
    return [pages = std::move(pages)](const std::string& token) {
        const auto it = pages.find(token);
        return it == pages.end() ? EmailListingPage{} : it->second;
    };
}

std::vector<std::string> MailIds(const EmailWalkResult& r) {
    std::vector<std::string> v;
    for (const auto& m : r.candidates) v.push_back(GetString(m, "message_id"));
    return v;
}

// What the exact predicate would release from a walk's candidates.
std::vector<std::string> MailReleased(const EmailCursor& cursor, const EmailWalkResult& r) {
    std::vector<std::string> v;
    for (const auto& m : r.candidates) {
        EmailMessageKey k;
        if (EmailKeyFromMessage(m, k) && EmailCursorAllows(cursor, k)) v.push_back(k.messageId);
    }
    return v;
}

// ============================================================================
// Stamp parsing
// ============================================================================
void TestParseIso8601Utc() {
    std::cerr << "  TestParseIso8601Utc...";
    long long secs = -1, nanos = -1;
    auto parsesTo = [&](const std::string& s, long long wantSecs, long long wantNanos) {
        return ParseIso8601Utc(s, secs, nanos) && secs == wantSecs && nanos == wantNanos;
    };
    Assert(parsesTo("2026-12-04T16:09:20.630Z", 1796400560LL, 630000000LL),
           "(a) a listing stamp parses to epoch seconds + nanoseconds");
    Assert(parsesTo("1970-01-01T00:00:00Z", 0, 0), "(b) the epoch");
    Assert(parsesTo("2000-02-29T12:00:00Z", 951825600LL, 0), "(c) a leap day");
    Assert(parsesTo("2100-03-01T00:00:00Z", 4107542400LL, 0), "(d) 2100 is not a leap year");
    Assert(parsesTo("1969-12-31T23:59:59Z", -1, 0), "(e) before the epoch");
    Assert(parsesTo("2026-12-31T23:59:60Z", 1798761600LL, 0), "(f) a leap second is an instant");
    Assert(parsesTo("2026-12-04T16:09:20.63Z", 1796400560LL, 630000000LL) &&
               parsesTo("2026-12-04T16:09:20.630000Z", 1796400560LL, 630000000LL),
           "(g) the fraction's width does not matter");
    Assert(parsesTo("2026-12-04T16:09:20.6300000001Z", 1796400560LL, 630000000LL),
           "(h) digits beyond nanoseconds are dropped");
    Assert(parsesTo("2026-12-04T16:09:20.000000001Z", 1796400560LL, 1),
           "(i) nanosecond resolution");
    Assert(parsesTo("2026-12-04T17:09:20.630+01:00", 1796400560LL, 630000000LL), "(j) +HH:MM");
    Assert(parsesTo("2026-12-04T17:09:20.630+0100", 1796400560LL, 630000000LL), "(k) +HHMM");
    Assert(parsesTo("2026-12-04T11:09:20-05:00", 1796400560LL, 0), "(l) -HH:MM");
    Assert(parsesTo("2026-12-04T17:09:20+01", 1796400560LL, 0), "(m) +HH");
    const char* bad[] = {
        "", "2026-12-04", "2026-12-04 16:09:20Z", "2026-12-04T16:09:20",
        "2026-12-04T16:09:20.Z", "2026-12-04T16:09:20.630Zx", "2026-12-04T16:09:20ZZ",
        "2026-13-04T16:09:20Z", "2026-00-04T16:09:20Z", "2026-12-00T16:09:20Z",
        "2026-12-32T16:09:20Z", "2026-12-04T24:00:00Z", "2026-12-04T16:60:00Z",
        "2026-12-04T16:09:61Z", "2026-12-04T16:09:20+15:00", "2026-12-04T16:09:20+01:60",
        "2026-12-04T16:09:20+0", "2026-12-04T16:09:20+01:0", "2026-12-04T16:09:20-",
        "x026-12-04T16:09:20Z", "2026-12-04T16:09:20.630", "2026-12-04t16:09:20Z",
    };
    int rejected = 0;
    for (const char* s : bad) {
        secs = 5;
        nanos = 7;
        if (!ParseIso8601Utc(s, secs, nanos) && secs == 0 && nanos == 0) ++rejected;
        else std::cerr << " [accepted: '" << s << "'] ";
    }
    Assert(rejected == static_cast<int>(sizeof(bad) / sizeof(bad[0])),
           "(n) every malformed stamp is rejected and zeroes both outputs");
    std::cerr << " done\n";
}

// ============================================================================
// The message key and its order
// ============================================================================
void TestEmailKeyFromMessage() {
    std::cerr << "  TestEmailKeyFromMessage...";
    EmailMessageKey k;
    const Json::Value ok = MailEntry("<m1@email.amazonses.com>", "2026-12-04T16:09:20.630Z");
    Assert(EmailKeyFromMessage(ok, k) && k.secs == 1796400560LL && k.nanos == 630000000LL,
           "(a) a listing entry is positioned by its stamp");
    Assert(k.createdAt == "2026-12-04T16:09:20.630Z" &&
               k.messageId == "<m1@email.amazonses.com>",
           "(b) stamp and id are kept verbatim");
    Json::Value noId = ok;
    noId.removeMember("message_id");
    Assert(!EmailKeyFromMessage(noId, k), "(c) no message_id: not positionable");
    Json::Value noStamp = ok;
    noStamp.removeMember("created_at");
    Assert(!EmailKeyFromMessage(noStamp, k), "(d) no created_at: not positionable");
    Json::Value badStamp = ok;
    badStamp["created_at"] = "yesterday";
    Assert(!EmailKeyFromMessage(badStamp, k), "(e) an unparseable created_at: not positionable");
    Json::Value typedStamp = ok;
    typedStamp["created_at"] = 20261204;
    Assert(!EmailKeyFromMessage(typedStamp, k), "(f) a non-string created_at: not positionable");
    Assert(!EmailKeyFromMessage(Json::Value(Json::arrayValue), k), "(g) an array: not positionable");
    Assert(!EmailKeyFromMessage(Json::Value(), k), "(h) a null value: not positionable");
    std::cerr << " done\n";
}

void TestCompareEmailKeys() {
    std::cerr << "  TestCompareEmailKeys...";
    const EmailMessageKey a{1000, 500000000, "t", "m-a"};
    const EmailMessageKey b{1000, 500000000, "t", "m-b"};
    Assert(CompareEmailKeys(a, b) < 0 && CompareEmailKeys(b, a) > 0,
           "(a) equal stamp: ordered by the id's bytes");
    Assert(CompareEmailKeys(a, a) == 0 && CompareEmailStamps(a, b) == 0,
           "(b) equal stamp and id compare equal");
    Assert(CompareEmailKeys(b, EmailMessageKey{1000, 500000001, "t", "a"}) < 0,
           "(c) a later nanosecond comes first, whatever the ids");
    Assert(CompareEmailKeys(b, EmailMessageKey{1001, 0, "t", "a"}) < 0,
           "(d) a later second comes first, whatever the ids");
    const EmailMessageKey p = MailKey(MailEntry("m-2", "2026-12-04T16:09:20.63Z"));
    const EmailMessageKey q = MailKey(MailEntry("m-1", "2026-12-04T16:09:20.630Z"));
    Assert(CompareEmailStamps(p, q) == 0 && CompareEmailKeys(q, p) < 0,
           "(e) one instant written with two fraction widths is one stamp");
    std::cerr << " done\n";
}

// ============================================================================
// The cursor's exact predicate
// ============================================================================
void TestEmailCursorAllows() {
    std::cerr << "  TestEmailCursorAllows...";
    const std::string T = "2026-12-04T16:09:20.630Z";
    const EmailCursor at = MailCursorAt(MailEntry("m3", T));
    Assert(!EmailCursorAllows(EmailCursor{}, MailKey(MailEntry("zz", "2030-01-01T00:00:00Z"))),
           "(a) an absent cursor allows nothing, however new the message");
    Assert(!EmailCursorAllows(at, MailKey(MailEntry("zz", "2026-12-04T16:09:19.630Z"))),
           "(b) an older stamp is refused, whatever the id");
    Assert(!EmailCursorAllows(at, MailKey(MailEntry("m2", T))),
           "(c) same stamp, smaller id: refused");
    Assert(!EmailCursorAllows(at, MailKey(MailEntry("m3", T))),
           "(d) the cursor's own message: refused");
    Assert(EmailCursorAllows(at, MailKey(MailEntry("m4", T))),
           "(e) same stamp, larger id: allowed");
    Assert(EmailCursorAllows(at, MailKey(MailEntry("a", "2026-12-04T16:09:20.631Z"))),
           "(f) one millisecond newer: allowed");
    EmailCursor empty;
    empty.enrolled = true;
    Assert(EmailCursorAllows(empty, MailKey(MailEntry("first", "1970-01-01T00:00:01Z"))),
           "(g) enrolled on an empty inbox: everything is newer");
    std::cerr << " done\n";
}

void TestEncodeDecodeEmailCursor() {
    std::cerr << "  TestEncodeDecodeEmailCursor...";
    const EmailCursor at =
        MailCursorAt(MailEntry("<m7@email.amazonses.com>", "2026-12-04T16:09:20.630Z"));
    const Json::Value shape = ParseJson(EncodeEmailCursor(at));
    Assert(shape.isObject() && shape.getMemberNames().size() == 2 &&
               shape["created_at"].isString() && shape["message_id"].isString() &&
               shape["created_at"].asString() == "2026-12-04T16:09:20.630Z" &&
               shape["message_id"].asString() == "<m7@email.amazonses.com>",
           "(a) the persisted form is exactly the stamp and the id, verbatim");
    EmailCursor decoded;
    Assert(DecodeEmailCursor(EncodeEmailCursor(at), decoded) && decoded.enrolled &&
               CompareEmailKeys(decoded.key, at.key) == 0 &&
               decoded.key.createdAt == at.key.createdAt &&
               decoded.key.messageId == at.key.messageId,
           "(b) round trip");
    EmailCursor empty;
    empty.enrolled = true;
    Assert(DecodeEmailCursor(EncodeEmailCursor(empty), decoded) && decoded.enrolled &&
               decoded.key.messageId.empty(),
           "(c) enrolled on an empty inbox round-trips as exactly that");
    const char* bad[] = {
        "", "not json", "null", "[]", "17", "\"enrolled\"", "{}",
        "{\"created_at\":\"2026-12-04T16:09:20Z\"}",
        "{\"message_id\":\"m\"}",
        "{\"created_at\":123,\"message_id\":\"m\"}",
        "{\"created_at\":\"2026-12-04T16:09:20Z\",\"message_id\":null}",
        "{\"created_at\":\"yesterday\",\"message_id\":\"m\"}",
        "{\"created_at\":\"\",\"message_id\":\"m\"}",
        "{\"created_at\":\"2026-12-04T16:09:20Z\",\"message_id\":\"\"}",
    };
    int rejected = 0;
    for (const char* s : bad) {
        decoded.enrolled = true;
        if (!DecodeEmailCursor(s, decoded) && !decoded.enrolled) ++rejected;
        else std::cerr << " [accepted: " << s << "] ";
    }
    Assert(rejected == static_cast<int>(sizeof(bad) / sizeof(bad[0])),
           "(d) every corrupt or foreign row is rejected and leaves the cursor absent");
    Assert(!DecodeEmailCursor("{\"created_at\":\"\",\"message_id\":\"m\"}", decoded),
           "(e) a half-empty row must not read as enrolled on an empty inbox");
    std::cerr << " done\n";
}

// ============================================================================
// Own sent mail
// ============================================================================
void TestIsOwnEmail() {
    std::cerr << "  TestIsOwnEmail...";
    const std::string T = "2026-12-04T16:09:20.630Z";
    const std::set<std::string> own{"seat-e2e@agentmail.to"};
    Assert(IsOwnEmail(MailEntry("m", T, "Buffett <seat-e2e@agentmail.to>", "sent"), own),
           "(a) the sent label");
    Assert(IsOwnEmail(MailEntry("m", T, "anyone@else.org", "sent"), std::set<std::string>{}),
           "(b) the sent label is enough on its own");
    Json::Value bare = MailEntry("m", T, "x@y.z", "");
    bare["labels"] = "SENT";
    Assert(IsOwnEmail(bare, own), "(c) a bare label string, any case");
    Json::Value counted = MailEntry("m", T, "x@y.z", "");
    counted["labels"] = Json::Value(Json::objectValue);
    counted["labels"]["sent"] = 1;
    Assert(IsOwnEmail(counted, own), "(d) the object-with-counts label form");
    Assert(IsOwnEmail(MailEntry("m", T, "Buffett <SEAT-E2E@AgentMail.To>", "unread"), own),
           "(e) the sender is an own address: display name and case do not matter");
    Assert(IsOwnEmail(MailEntry("m", T, "seat-e2e@agentmail.to", ""), own),
           "(f) the sender is an own address, bare, with no label");
    Assert(!IsOwnEmail(MailEntry("m", T, "Thomas <t@revicoat.com>", "received"), own),
           "(g) another sender, an inbound label: not own");
    Assert(!IsOwnEmail(MailEntry("m", T, "", "received"), own), "(h) an empty sender: not own");
    Assert(!IsOwnEmail(MailEntry("m", T, "x@y.z", "inbox"), own),
           "(i) an inbox label is not the sent label");
    Assert(!IsOwnEmail(Json::Value(Json::arrayValue), own), "(j) a non-object: not own");
    std::cerr << " done\n";
}

// ============================================================================
// The listing walk
// ============================================================================
void TestWalkEmailListing() {
    std::cerr << "  TestWalkEmailListing...";
    const std::string Tm = "2026-12-04T16:09:19.630Z";
    const std::string T = "2026-12-04T16:09:20.630Z";
    const std::string T1 = "2026-12-04T16:09:21.630Z";
    const std::string T4 = "2026-12-04T16:09:24.630Z";
    const EmailCursor at = MailCursorAt(MailEntry("m5", T));   // the cursor sits on m5
    EmailWalkResult r;

    // One page that passes the cursor.
    r = WalkEmailListing(at, MailOnePage(MailPage({MailEntry("m9", T4), MailEntry("m6", T1),
                                                   MailEntry("m5", T), MailEntry("m4", Tm),
                                                   MailEntry("m0", "2026-11-01T00:00:00Z")})));
    Assert(MailIds(r) == std::vector<std::string>{"m9", "m6", "m5"},
           "(a) collects the newest slice down to the cursor's stamp, cursor message included");
    Assert(r.stop == EmailWalkStop::ReachedCursor && r.pages == 1,
           "(b) stop reason: reached-cursor after one page");
    Assert(MailReleased(at, r) == std::vector<std::string>{"m9", "m6"},
           "(c) the exact predicate releases only what is strictly newer than the cursor");

    // A same-millisecond group straddling a page boundary, with an id BELOW
    // the cursor's listed before ids above it.
    r = WalkEmailListing(at, MailByToken({{"", MailPage({MailEntry("m9", T), MailEntry("m3", T),
                                                            MailEntry("m7", T)},
                                                     "t1")},
                                           {"t1", MailPage({MailEntry("m8", T), MailEntry("m2", Tm)})}}));
    Assert(r.pages == 2 && r.stop == EmailWalkStop::ReachedCursor,
           "(d) a page ending on the cursor's stamp is not the end: the next page is read");
    Assert(MailIds(r) == std::vector<std::string>{"m9", "m3", "m7", "m8"},
           "(f) the whole tie group is collected; the walk decides nothing by id");
    Assert(MailReleased(at, r) == std::vector<std::string>{"m9", "m7", "m8"},
           "(e) the continuation page's m8 is released; m3, below the cursor by id, is not");

    // An id repeated across pages (server overlap) is collected once.
    r = WalkEmailListing(at, MailByToken({{"", MailPage({MailEntry("m9", T4), MailEntry("m8", T1)},
                                                     "t1")},
                                           {"t1", MailPage({MailEntry("m8", T1), MailEntry("m6", T1),
                                                             MailEntry("m4", Tm)})}}));
    Assert(MailIds(r) == std::vector<std::string>{"m9", "m8", "m6"},
           "(g) an id repeated across pages is collected once");

    // Entries that cannot be positioned.
    r = WalkEmailListing(at, MailOnePage(MailPage({MailEntry("", T4), MailEntry("m9", T4),
                                                   MailEntry("bad", "yesterday"),
                                                   MailEntry("m4", Tm)})));
    Assert(MailIds(r) == std::vector<std::string>{"m9"} && r.skippedUnpositionable == 2,
           "(h) entries with no usable stamp or id are skipped and counted, never candidates");

    // Nothing newer than the cursor.
    r = WalkEmailListing(at, MailOnePage(MailPage({MailEntry("m5", T), MailEntry("m4", Tm)})));
    Assert(MailIds(r) == std::vector<std::string>{"m5"} && MailReleased(at, r).empty(),
           "(i) a listing with nothing newer collects only the cursor message, which releases nothing");

    // Endings.
    r = WalkEmailListing(at, MailOnePage(MailPage({})));
    Assert(r.candidates.empty() && r.stop == EmailWalkStop::NoFurtherPage && r.pages == 1,
           "(j) an empty listing ends cleanly");
    r = WalkEmailListing(at, [](const std::string&) { return EmailListingPage{}; });
    Assert(r.candidates.empty() && r.stop == EmailWalkStop::FetchFailed && r.pages == 0,
           "(k) a first page that cannot be read");
    r = WalkEmailListing(at, MailByToken({{"", MailPage({MailEntry("m9", T4)}, "t1")},
                                           {"t1", EmailListingPage{}}}));
    Assert(MailIds(r) == std::vector<std::string>{"m9"} &&
               r.stop == EmailWalkStop::FetchFailed && r.pages == 1,
           "(l) a later page that cannot be read: what was seen is kept and the stop says so");
    r = WalkEmailListing(at, MailByToken({{"", MailPage({MailEntry("m9", T4)}, "t1")},
                                           {"t1", MailPage({MailEntry("m8", T1)}, "t1")}}));
    Assert(r.stop == EmailWalkStop::TokenRepeated && r.pages == 2,
           "(m) a token handed back twice");
    int fetches = 0;
    r = WalkEmailListing(
        at, [&](const std::string&) { ++fetches; return MailPage({}, "t" + std::to_string(fetches)); });
    Assert(r.stop == EmailWalkStop::PageLimit && r.pages == kEmailPollMaxPages &&
               fetches == static_cast<int>(kEmailPollMaxPages),
           "(n) a server that mints tokens forever stops at the page bound");
    std::cerr << " done\n";
}

// ============================================================================
// Enrollment: where an absent cursor is placed
// ============================================================================
void TestFindNewestEmail() {
    std::cerr << "  TestFindNewestEmail...";
    const std::string Tm = "2026-12-04T16:09:19.630Z";
    const std::string T = "2026-12-04T16:09:20.630Z";
    const std::string T1 = "2026-12-04T16:09:21.630Z";
    const std::string T4 = "2026-12-04T16:09:24.630Z";
    EmailEnrollResult e;

    // The common inbox: one page, and its first entry is the newest.
    e = FindNewestEmail(MailOnePage(
        MailPage({MailEntry("m9", T4), MailEntry("m6", T1), MailEntry("m5", T)})));
    Assert(e.ok && e.newest.messageId == "m9" && e.stop == EmailWalkStop::PassedNewest &&
               e.pages == 1 && e.seen == 3,
           "(a) the newest entry of the first page is the watermark, for one request");

    // A tie group at the top that fills the first page: its largest id is on the next page.
    e = FindNewestEmail(MailByToken({{"", MailPage({MailEntry("m5", T), MailEntry("m9", T),
                                                            MailEntry("m1", T)},
                                                     "t1")},
                                     {"t1", MailPage({MailEntry("m7", T), MailEntry("mz", T),
                                                       MailEntry("m0", Tm)})}}));
    Assert(e.pages == 2 && e.stop == EmailWalkStop::PassedNewest,
           "(b) a top tie group is read to its end before the position is called known");
    Assert(e.ok && e.newest.messageId == "mz",
           "(c) the watermark is the tie group's largest id, not its first-listed entry");
    EmailCursor enrolled;
    enrolled.enrolled = true;
    enrolled.key = e.newest;
    bool noneNewer = true;
    for (const char* id : {"m1", "m5", "m7", "m9", "mz"})
        noneNewer = noneNewer && !EmailCursorAllows(enrolled, MailKey(MailEntry(id, T)));
    Assert(noneNewer && !EmailCursorAllows(enrolled, MailKey(MailEntry("m0", Tm))),
           "(d) nothing already in the inbox is newer than the watermark");
    Assert(EmailCursorAllows(enrolled, MailKey(MailEntry("later", T4))),
           "(e) mail that arrives afterwards is newer");

    // A listing that is one tie group throughout.
    e = FindNewestEmail(MailByToken({{"", MailPage({MailEntry("a1", T), MailEntry("c1", T)}, "t1")},
                                     {"t1", MailPage({MailEntry("b1", T), MailEntry("d1", T)})}}));
    Assert(e.ok && e.newest.messageId == "d1" && e.stop == EmailWalkStop::NoFurtherPage &&
               e.pages == 2,
           "(f) a listing that is one tie group: all of it is read, the largest id wins");

    // An empty inbox.
    e = FindNewestEmail(MailOnePage(MailPage({})));
    Assert(e.ok && e.newest.messageId.empty() && e.stop == EmailWalkStop::NoFurtherPage &&
               e.pages == 1,
           "(g) an empty inbox enrolls: the position is known, and empty");
    EmailCursor empty;
    empty.enrolled = true;
    Assert(EmailCursorAllows(empty, MailKey(MailEntry("first", T))),
           "(h) so the first message to arrive is dispatched");
    e = FindNewestEmail(MailOnePage(
        MailPage({MailEntry("", T), MailEntry("x", "yesterday")})));
    Assert(e.ok && e.newest.messageId.empty() && e.skippedUnpositionable == 2 && e.seen == 0,
           "(i) a listing with nothing positionable enrolls as empty");

    // Abnormal endings: the position is NOT known, whatever was seen, and
    // the caller enrolls nothing.
    e = FindNewestEmail([](const std::string&) { return EmailListingPage{}; });
    Assert(!e.ok && e.stop == EmailWalkStop::FetchFailed && e.pages == 0,
           "(j) an unreadable first page");
    e = FindNewestEmail(MailByToken({{"", MailPage({MailEntry("m5", T), MailEntry("m9", T),
                                                            MailEntry("m1", T)},
                                                     "t1")},
                                     {"t1", EmailListingPage{}}}));
    Assert(!e.ok && e.newest.messageId.empty() && e.stop == EmailWalkStop::FetchFailed &&
               e.pages == 1,
           "(k) an unreadable later page: nothing is enrolled, though entries were seen");
    e = FindNewestEmail(MailByToken({{"", MailPage({MailEntry("m5", T), MailEntry("m9", T)}, "t1")},
                                     {"t1", MailPage({MailEntry("m7", T)}, "t1")}}));
    Assert(!e.ok && e.newest.messageId.empty() && e.stop == EmailWalkStop::TokenRepeated &&
               e.pages == 2,
           "(l) a token handed back twice: nothing is enrolled");
    int fetches = 0;
    e = FindNewestEmail([&](const std::string&) {
        ++fetches;
        return MailPage({MailEntry("m5", T)}, "t" + std::to_string(fetches));
    });
    Assert(!e.ok && e.newest.messageId.empty() && e.stop == EmailWalkStop::PageLimit &&
               e.pages == kEmailPollMaxPages,
           "(m) a tie group that never ends: the page bound stops it and nothing is enrolled");

    // The incident shape at the helper level: enrolled on an inbox, a pass
    // over that same inbox releases nothing.
    const auto inbox = MailOnePage(
        MailPage({MailEntry("m9", T4), MailEntry("m6", T1), MailEntry("m5", T)}));
    e = FindNewestEmail(inbox);
    enrolled.key = e.newest;
    Assert(e.ok && MailReleased(enrolled, WalkEmailListing(enrolled, inbox)).empty(),
           "(n) a pass over the inbox it was enrolled on releases nothing");
    const auto after = MailOnePage(MailPage(
        {MailEntry("m10", "2026-12-04T16:09:25.630Z"), MailEntry("m9", T4), MailEntry("m6", T1)}));
    Assert(MailReleased(enrolled, WalkEmailListing(enrolled, after)) == std::vector<std::string>{"m10"},
           "(o) a pass after new mail arrives releases exactly that mail");
    std::cerr << " done\n";
}

// ============================================================================
// Channel config update (#367)
// ============================================================================

void TestMergeChannelConfigUpdate() {
    std::cerr << "  TestMergeChannelConfigUpdate...";
    using channel_detail::MergeChannelConfigUpdate;
    using channel_detail::WithoutNullMembers;
    using channel_detail::IsMaskedChannelSecret;
    const auto Obj = [](std::vector<std::pair<std::string, Json::Value>> items) {
        Json::Value v(Json::objectValue);
        for (const auto& kv : items) v[kv.first] = kv.second;
        return v;
    };
    Json::Value rooms(Json::arrayValue);
    rooms.append("room-a");
    const Json::Value stored = Obj({
        {"server_url", "https://cloud.example.test"},
        {"app_password", "stored-password"},
        {"notify_calls", "true"},
        {"watch_tokens", rooms},
    });
    const Json::Value null;

    // A request that leaves keys out.
    const Json::Value a = MergeChannelConfigUpdate(
        stored, Obj({{"server_url", "https://other.example.test"}}));
    Assert(a["server_url"].asString() == "https://other.example.test",
           "(a) a sent key overwrites its stored value");
    Assert(a["app_password"].asString() == "stored-password",
           "(b) a secret the request leaves out is kept");
    Assert(a["notify_calls"].asString() == "true" && a["watch_tokens"] == rooms,
           "(c) keys the request leaves out are kept");

    // A blank or masked secret is unchanged; a new value replaces it.
    Assert(MergeChannelConfigUpdate(stored, Obj({{"app_password", ""}}))["app_password"].asString()
               == "stored-password",
           "(d) a blank secret keeps the stored value");
    Assert(MergeChannelConfigUpdate(stored, Obj({{"app_password", "***"}}))["app_password"].asString()
               == "stored-password",
           "(e) a masked secret keeps the stored value");
    Assert(MergeChannelConfigUpdate(stored, Obj({{"app_password", "new-password"}}))["app_password"]
               .asString() == "new-password",
           "(f) a new secret value replaces the stored one");

    // #361: the calls lane's relay secrets follow the same rule. The admin
    // GET masks them, so a client that reads a channel and writes it back
    // sends the mask: that has to mean "unchanged", never become the value.
    Assert(IsMaskedChannelSecret("turn_password") && IsMaskedChannelSecret("internal_secret"),
           "(j) #361: the relay secrets are masked-channel secrets");
    Assert(!IsMaskedChannelSecret("turn_user"),
           "(k) #361: turn_user is an identifier, not a secret");
    {
        const Json::Value relay = Obj({
            {"turn_server", "turn.example.test"},
            {"turn_user", "tuser"},
            {"turn_password", "stored-turn-password"},
            {"internal_secret", "stored-internal-secret"},
        });
        Assert(MergeChannelConfigUpdate(relay, Obj({{"turn_password", "***"}}))["turn_password"]
                   .asString() == "stored-turn-password",
               "(l) #361: an echoed mask keeps the stored TURN password");
        Assert(MergeChannelConfigUpdate(relay, Obj({{"internal_secret", "***"}}))["internal_secret"]
                   .asString() == "stored-internal-secret",
               "(m) #361: an echoed mask keeps the stored internal secret");
        Assert(MergeChannelConfigUpdate(relay, Obj({{"turn_password", ""}}))["turn_password"]
                   .asString() == "stored-turn-password",
               "(n) #361: a blank TURN password keeps the stored one");
        Assert(MergeChannelConfigUpdate(relay, Obj({{"turn_password", "new-turn-password"}}))["turn_password"]
                   .asString() == "new-turn-password",
               "(o) #361: a new TURN password replaces the stored one");
    }

    // app_token (the Slack app-level token) and the Bluesky session tokens
    // access_jwt and refresh_jwt. The credential scrub vaults all three and
    // the load-time merge-back returns them to the channel config in clear,
    // so the admin GET has to mask them, and an echoed mask has to mean
    // "unchanged" here as it does for every other secret.
    Assert(IsMaskedChannelSecret("app_token") && IsMaskedChannelSecret("access_jwt")
               && IsMaskedChannelSecret("refresh_jwt"),
           "(w) app_token and both Bluesky session tokens are masked-channel secrets");
    Assert(!IsMaskedChannelSecret("bot_user_id") && !IsMaskedChannelSecret("handle"),
           "(x) the identifiers these adapters read beside them are not secrets");
    {
        const Json::Value sessions = Obj({
            {"handle", "test.invalid"},
            {"app_token", "stored-app-token"},
            {"access_jwt", "stored-access-jwt"},
            {"refresh_jwt", "stored-refresh-jwt"},
        });
        Assert(MergeChannelConfigUpdate(sessions, Obj({{"app_token", "***"}}))["app_token"]
                   .asString() == "stored-app-token",
               "(y) an echoed mask keeps the stored app token");
        Assert(MergeChannelConfigUpdate(sessions, Obj({{"access_jwt", "***"}}))["access_jwt"]
                   .asString() == "stored-access-jwt",
               "(z) an echoed mask keeps the stored access JWT");
        Assert(MergeChannelConfigUpdate(sessions, Obj({{"refresh_jwt", ""}}))["refresh_jwt"]
                   .asString() == "stored-refresh-jwt",
               "(aa) a blank refresh JWT keeps the stored one");
        Assert(MergeChannelConfigUpdate(sessions, Obj({{"access_jwt", "new-access-jwt"}}))
                   ["access_jwt"].asString() == "new-access-jwt",
               "(bb) a new access JWT replaces the stored one");
    }

    // The blank secret a form sends for a channel that never had one stays
    // blank, as the route did before #367.
    const Json::Value bare = Obj({{"server_url", "https://cloud.example.test"}});
    const Json::Value g = MergeChannelConfigUpdate(bare, Obj({{"app_password", ""}}));
    Assert(g.isMember("app_password") && g["app_password"].asString().empty(),
           "(g) a blank secret with nothing stored stays blank");

    // null removes a key.
    const Json::Value h = MergeChannelConfigUpdate(stored, Obj({{"notify_calls", null}}));
    Assert(!h.isMember("notify_calls"), "(h) null removes a stored key");
    Assert(h["app_password"].asString() == "stored-password" && h.isMember("watch_tokens"),
           "(i) removing one key leaves the others");
    Assert(!MergeChannelConfigUpdate(stored, Obj({{"stt_url", null}})).isMember("stt_url"),
           "(j) null for a key that is not stored is a no-op");
    Assert(!MergeChannelConfigUpdate(stored, Obj({{"app_password", null}})).isMember("app_password"),
           "(k) null removes a secret too");

    // Neither argument is changed; odd shapes give an object.
    Json::Value storedCopy = stored;
    Json::Value requestCopy = Obj({{"server_url", "x"}, {"notify_calls", null}});
    const Json::Value n = MergeChannelConfigUpdate(storedCopy, requestCopy);
    Assert(storedCopy == stored, "(l) the stored config is not changed");
    Assert(requestCopy.isMember("notify_calls") && requestCopy["notify_calls"].isNull(),
           "(m) the request is not changed");
    Assert(n["server_url"].asString() == "x" && !n.isMember("notify_calls"),
           "(n) the merge result carries the change and the removal");
    const Json::Value notObject("text");
    Assert(MergeChannelConfigUpdate(stored, notObject) == stored,
           "(o) a request that is not an object leaves the stored config as it was");
    Assert(MergeChannelConfigUpdate(notObject, Obj({})).isObject(),
           "(p) a stored config that is not an object yields an object");

    // A nested object is replaced as a whole, not merged.
    Json::Value nestedOld(Json::objectValue);
    nestedOld["enabled"] = true;
    nestedOld["max_delay_ms"] = 60000;
    Json::Value nestedNew(Json::objectValue);
    nestedNew["enabled"] = false;
    const Json::Value q = MergeChannelConfigUpdate(Obj({{"reconnect", nestedOld}}),
                                                   Obj({{"reconnect", nestedNew}}));
    Assert(q["reconnect"] == nestedNew, "(q) a nested object is replaced as a whole");

    // The form's save on a Talk channel: no password in the request, a key
    // set through the API left out, one field cleared.
    const Json::Value r = MergeChannelConfigUpdate(
        stored, Obj({{"server_url", "https://cloud.example.test"},
                     {"username", "agent"},
                     {"app_password", ""},
                     {"watch_tokens", null}}));
    Assert(r["app_password"].asString() == "stored-password"
               && r["notify_calls"].asString() == "true",
           "(r) a form-shaped save keeps the secret and the key set through the API");
    Assert(!r.isMember("watch_tokens"), "(s) a cleared field is removed");

    // Create: a null member is "not set".
    const Json::Value t = WithoutNullMembers(
        Obj({{"server_url", "https://cloud.example.test"}, {"notify_calls", null}}));
    Assert(!t.isMember("notify_calls")
               && t["server_url"].asString() == "https://cloud.example.test",
           "(t) a null member is not stored on create");
    Assert(WithoutNullMembers(stored) == stored,
           "(u) a config without null members is unchanged");
    Assert(WithoutNullMembers(notObject) == notObject,
           "(v) a config that is not an object is returned as it was");
    std::cerr << " done\n";
}

// ============================================================================
// Main
// ============================================================================
int main() {
    std::cerr << "ChannelHelpers tests:\n";

    TestPassthrough();
    TestExactLimit();
    TestParagraphBoundary();
    TestHardCutUnbroken();
    TestFenceSpanningChunks();
    TestPrefersBreakBeforeFence();
    TestFenceStateAcrossChunks();
    TestAcceptanceFiveKDiscord();
    TestSmallLimitFloor();
    TestUnterminatedFenceFinalChunk();

    TestParseIso8601Utc();
    TestEmailKeyFromMessage();
    TestCompareEmailKeys();
    TestEmailCursorAllows();
    TestEncodeDecodeEmailCursor();
    TestIsOwnEmail();
    TestWalkEmailListing();
    TestFindNewestEmail();
    TestMergeChannelConfigUpdate();

    std::cerr << "\n";
    if (g_failures > 0) {
        std::cerr << "FAILED: " << g_failures << " assertion(s)\n";
        return 1;
    }
    std::cerr << "All ChannelHelpers tests passed!\n";
    return 0;
}
