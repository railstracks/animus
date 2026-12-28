// IrcInterfaceTests — unit tests for IRC text normalization (#204).
//
// The incident: a /me message carries raw CTCP \001 bytes on the wire
// ("\001ACTION ...\001"); ingesting them verbatim poisons the session
// transcript — every later LLM call fails with HTTP 400 because raw
// control bytes are illegal in JSON strings. The agent goes silent:
// restart-proof, channel-restart-proof, invisible from the channel side.
//
// These tests pin the fix at every layer:
//   - NormalizeIncomingText: CTCP + mIRC formatting → safe markdown-ish
//     text; non-ACTION CTCP dropped entirely
//   - HandleLine end-to-end: what actually reaches the message callback
//   - MarkdownToIrcFormat / ActionFrame / SendAction: outbound surface
//
// #420, a split character:
//   - SplitForWire: the pieces SendPrivmsg and SendAction put on the wire
//     end on a UTF-8 character boundary (a bare byte-count cut sent one
//     PRIVMSG ending in a lead byte and the next starting with its
//     continuation bytes; the receiving agent stored both halves and every
//     later model request from that session failed with HTTP 400)
//   - NormalizeIncomingText and HandleLine: text that arrives ill-formed is
//     repaired (U+FFFD) before it can reach a session turn
//   - BuildPartCommand: the reason is cut on a character boundary too
//   - A loopback IRC server: what actually goes on the wire

#include "animus_kernel/interfaces/IrcInterface.h"

#include <algorithm>
#include <chrono>
#include <initializer_list>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace animus::kernel;

namespace {

int g_failures = 0;

void Assert(bool condition, const std::string& msg) {
    if (!condition) {
        std::cerr << "  ASSERT FAILED: " << msg << "\n";
        g_failures++;
    }
}

bool Dropped(const std::optional<std::string>& o) { return !o.has_value(); }

// ---------------------------------------------------------------------------
// NormalizeIncomingText — CTCP
// ---------------------------------------------------------------------------

void TestNormalizeAction() {
    const auto r = IrcInterfaceRuntime::NormalizeIncomingText(
        "\001ACTION rubs his hands as he considers his approach\001");
    Assert(r.has_value(), "ACTION should be kept");
    if (r) {
        Assert(*r == "* rubs his hands as he considers his approach",
               "ACTION renders as '* text', got: " + *r);
    }
    const auto empty = IrcInterfaceRuntime::NormalizeIncomingText("\001ACTION\001");
    Assert(Dropped(empty), "bare ACTION with no text carries nothing — dropped");
}

void TestNormalizeCtcpDropped() {
    Assert(Dropped(IrcInterfaceRuntime::NormalizeIncomingText("\001VERSION\001")),
           "VERSION probe dropped");
    Assert(Dropped(IrcInterfaceRuntime::NormalizeIncomingText("\001PING 1234567890\001")),
           "PING probe dropped");
    Assert(Dropped(IrcInterfaceRuntime::NormalizeIncomingText("\001DCC SEND evil.exe 2130706433 1024\001")),
           "DCC dropped (safety: never surface file-transfer probes)");
    Assert(Dropped(IrcInterfaceRuntime::NormalizeIncomingText("\001CLIENTINFO\001")),
           "CLIENTINFO dropped");
    Assert(Dropped(IrcInterfaceRuntime::NormalizeIncomingText("\001FINGER\001")),
           "FINGER dropped");
    Assert(Dropped(IrcInterfaceRuntime::NormalizeIncomingText("\001TIME\001")),
           "TIME dropped");
}

// ---------------------------------------------------------------------------
// NormalizeIncomingText — mIRC formatting codes → markdown
// ---------------------------------------------------------------------------

void TestNormalizeFormatting() {
    Assert(IrcInterfaceRuntime::NormalizeIncomingText("\002bold\002 plain") ==
               "**bold** plain",
           "bold toggle -> ** pairs");
    Assert(IrcInterfaceRuntime::NormalizeIncomingText("\035ital\035") == "*ital*",
           "italic toggle -> * pairs");
    Assert(IrcInterfaceRuntime::NormalizeIncomingText("\037under\037") == "__under__",
           "underline toggle -> __ pairs");
    Assert(IrcInterfaceRuntime::NormalizeIncomingText("\0034,5red\003 plain") ==
               "red plain",
           "color code with fg,bg params stripped");
    Assert(IrcInterfaceRuntime::NormalizeIncomingText("\00312blue") == "blue",
           "color code with fg param stripped");
    Assert(IrcInterfaceRuntime::NormalizeIncomingText("\003no-digits") == "no-digits",
           "bare color code stripped");
    Assert(IrcInterfaceRuntime::NormalizeIncomingText("\002bold\017 rest") ==
               "**bold** rest",
           "reset (0x0F) closes open toggles");
    Assert(IrcInterfaceRuntime::NormalizeIncomingText("a\026b\007c") == "abc",
           "reverse + beep stripped");
    Assert(IrcInterfaceRuntime::NormalizeIncomingText(
               "\002bold\002 and \035ital\035 and \037under\037") ==
               "**bold** and *ital* and __under__",
           "mixed formatting");
}

// ---------------------------------------------------------------------------
// NormalizeIncomingText — control-byte sweep
// ---------------------------------------------------------------------------

void TestNormalizeControlSweep() {
    Assert(IrcInterfaceRuntime::NormalizeIncomingText("a\001b") == "ab",
           "stray \\001 mid-text stripped");
    Assert(IrcInterfaceRuntime::NormalizeIncomingText("plain text") == "plain text",
           "plain text unchanged");
    Assert(IrcInterfaceRuntime::NormalizeIncomingText("multi\nline") == "multi\nline",
           "newline preserved");
    Assert(IrcInterfaceRuntime::NormalizeIncomingText("tab\tkept") == "tab\tkept",
           "tab preserved");
    Assert(IrcInterfaceRuntime::NormalizeIncomingText("del\177char") == "delchar",
           "0x7F DEL stripped");
}

// ---------------------------------------------------------------------------
// HandleLine — end to end (what reaches the message callback)
// ---------------------------------------------------------------------------

std::vector<std::string> g_dispatched;

IrcInterfaceRuntime::Config TestConfig() {
    IrcInterfaceRuntime::Config cfg;
    cfg.host = "irc.invalid";
    cfg.nick = "testbot";
    return cfg;
}

void TestHandleLineEndToEnd() {
    g_dispatched.clear();
    IrcInterfaceRuntime rt(
        "test", TestConfig(),
        [](const std::string& nick, const std::string& target,
           const std::string& message, bool /*isNotice*/) {
            g_dispatched.push_back(nick + "|" + target + "|" + message);
        },
        nullptr);
    bool joined = false;

    rt.HandleLine(
        ":aprile!user@host PRIVMSG #st_test :\001ACTION rubs his hands\001",
        &joined);
    Assert(g_dispatched.size() == 1, "ACTION dispatches exactly once");
    if (g_dispatched.size() == 1) {
        Assert(g_dispatched[0] == "aprile|#st_test|* rubs his hands",
               "callback receives normalized action, got: " + g_dispatched[0]);
    }

    rt.HandleLine(":aprile!user@host PRIVMSG #st_test :\002bold\002 move", &joined);
    Assert(g_dispatched.size() == 2, "formatted message dispatches");
    if (g_dispatched.size() == 2) {
        Assert(g_dispatched[1] == "aprile|#st_test|**bold** move",
               "callback receives markdown, got: " + g_dispatched[1]);
    }

    rt.HandleLine(":aprile!user@host PRIVMSG #st_test :\001VERSION\001", &joined);
    Assert(g_dispatched.size() == 2, "CTCP VERSION probe never dispatched");

    rt.HandleLine(":aprile!user@host PRIVMSG testbot :hello there", &joined);
    Assert(g_dispatched.size() == 3, "plain DM dispatches");
    if (g_dispatched.size() == 3) {
        Assert(g_dispatched[2] == "aprile|testbot|hello there",
               "plain text unchanged end to end");
    }
}

// ---------------------------------------------------------------------------
// MarkdownToIrcFormat — outbound markdown → IRC formatting codes
// ---------------------------------------------------------------------------

void TestMarkdownToIrc() {
    Assert(IrcInterfaceRuntime::MarkdownToIrcFormat("**bold**") == "\002bold\002",
           "** -> 0x02 pair");
    Assert(IrcInterfaceRuntime::MarkdownToIrcFormat("__under__") == "\037under\037",
           "__ -> 0x1F pair");
    Assert(IrcInterfaceRuntime::MarkdownToIrcFormat("*ital*") == "\035ital\035",
           "* -> 0x1D pair");
    Assert(IrcInterfaceRuntime::MarkdownToIrcFormat("_ital_") == "\035ital\035",
           "_ -> 0x1D pair (word-bounded)");
    Assert(IrcInterfaceRuntime::MarkdownToIrcFormat("* item\n* item2") ==
               "* item\n* item2",
           "markdown bullets are NOT italic markers");
    Assert(IrcInterfaceRuntime::MarkdownToIrcFormat("snake_case_word") ==
               "snake_case_word",
           "snake_case is not emphasis");
    Assert(IrcInterfaceRuntime::MarkdownToIrcFormat("**a** and **b**") ==
               "\002a\002 and \002b\002",
           "multiple bold pairs");
    Assert(IrcInterfaceRuntime::MarkdownToIrcFormat("plain text") == "plain text",
           "plain text unchanged");
    Assert(IrcInterfaceRuntime::MarkdownToIrcFormat("a ** b") == "a ** b",
           "unpaired ** untouched");
    Assert(IrcInterfaceRuntime::MarkdownToIrcFormat("2 ** 3 ** 4") == "2 ** 3 ** 4",
           "math-style double asterisks untouched");
    // Already-IRC text passes through: no markdown pairs to convert.
    Assert(IrcInterfaceRuntime::MarkdownToIrcFormat("\002bold\002") == "\002bold\002",
           "raw IRC codes pass through unchanged");
}

// ---------------------------------------------------------------------------
// ActionFrame + SendAction
// ---------------------------------------------------------------------------

void TestActionFrame() {
    Assert(IrcInterfaceRuntime::ActionFrame("waves") == "\001ACTION waves\001",
           "action frame wraps text in CTCP ACTION");
    Assert(IrcInterfaceRuntime::ActionFrame("") == "\001ACTION \001",
           "empty action still frames (caller validates)");
}

void TestSendActionNoSocket() {
    IrcInterfaceRuntime rt(
        "test", TestConfig(),
        [](const std::string&, const std::string&, const std::string&, bool) {},
        nullptr);
    Assert(!rt.SendAction("#st_test", "waves"),
           "SendAction without a connection returns false (no crash)");
    Assert(!rt.SendAction("", "waves"), "SendAction with empty target false");
    Assert(!rt.SendAction("#st_test", ""), "SendAction with empty message false");
}


// ============================================================================
// #205: JOIN/PART wire commands — encoding + injection validation
// ============================================================================
void TestJoinPartBuild() {
    // Valid joins
    Assert(IrcInterfaceRuntime::BuildJoinCommand("#test") == "JOIN #test",
           "join: plain channel");
    Assert(IrcInterfaceRuntime::BuildJoinCommand("#test", "secret") == "JOIN #test secret",
           "join: keyed channel");
    Assert(IrcInterfaceRuntime::BuildJoinCommand("#test", "") == "JOIN #test",
           "join: empty key omitted");
    Assert(IrcInterfaceRuntime::BuildJoinCommand("&under") == "JOIN &under",
           "join: & prefix is a valid channel");

    // Injection + shape rejection (octal escapes: \001 consumes 3 digits max,
    // never swallows the following char — the #204 hex lesson)
    Assert(!IrcInterfaceRuntime::BuildJoinCommand("#foo\r\nQUIT", "").has_value(),
           "join: CRLF injection rejected");
    Assert(!IrcInterfaceRuntime::BuildJoinCommand("foo", "").has_value(),
           "join: missing channel prefix rejected");
    Assert(!IrcInterfaceRuntime::BuildJoinCommand("#foo bar", "").has_value(),
           "join: space in channel rejected");
    Assert(!IrcInterfaceRuntime::BuildJoinCommand("", "").has_value(),
           "join: empty channel rejected");
    Assert(!IrcInterfaceRuntime::BuildJoinCommand("#a\001b", "").has_value(),
           "join: control byte in channel rejected");
    Assert(!IrcInterfaceRuntime::BuildJoinCommand("#test", "k\001").has_value(),
           "join: control byte in key rejected");

    // Valid parts
    Assert(IrcInterfaceRuntime::BuildPartCommand("#test") == "PART #test",
           "part: no reason omits trailing colon");
    Assert(IrcInterfaceRuntime::BuildPartCommand("#test", "bye all") == "PART #test :bye all",
           "part: reason after colon");
    // CRLF in reason is neutralized to spaces (never a second wire command);
    // \r\n adjacent -> two replacements -> two spaces (SendAction behavior)
    Assert(IrcInterfaceRuntime::BuildPartCommand("#t", "bye\r\nQUIT :x")
               == "PART #t :bye  QUIT :x",
           "part: CRLF in reason becomes spaces");
    Assert(!IrcInterfaceRuntime::BuildPartCommand("foo", "").has_value(),
           "part: missing prefix rejected");

    // Reason length capped under the 512-byte wire limit
    const std::string longReason(500, 'a');
    const auto capped = IrcInterfaceRuntime::BuildPartCommand("#t", longReason);
    Assert(capped.has_value() && capped->size() <= 512,
           "part: long reason capped under wire limit");
}

void TestJoinPartNoSocket() {
    IrcInterfaceRuntime rt(
        "test", TestConfig(),
        [](const std::string&, const std::string&, const std::string&, bool) {},
        nullptr);
    Assert(!rt.Join("#st_test"),
           "Join without a connection returns false (no crash)");
    Assert(!rt.Part("#st_test"),
           "Part without a connection returns false (no crash)");
    Assert(!rt.Join("bad"), "Join with invalid channel returns false");
}

// ---------------------------------------------------------------------------
// #420: a split character
// ---------------------------------------------------------------------------

// Raw bytes with no escape sequences to get wrong.
std::string Bytes(std::initializer_list<unsigned char> list) {
    std::string out;
    for (unsigned char b : list) out += static_cast<char>(b);
    return out;
}

std::string Hex(const std::string& s) {
    static const char* digits = "0123456789ABCDEF";
    std::string out;
    for (unsigned char b : s) {
        if (!out.empty()) out += ' ';
        out += digits[b >> 4];
        out += digits[b & 0x0F];
    }
    return out;
}

// Independent of the code under test.
bool IsValidUtf8(const std::string& s) {
    const unsigned char* p = reinterpret_cast<const unsigned char*>(s.data());
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = p[i];
        if (c < 0x80) {
            i += 1;
            continue;
        }
        std::size_t len;
        unsigned int cp;
        if ((c & 0xE0) == 0xC0) {
            len = 2;
            cp = c & 0x1F;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
            cp = c & 0x0F;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
            cp = c & 0x07;
        } else {
            return false;
        }
        if (i + len > s.size()) return false;
        for (std::size_t k = 1; k < len; ++k) {
            if ((p[i + k] & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (p[i + k] & 0x3F);
        }
        if (len == 2 && cp < 0x80) return false;
        if (len == 3 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) return false;
        if (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)) return false;
        i += len;
    }
    return true;
}

const std::string kEmDash = Bytes({0xE2, 0x80, 0x94});      // U+2014, three bytes
const std::string kEmoji = Bytes({0xF0, 0x9F, 0x98, 0x80});  // U+1F600, four bytes
const std::string kReplacement = Bytes({0xEF, 0xBF, 0xBD});  // U+FFFD

std::string Sizes(const std::vector<std::string>& pieces) {
    std::string out;
    for (const std::string& piece : pieces) {
        if (!out.empty()) out += ",";
        out += std::to_string(piece.size());
    }
    return out;
}

// The reply that caused the incident, in shape: 1,643 bytes, and the em dash
// sits at bytes 1139 to 1141, so the third 380-byte cut falls inside it.
std::string IncidentBody() {
    return std::string(1139, 'a') + kEmDash + std::string(501, 'b');
}

// --- SplitForWire ---

void TestSplitForWire() {

    Assert(IrcInterfaceRuntime::SplitForWire("").empty(), "split: an empty body gives no pieces");
    Assert(Sizes(IrcInterfaceRuntime::SplitForWire(std::string(900, 'a'))) == "380,380,140",
           "split: 900 ASCII bytes at 380, got " + Sizes(IrcInterfaceRuntime::SplitForWire(std::string(900, 'a'))));
    Assert(Sizes(IrcInterfaceRuntime::SplitForWire(std::string(380, 'a'))) == "380", "split: exactly one limit");
    Assert(Sizes(IrcInterfaceRuntime::SplitForWire(std::string(381, 'a'))) == "380,1", "split: one byte over");

    Assert(Sizes(IrcInterfaceRuntime::SplitForWire(std::string(379, 'a') + kEmDash + "b")) == "379,4",
           "split: a three-byte character straddling the cut moves whole to the next piece, got " +
               Sizes(IrcInterfaceRuntime::SplitForWire(std::string(379, 'a') + kEmDash + "b")));
    Assert(Sizes(IrcInterfaceRuntime::SplitForWire(std::string(380, 'a') + kEmDash)) == "380,3",
           "split: a cut that is already on a boundary stays");
    Assert(Sizes(IrcInterfaceRuntime::SplitForWire(std::string(377, 'a') + kEmoji + "cd")) == "377,6",
           "split: three bytes of a four-byte character before the cut: backs up three, got " +
               Sizes(IrcInterfaceRuntime::SplitForWire(std::string(377, 'a') + kEmoji + "cd")));

    // The incident's layout.
    const std::string body = IncidentBody();
    Assert(body.size() == 1643, "incident: the sample is 1,643 bytes");
    const std::vector<std::string> pieces = IrcInterfaceRuntime::SplitForWire(body);
    Assert(Sizes(pieces) == "380,380,379,380,124",
           "incident: five pieces, the third one byte shorter, got " + Sizes(pieces));
    Assert(pieces.size() == 5 && pieces[2] == std::string(379, 'a'),
           "incident: the third piece ends before the em dash");
    Assert(pieces.size() == 5 && pieces[3] == kEmDash + std::string(377, 'b'),
           "incident: the fourth piece starts with the whole em dash");
    std::string joined;
    for (const std::string& piece : pieces) {
        Assert(IsValidUtf8(piece), "incident: every piece is valid UTF-8, got " + Hex(piece));
        joined += piece;
    }
    Assert(joined == body, "incident: the pieces join back to the whole");

    // What the byte-count cut made of the same body (fixture check): the
    // third piece is not UTF-8 and ends in the lead byte.
    const std::string oldThird = body.substr(760, 380);
    Assert(!IsValidUtf8(oldThird) && static_cast<unsigned char>(oldThird.back()) == 0xE2,
           "incident: a cut at byte 1140 really does split the character");

    // Input that is already ill-formed at the cut: the cut stays at the
    // limit and the walk still ends.
    const std::string damaged = "ab" + Bytes({0x80, 0x80, 0x80, 0x80}) + "cd";
    Assert(Sizes(IrcInterfaceRuntime::SplitForWire(damaged, 5)) == "5,3",
           "split: ill-formed bytes at the cut: the cut stays at the limit, got " +
               Sizes(IrcInterfaceRuntime::SplitForWire(damaged, 5)));
    Assert(Sizes(IrcInterfaceRuntime::SplitForWire(kEmoji, 1)) == "1,1,1,1",
           "split: a limit below four bytes still advances one byte at a time, got " +
               Sizes(IrcInterfaceRuntime::SplitForWire(kEmoji, 1)));
}

// --- NormalizeIncomingText: repair ---

void TestNormalizeRepairsUtf8() {
    const std::string eAcute = Bytes({0xC3, 0xA9});

    // Well-formed text passes through and nothing is counted.
    std::size_t repaired = 99;
    const auto clean = IrcInterfaceRuntime::NormalizeIncomingText(
        "caf" + eAcute + " " + kEmDash + " " + kEmoji, &repaired);
    Assert(clean && *clean == "caf" + eAcute + " " + kEmDash + " " + kEmoji && repaired == 0,
           "normalize: well-formed text unchanged, nothing counted");

    // The incident: a lead byte followed by the newline the message queue
    // put between two pieces.
    repaired = 99;
    const auto incident = IrcInterfaceRuntime::NormalizeIncomingText(
        "it " + Bytes({0xE2}) + "\n[peer]: x", &repaired);
    Assert(incident && *incident == "it " + kReplacement + "\n[peer]: x",
           "normalize: a lead byte nothing continues becomes U+FFFD, got " +
               Hex(incident ? *incident : "<dropped>"));
    Assert(repaired == 1, "normalize: one ill-formed sequence counted, got " + std::to_string(repaired));

    // The far side of the split character.
    repaired = 99;
    const auto far = IrcInterfaceRuntime::NormalizeIncomingText(
        Bytes({0x80, 0x94}) + " then more", &repaired);
    Assert(far && *far == kReplacement + kReplacement + " then more",
           "normalize: two stray continuation bytes become two U+FFFD, got " +
               Hex(far ? *far : "<dropped>"));
    Assert(repaired == 2, "normalize: two ill-formed sequences counted, got " + std::to_string(repaired));

    // The same inside a /me frame.
    repaired = 99;
    const auto action = IrcInterfaceRuntime::NormalizeIncomingText(
        "\001ACTION waves " + Bytes({0xE2}) + " at everyone\001", &repaired);
    Assert(action && *action == "* waves " + kReplacement + " at everyone",
           "normalize: repaired inside an ACTION frame, got " + Hex(action ? *action : "<dropped>"));
    Assert(repaired == 1, "normalize: one ill-formed sequence counted in the ACTION");

    // No counter given: still repaired.
    const auto bare = IrcInterfaceRuntime::NormalizeIncomingText("a" + Bytes({0xE2}) + "b");
    Assert(bare && *bare == "a" + kReplacement + "b", "normalize: repaired without a counter");
}

// --- HandleLine end to end: nick, target and text ---

void TestHandleLineRepairsUtf8() {
    g_dispatched.clear();
    IrcInterfaceRuntime rt(
        "test", TestConfig(),
        [](const std::string& nick, const std::string& target,
           const std::string& message, bool /*isNotice*/) {
            g_dispatched.push_back(nick + "|" + target + "|" + message);
        },
        nullptr);
    bool joined = false;

    std::ostringstream captured;
    std::streambuf* previous = std::cerr.rdbuf(captured.rdbuf());
    // nick: Latin-1 \xE9 read as UTF-8 (a lead byte nothing continues)
    rt.HandleLine(":caf" + Bytes({0xE9}) + "!user@host PRIVMSG #st_test :hello", &joined);
    // target
    rt.HandleLine(":peer!user@host PRIVMSG #caf" + Bytes({0xE9}) + " :hello", &joined);
    // text: the incident's shape
    rt.HandleLine(":peer!user@host PRIVMSG #st_test :it " + Bytes({0xE2}) + "[peer]: x", &joined);
    // a well-formed line after those
    rt.HandleLine(":peer!user@host PRIVMSG #st_test :caf" + Bytes({0xC3, 0xA9}) + " ok", &joined);
    // two dropped CTCPs, whose previews go to the log: the preview is the
    // first 40 bytes of the frame, and the em dash below spans bytes 39-41
    rt.HandleLine(":peer!user@host PRIVMSG #st_test :\001VERSION " + Bytes({0xE2}) + "\001", &joined);
    rt.HandleLine(":peer!user@host PRIVMSG #st_test :\001PING " + std::string(33, 'x') +
                      Bytes({0xE2, 0x80, 0x94}) + " tail\001",
                  &joined);
    std::cerr.rdbuf(previous);

    Assert(g_dispatched.size() == 4, "ingress: four messages dispatched, got " +
                                       std::to_string(g_dispatched.size()));
    if (g_dispatched.size() == 4) {
        Assert(g_dispatched[0] == "caf" + kReplacement + "|#st_test|hello",
               "ingress: the nick is repaired, got " + Hex(g_dispatched[0]));
        Assert(g_dispatched[1] == "peer|#caf" + kReplacement + "|hello",
               "ingress: the target is repaired, got " + Hex(g_dispatched[1]));
        Assert(g_dispatched[2] == "peer|#st_test|it " + kReplacement + "[peer]: x",
               "ingress: the text is repaired, got " + Hex(g_dispatched[2]));
        Assert(g_dispatched[3] == "peer|#st_test|caf" + Bytes({0xC3, 0xA9}) + " ok",
               "ingress: well-formed text is untouched, got " + Hex(g_dispatched[3]));
    }
    for (const std::string& d : g_dispatched) {
        Assert(IsValidUtf8(d), "ingress: what reaches the callback is valid UTF-8, got " + Hex(d));
    }

    // Each repair is reported, and the well-formed line reports nothing.
    const std::string log = captured.str();
    Assert(log.find("repaired ill-formed UTF-8 in the sender nick (1 ill-formed") != std::string::npos,
           "ingress: the nick repair is logged");
    Assert(log.find("repaired ill-formed UTF-8 in the target (1 ill-formed") != std::string::npos,
           "ingress: the target repair is logged");
    Assert(log.find("repaired ill-formed UTF-8 from peer to #st_test: 1 ill-formed") != std::string::npos,
           "ingress: the text repair is logged");
    std::size_t reports = 0;
    for (std::size_t at = log.find("repaired ill-formed UTF-8"); at != std::string::npos;
         at = log.find("repaired ill-formed UTF-8", at + 1)) {
        ++reports;
    }
    Assert(reports == 3, "ingress: exactly three repair reports, got " + std::to_string(reports));

    // The dropped CTCPs are not dispatched (the count above still holds) and
    // their logged previews are well-formed: repaired where the frame was
    // ill-formed, and cut before the character that crosses byte 40.
    std::vector<std::string> dropped;
    for (std::size_t at = log.find("[irc] dropped CTCP"); at != std::string::npos;
         at = log.find("[irc] dropped CTCP", at + 1)) {
        dropped.push_back(log.substr(at, log.find('\n', at) - at));
    }
    Assert(dropped.size() == 2, "ingress: two dropped CTCPs are logged, got " +
                                    std::to_string(dropped.size()));
    if (dropped.size() == 2) {
        // The preview is the frame's first bytes as they came, closing byte included.
        Assert(dropped[0] == "[irc] dropped CTCP from peer: \001VERSION " + kReplacement + "\001",
               "ingress: a dropped CTCP's preview is repaired, got " + Hex(dropped[0]));
        Assert(dropped[1] == "[irc] dropped CTCP from peer: \001PING " + std::string(33, 'x'),
               "ingress: a dropped CTCP's preview is cut on a character boundary, got " +
                   Hex(dropped[1]));
        Assert(IsValidUtf8(log), "ingress: the whole captured log is well-formed");
    }
}

// --- BuildPartCommand: the reason is cut on a boundary ---

void TestPartReasonKeepsCharactersWhole() {
    // The reason is capped at 300 bytes; resize(300) could leave a lead byte.
    const auto exact = IrcInterfaceRuntime::BuildPartCommand("#t", std::string(297, 'a') + kEmDash + "bcd");
    Assert(exact.has_value() && *exact == "PART #t :" + std::string(297, 'a') + kEmDash,
           "part: a character ending exactly at byte 300 is kept");
    const auto split = IrcInterfaceRuntime::BuildPartCommand("#t", std::string(299, 'a') + kEmDash + "bcd");
    Assert(split.has_value() && *split == "PART #t :" + std::string(299, 'a'),
           "part: a character straddling byte 300 is left out whole, got " +
               Hex(split ? *split : "<none>"));
    Assert(split.has_value() && IsValidUtf8(*split), "part: the command is valid UTF-8");
    Assert(static_cast<unsigned char>((std::string(299, 'a') + kEmDash).substr(0, 300).back()) == 0xE2,
           "part: fixture check, the byte-count cut really did leave the lead byte");
}

// --- The wire: a loopback IRC server ---

// A minimal IRC server on 127.0.0.1: it accepts one connection and records
// every complete line the runtime sends. It answers nothing, which is all the
// runtime needs to register (NICK, USER) and then poll for input.
class FakeIrcServer {
public:
    FakeIrcServer() = default;
    FakeIrcServer(const FakeIrcServer&) = delete;
    FakeIrcServer& operator=(const FakeIrcServer&) = delete;

    bool Start() {
        listenFd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listenFd_ < 0) return false;
        const int one = 1;
        ::setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
        address.sin_port = 0;  // any free port
        if (::bind(listenFd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) return false;
        if (::listen(listenFd_, 1) != 0) return false;
        socklen_t length = sizeof(address);
        if (::getsockname(listenFd_, reinterpret_cast<sockaddr*>(&address), &length) != 0) return false;
        port_ = ntohs(address.sin_port);
        serverThread_ = std::thread([this] { Serve(); });
        return true;
    }

    int Port() const { return port_; }

    // True once at least `count` lines have arrived (waits up to `timeoutMs`).
    bool WaitForLines(std::size_t count, int timeoutMs) {
        for (int waited = 0; waited < timeoutMs; waited += 10) {
            if (LineCount() >= count) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return LineCount() >= count;
    }

    std::vector<std::string> Lines() {
        std::lock_guard<std::mutex> lock(mutex_);
        return lines_;
    }

    // Stops the server once the runtime has closed its side: the listening
    // socket is shut down (which also ends an accept still waiting) and the
    // thread is joined.
    void Join() {
        if (listenFd_ >= 0) {
            ::shutdown(listenFd_, SHUT_RDWR);
            ::close(listenFd_);
            listenFd_ = -1;
        }
        if (serverThread_.joinable()) serverThread_.join();
    }

    ~FakeIrcServer() { Join(); }

private:
    std::size_t LineCount() {
        std::lock_guard<std::mutex> lock(mutex_);
        return lines_.size();
    }

    void Serve() {
        const int fd = ::accept(listenFd_, nullptr, nullptr);
        if (fd < 0) return;
        std::string pending;
        char buffer[4096];
        for (;;) {
            const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
            if (n <= 0) break;  // the runtime closed the connection
            pending.append(buffer, static_cast<std::size_t>(n));
            std::size_t end = 0;
            while ((end = pending.find("\r\n")) != std::string::npos) {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    lines_.push_back(pending.substr(0, end));
                }
                pending.erase(0, end + 2);
            }
        }
        ::close(fd);
    }

    int listenFd_{-1};
    int port_{0};
    std::thread serverThread_;
    std::mutex mutex_;
    std::vector<std::string> lines_;
};

void TestWirePiecesKeepCharactersWhole() {
    FakeIrcServer server;
    if (!server.Start()) {
        Assert(false, "wire: could not start the loopback IRC server");
        return;
    }
    IrcInterfaceRuntime::Config cfg = TestConfig();
    cfg.host = "127.0.0.1";
    cfg.port = server.Port();
    cfg.reconnectEnabled = false;
    IrcInterfaceRuntime rt(
        "test", cfg,
        [](const std::string&, const std::string&, const std::string&, bool) {},
        nullptr);
    rt.Start();
    // NICK and USER on the server's side mean the socket is connected.
    const bool registered = server.WaitForLines(2, 5000);

    const std::string body = IncidentBody();
    const bool privmsgSent = registered && rt.SendPrivmsg("#st_test", body);
    const bool actionSent = registered && rt.SendAction("#st_test", body);

    rt.Stop();        // closes the socket: the server's read loop ends
    server.Join();
    const std::vector<std::string> lines = server.Lines();

    Assert(registered, "wire: the runtime registered with the loopback server");
    Assert(privmsgSent, "wire: SendPrivmsg returned true");
    Assert(actionSent, "wire: SendAction returned true");
    Assert(lines.size() == 12, "wire: two registration lines and five PRIVMSG plus five ACTION "
                                 "pieces, got " + std::to_string(lines.size()) + " line(s)");

    const std::string privmsgPrefix = "PRIVMSG #st_test :";
    const std::string actionPrefix = "PRIVMSG #st_test :\001ACTION ";
    std::string joined[2];
    std::string sizes[2];
    for (std::size_t i = 0; i < lines.size() && i < 12; ++i) {
        const std::string& line = lines[i];
        if (i < 2) {
            Assert(i == 0 ? line == "NICK testbot" : line.rfind("USER animus", 0) == 0,
                   "wire: registration line " + std::to_string(i) + ", got " + line);
            continue;
        }
        const int kind = (i < 7) ? 0 : 1;  // 0: the PRIVMSG pieces, 1: the ACTION pieces
        const std::string& prefix = (kind == 0) ? privmsgPrefix : actionPrefix;
        Assert(line.size() > prefix.size() && line.compare(0, prefix.size(), prefix) == 0,
               "wire: line " + std::to_string(i) + " is a PRIVMSG to #st_test, got " + Hex(line.substr(0, 60)));
        std::string piece = line.substr(prefix.size());
        if (kind == 1) {
            Assert(!piece.empty() && piece.back() == '\001',
                   "wire: ACTION piece closes its frame");
            if (!piece.empty()) piece.pop_back();
        }
        Assert(IsValidUtf8(piece), "wire: piece " + std::to_string(i) + " is valid UTF-8, got " + Hex(piece));
        Assert(piece.size() <= 380, "wire: piece " + std::to_string(i) + " is within 380 bytes, got " +
                                       std::to_string(piece.size()));
        if (!sizes[kind].empty()) sizes[kind] += ",";
        sizes[kind] += std::to_string(piece.size());
        joined[kind] += piece;
    }
    Assert(sizes[0] == "380,380,379,380,124", "wire: PRIVMSG piece sizes, got " + sizes[0]);
    Assert(joined[0] == body, "wire: the PRIVMSG pieces join back to the message");
    Assert(sizes[1] == "380,380,379,380,124", "wire: ACTION piece sizes, got " + sizes[1]);
    Assert(joined[1] == body, "wire: the ACTION pieces join back to the message");
    Assert(lines.size() == 12 && lines[4] == privmsgPrefix + std::string(379, 'a'),
           "wire: the third PRIVMSG ends before the em dash");
    Assert(lines.size() == 12 && lines[5] == privmsgPrefix + kEmDash + std::string(377, 'b'),
           "wire: the fourth PRIVMSG starts with the whole em dash");
}

}  // namespace

// ============================================================================
// Main
// ============================================================================
int main() {
    std::cerr << "IrcInterface tests:\n";

    TestNormalizeAction();
    TestNormalizeCtcpDropped();
    TestNormalizeFormatting();
    TestNormalizeControlSweep();
    TestHandleLineEndToEnd();
    TestMarkdownToIrc();
    TestActionFrame();
    TestSendActionNoSocket();
    TestJoinPartBuild();
    TestJoinPartNoSocket();
    TestSplitForWire();
    TestNormalizeRepairsUtf8();
    TestHandleLineRepairsUtf8();
    TestPartReasonKeepsCharactersWhole();
    TestWirePiecesKeepCharactersWhole();

    std::cerr << "\n";
    if (g_failures > 0) {
        std::cerr << "FAILED: " << g_failures << " assertion(s)\n";
        return 1;
    }
    std::cerr << "All IRC interface tests passed!\n";
    return 0;
}
