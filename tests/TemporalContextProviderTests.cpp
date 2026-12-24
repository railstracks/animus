// TemporalContextProviderTests - agenda description cut keeps characters whole (issue #389)
//
// The provider shortens an agenda description longer than 80 bytes to 77 bytes
// plus an ellipsis. The cut is at a byte count, so when byte 77 falls inside a
// multi-byte character the provider must back off to that character's first
// byte. Otherwise the description that reaches the system message is invalid
// UTF-8 and a strict provider rejects the whole request with HTTP 400.
//
// UTF-8 validation here is independent of the code under test.
#include "animus_kernel/context/TemporalContextProvider.h"
#include "animus_kernel/AgentStore.h"
#include "animus_kernel/AgendaStore.h"
#include "animus_kernel/Session.h"
#include "animus_kernel/SqliteDataStore.h"

#include <algorithm>
#include <cstdio>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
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

// A database path for this run only. The files are removed before the store opens the
// database and again after the test, so a leftover from an earlier run is never read as data.
std::string TempDbPath() {
    return "/tmp/animus_temporal_context_test_" + std::to_string(getpid()) + ".db";
}

void RemoveTempDb(const std::string& path) {
    for (const char* suffix : {"", "-journal", "-wal", "-shm"}) {
        std::remove((path + suffix).c_str());
    }
}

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

const std::string kEmDash = "\xE2\x80\x94";      // U+2014, 3 bytes
const std::string kEAcute = "\xC3\xA9";          // U+00E9, 2 bytes
const std::string kEmoji = "\xF0\x9F\x98\x80";   // U+1F600, 4 bytes

struct DescriptionCase {
    std::string description;
    std::string expected;  // the description as the agenda line must show it
};

// The provider asks the store for at most this many upcoming events.
const std::size_t kMaxUpcoming = 5;

int TestDescriptionCutKeepsCharactersWhole() {
    std::cerr << "  [TemporalContextProvider] agenda description cut keeps characters whole...\n";
    const std::string a74(74, 'a');
    const std::string a76(76, 'a');
    const std::string a77(77, 'a');
    const DescriptionCase cases[] = {
        {a76 + kEmDash + " tail", a76 + "..."},
        {a76 + kEAcute + " tail", a76 + "..."},
        {a76 + kEmoji + " tail", a76 + "..."},
        {a74 + kEmoji + " tail", a74 + "..."},
        {a77 + kEmDash + " tail", a77 + "..."},
        {std::string(81, 'a'), a77 + "..."},
        {a77 + kEmDash, a77 + kEmDash},  // 80 bytes: not cut
    };
    const char* labels[] = {
        "3-byte character at bytes 76-78",
        "2-byte character at bytes 76-77",
        "4-byte character at bytes 76-79",
        "4-byte character at bytes 74-77",
        "cut on a character boundary: unchanged",
        "81 ASCII bytes: unchanged",
        "80 bytes ending in a 3-byte character: not cut",
    };
    const std::size_t count = sizeof(cases) / sizeof(cases[0]);

    RemoveTempDb(TempDbPath());
    SqliteDataStore dataStore(TempDbPath());
    AgendaStore agenda(&dataStore);

    // The cases are seeded kMaxUpcoming to an agent, and each agent gets its
    // own provider run. Start times are far in the future because ListUpcoming
    // compares ISO-8601 strings against the current UTC time; distinct ones
    // keep the events in a known order.
    for (std::size_t first = 0; first < count; first += kMaxUpcoming) {
        const std::size_t n = std::min(kMaxUpcoming, count - first);
        Agent agent;
        agent.id = "agent-" + std::to_string(first);
        for (std::size_t k = 0; k < n; ++k) {
            agenda.Create(agent.id, "case-" + std::to_string(first + k),
                          "2999-01-0" + std::to_string(k + 1) + "T09:00:00Z",
                          "UTC", cases[first + k].description);
        }

        TemporalContextProvider provider(&agenda);
        auto session = std::make_shared<Session>(
            static_cast<SessionId>(1), SessionKey{"webchat", "conv-temporal-test", ""});
        auto access = std::make_shared<SessionAccess>(session, SessionAccessMode::ReadOnly);
        auto block = provider.Provide(agent, *access);
        Assert(block.has_value(), "provider returned a block");
        if (!block) continue;

        const std::string& content = block->content;
        Assert(IsValidUtf8(content), "the whole temporal block is valid UTF-8");
        Assert(content.find("Upcoming agenda events:") != std::string::npos,
               "upcoming events section present");

        for (std::size_t k = 0; k < n; ++k) {
            const std::size_t i = first + k;
            const std::string label(labels[i]);
            const std::string linePrefix = "  - 2999-01-0" + std::to_string(k + 1)
                + "T09:00:00Z: case-" + std::to_string(i);
            const std::size_t at = content.find(linePrefix);
            Assert(at != std::string::npos, label + ": the event line is present");
            if (at == std::string::npos) continue;
            const std::size_t end = content.find('\n', at);
            const std::string line = content.substr(at, end - at);
            Assert(IsValidUtf8(line), label + ": the event line is valid UTF-8");
            Assert(line == linePrefix + " \xE2\x80\x94 " + cases[i].expected,
                   label + ": the event line is the expected text");
        }
    }
    return 0;
}

} // namespace

int main() {
    TestDescriptionCutKeepsCharactersWhole();
    RemoveTempDb(TempDbPath());  // the store is closed once the test function has returned
    if (g_failures == 0) {
        std::cerr << "TemporalContextProviderTests: all assertions passed\n";
        return 0;
    }
    std::cerr << "TemporalContextProviderTests: " << g_failures << " assertion(s) failed\n";
    return 1;
}
