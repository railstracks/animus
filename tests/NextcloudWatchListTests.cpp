// NextcloudWatchListTests — #370 offline unit gates for the Talk room
// watch list (`watch_tokens`). The poll loop reads the list through one
// pure seam, NextcloudAdapter::ParseWatchTokens, because the loop itself
// has no message-injection seam (DetectVoiceNote pattern). These tests
// gate the parse. That the loop uses it is visible in the diff, not here.
//
// One setting, two stored shapes, which must mean the same thing:
//   - a JSON array of room tokens, the natural shape for an API client;
//   - that array encoded as a string, the shape the admin form writes.
// Before this change only the string shape was read, and a value that
// parsed to nothing meant "every room" without a trace.
//
// Cases:
//   (a) both shapes give the same tokens, in stored order, no fault
//   (b) not set (an absent key, null): no tokens and no fault, which means
//       "every room", as before. A value that is neither a string nor an
//       array: no tokens and a fault.
//   (c) the string shape, row by row. A clean list reads as itself. A
//       broken one reads as the poll loop read it before this change —
//       the same rooms, never "every room" where it used to restrict —
//       and is reported. A value that is not a list reads as no tokens,
//       and is reported.
//   (d) a list that is partly unreadable: the string members are kept and
//       the rest is reported
//   (e) the fault text never carries the stored value

#include "animus_kernel/ChannelAdapters.h"

#include <json/json.h>

#include <initializer_list>
#include <iostream>
#include <string>
#include <vector>

using animus::kernel::NextcloudAdapter;
using WT = NextcloudAdapter::WatchTokens;

namespace {
int failures = 0;

void check(bool ok, const std::string& what) {
    std::cout << (ok ? "[ok] " : "[FAIL] ") << what << "\n";
    if (!ok) ++failures;
}

// A channel config that carries the given value under `watch_tokens`.
Json::Value ConfigWith(const Json::Value& watchTokens) {
    Json::Value config(Json::objectValue);
    config["server_url"] = "https://cloud.example";
    config["watch_tokens"] = watchTokens;
    return config;
}

WT Parse(const Json::Value& watchTokens) {
    return NextcloudAdapter::ParseWatchTokens(ConfigWith(watchTokens));
}

bool Is(const std::vector<std::string>& got,
        std::initializer_list<std::string> want) {
    return got == std::vector<std::string>(want);
}

// The string shape of a list: the same serialization the admin form does
// with JSON.stringify.
std::string AsString(const Json::Value& list) {
    Json::StreamWriterBuilder builder;
    builder["indentation"] = "";
    return Json::writeString(builder, list);
}

std::string Show(const std::vector<std::string>& tokens) {
    if (tokens.empty()) return "none";
    std::string out;
    for (const auto& t : tokens) {
        if (!out.empty()) out += ", ";
        out += t;
    }
    return out;
}
} // namespace

int main() {
    // --- (a) both shapes give the same tokens, in stored order, no fault
    {
        Json::Value list(Json::arrayValue);
        list.append("room-a");
        list.append("room-b");

        const WT fromArray = Parse(list);
        const WT fromString = Parse(Json::Value(AsString(list)));

        check(Is(fromArray.tokens, {"room-a", "room-b"}),
              "(a) an array gives its tokens, in stored order");
        check(fromArray.problem.empty(), "(a) an array reports no fault");
        check(Is(fromString.tokens, {"room-a", "room-b"}),
              "(a) the string shape gives the same tokens");
        check(fromString.problem.empty(),
              "(a) the string shape reports no fault");
        check(fromArray.tokens == fromString.tokens,
              "(a) both shapes parse to the same list");
    }

    // --- (b) not set -> no tokens and no fault; not a string and not an
    //     array -> no tokens and a fault
    {
        Json::Value absent(Json::objectValue);
        absent["server_url"] = "https://cloud.example";
        const WT a = NextcloudAdapter::ParseWatchTokens(absent);
        check(a.tokens.empty() && a.problem.empty(),
              "(b) an absent key: no tokens, no fault");

        const WT n = Parse(Json::nullValue);
        check(n.tokens.empty() && n.problem.empty(),
              "(b) null: no tokens, no fault");

        Json::Value object(Json::objectValue);
        object["room-a"] = 1;
        const Json::Value kValue[] = {Json::Value(5), Json::Value(true), object};
        const char* kLabel[] = {"a number", "true", "an object"};
        for (int i = 0; i < 3; ++i) {
            const WT r = Parse(kValue[i]);
            check(r.tokens.empty() && !r.problem.empty(),
                  std::string("(b) ") + kLabel[i] +
                      " as the value: no tokens, a fault");
        }
    }

    // --- (c) the string shape, row by row
    //
    // "tokens" is what the row must read as; "fault" says whether the row
    // must be reported. The rows that are cut short keep the rooms that
    // were complete, which is what the poll loop read for them before
    // this change.
    struct Row {
        const char* text;
        std::vector<std::string> tokens;
        bool fault;
    };
    const Row kRows[] = {
        {"", {}, false},
        {"   ", {}, false},
        {"[]", {}, false},
        {"  [ ]  ", {}, false},
        {"[\"room-a\",\"room-b\"]", {"room-a", "room-b"}, false},
        {"  [\"room-a\"]  ", {"room-a"}, false},
        {"[\"room-a\"] tail", {"room-a"}, true},
        {"[\"room-a\"", {"room-a"}, true},
        {"[\"room-a\",", {"room-a"}, true},
        {"[\"room-a\",\"room-b", {"room-a"}, true},
        {"[\"room-a", {}, true},
        {"[", {}, true},
        {"room-a", {}, true},
        {"room-a,room-b", {}, true},
        {"\"room-a\"", {}, true},
        {"{\"room-a\":1}", {}, true},
        {"[[\"room-a\"]]", {}, true},
    };
    {
        int row = 0;
        for (const Row& r : kRows) {
            ++row;
            const std::string tag =
                "(c) row " + std::to_string(row) + ", \"" + r.text + "\"";
            const WT got = Parse(Json::Value(r.text));
            check(got.tokens == r.tokens, tag + ": tokens are " + Show(r.tokens));
            check(r.fault ? !got.problem.empty() : got.problem.empty(),
                  tag + (r.fault ? ": a fault is reported" : ": no fault"));
        }
        check(row == 17, "(c) the table has 17 rows");
    }

    // --- (d) a list that is partly unreadable: the string members are
    //     kept and the rest is reported
    {
        Json::Value list(Json::arrayValue);
        list.append("room-a");
        list.append(7);
        list.append("room-b");
        list.append(Json::nullValue);

        const WT r = Parse(list);
        check(Is(r.tokens, {"room-a", "room-b"}),
              "(d) the string members are kept, in order");
        check(!r.problem.empty(),
              "(d) a member that is not a string is reported");
        check(r.problem.find("2") != std::string::npos,
              "(d) the fault says how many members were ignored");

        const WT viaString = Parse(Json::Value(AsString(list)));
        check(viaString.tokens == r.tokens && viaString.problem == r.problem,
              "(d) the same list in the string shape reads the same way");

        Json::Value none(Json::arrayValue);
        none.append(7);
        const WT z = Parse(none);
        check(z.tokens.empty() && !z.problem.empty(),
              "(d) a list with no string member: no tokens, a fault");
    }

    // --- (e) the fault text never carries the stored value
    {
        const WT r = Parse(Json::Value("room-x,room-y"));
        check(!r.problem.empty() &&
                  r.problem.find("room-x") == std::string::npos &&
                  r.problem.find("room-y") == std::string::npos,
              "(e) a value that is not a list: the fault does not carry it");

        const WT s = Parse(Json::Value("[\"room-x\"] tail"));
        check(Is(s.tokens, {"room-x"}) && !s.problem.empty() &&
                  s.problem.find("room-x") == std::string::npos,
              "(e) a list followed by other text: the fault does not carry "
              "the stored value, and the room is kept");
    }

    if (failures > 0) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "All NextcloudWatchListTests checks passed\n";
    return 0;
}
