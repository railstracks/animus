// #295 active mode, increment 1: the kernel can resubmit a session's history
// as is (docs/design/active-mode.md).
//
// Active mode re-runs a chain after a cooldown with no new message. Before
// this increment every session-level chain entry stored the incoming message
// as a USER turn first, so a resubmit could only be made by inventing one.
// ChainRunner::ResumeOnSession / ResumeStreamingOnSession skip that store
// and change nothing else: same assembly, same per-step system message, same
// loop, same response handling.
//
// What these tests pin down, with a provider that records every request:
//   1. A resubmit carries no new user turn: the wire is the stored turns
//      followed by the per-step system message every chain call carries.
//   2. ExecuteOnSession still stores the user turn (control, unchanged).
//   3. Two resubmits in a row send consecutive assistant turns — the shape
//      every provider used in active mode has to accept.
//   4. The loop hazard: an empty reply, or one that is thinking only, is a
//      successful chain that leaves nothing the next request can carry.
//   5. The streaming entry carries the same guarantee.
#include "animus_kernel/ChainRunner.h"
#include "animus_kernel/Session.h"
#include "animus_kernel/SessionManager.h"
#include "animus_kernel/DefaultSessionRouter.h"
#include "animus_kernel/SqliteDataStore.h"
#include "animus_kernel/SqliteSessionStore.h"
#include "animus_kernel/llm/LLMTypes.h"

#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace animus::kernel;

namespace {

int g_failures = 0;

void Assert(bool condition, const std::string& msg) {
    if (!condition) {
        std::cerr << "  ASSERT FAILED: " << msg << "\n";
        g_failures++;
    }
}

// What one chain run put on the wire: the message roles and contents, in
// order, plus the response mode it asked for.
struct Wire {
    bool stream{false};
    std::vector<std::string> roles;
    std::vector<std::string> contents;
};

// ChainRunner creates a fresh provider instance for every chain run, so the
// script and the record live outside the provider and are shared by handle.
struct Script {
    std::vector<llm::LLMMessage> replies;  // one per chain run, in order
    std::vector<Wire> wires;               // one per chain run, in order
};

class ScriptedProvider final : public llm::ILLMProvider {
public:
    explicit ScriptedProvider(std::shared_ptr<Script> script)
        : m_script(std::move(script)) {}

    llm::LLMMessage Complete(const llm::LLMRequest& request,
                             std::string* error) override {
        return Answer(request, error);
    }

    llm::LLMMessage StreamComplete(const llm::LLMRequest& request,
                                   llm::LLMTokenCallback callback,
                                   std::string* error) override {
        llm::LLMMessage reply = Answer(request, error);
        if (error && !error->empty()) {
            return reply;
        }
        if (callback && !reply.content.empty()) {
            llm::LLMToken token;
            token.content = reply.content;
            callback(token);
        }
        return reply;
    }

    std::string ProviderId() const override { return "scripted"; }
    bool IsAvailable() const override { return true; }

private:
    llm::LLMMessage Answer(const llm::LLMRequest& request, std::string* error) {
        if (m_script->wires.size() >= m_script->replies.size()) {
            if (error) *error = "scripted provider: no reply left in the script";
            return {};
        }
        Wire wire;
        wire.stream = request.stream;
        for (const auto& msg : request.messages) {
            wire.roles.push_back(msg.role);
            wire.contents.push_back(msg.content);
        }
        m_script->wires.push_back(wire);
        llm::LLMMessage reply = m_script->replies[m_script->wires.size() - 1];
        reply.role = "assistant";
        return reply;
    }

    std::shared_ptr<Script> m_script;
};

llm::LLMMessage Text(const std::string& content) {
    llm::LLMMessage msg;
    msg.role = "assistant";
    msg.content = content;
    return msg;
}

llm::LLMMessage ThinkingOnly(const std::string& thinking) {
    llm::LLMMessage msg;
    msg.role = "assistant";
    msg.thinking_content = thinking;
    return msg;
}

int g_instances = 0;

struct Fixture {
    explicit Fixture(std::vector<llm::LLMMessage> replies) {
        script = std::make_shared<Script>();
        script->replies = std::move(replies);
        namespace fs = std::filesystem;
        dbPath = fs::temp_directory_path() /
                 ("animus_295_resume_" + std::to_string(::getpid()) + "_" +
                  std::to_string(++g_instances) + ".db");
        std::error_code ec;
        fs::remove(dbPath, ec);
        dataStore = std::make_unique<SqliteDataStore>(dbPath.string());
        manager = std::make_unique<SessionManager>(
            std::make_unique<SqliteSessionStore>(dataStore.get()),
            std::make_unique<DefaultSessionRouter>());
        registry.Register("scripted", [s = script](const llm::LLMProviderConfig&) {
            return std::make_unique<ScriptedProvider>(s);
        });
        runner = std::make_unique<ChainRunner>(registry, *manager, tools, nullptr);
    }

    ~Fixture() {
        runner.reset();
        manager.reset();
        dataStore.reset();
        std::error_code ec;
        std::filesystem::remove(dbPath, ec);
    }

    // A session that already holds one exchange, a moment ago: user "hello",
    // assistant "hi there".
    SessionAccess MakeSession() {
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();
        const std::string key =
            "295:" + std::to_string(::getpid()) + ":" + std::to_string(++g_instances);
        auto session = manager->GetOrCreate(SessionKey{"test", key, ""});
        SessionAccess access(session, SessionAccessMode::ReadWrite);
        SessionTurn user;
        user.role = "user";
        user.content = "hello";
        user.unix_ms = static_cast<std::uint64_t>(now) - 2000;
        access.AddTurn(std::move(user));
        SessionTurn assistant;
        assistant.role = "assistant";
        assistant.content = "hi there";
        assistant.unix_ms = static_cast<std::uint64_t>(now) - 1000;
        access.AddTurn(std::move(assistant));
        manager->FlushSession(session->Id());
        return access;
    }

    static ExecutionRequest MakeRequest() {
        ExecutionRequest req;
        req.providerId = "scripted";
        req.model = "scripted-model";
        req.systemPrompt = "You are a test.";
        return req;
    }

    ToolRegistry tools;
    llm::LLMProviderRegistry registry;
    std::unique_ptr<SqliteDataStore> dataStore;
    std::unique_ptr<SessionManager> manager;
    std::shared_ptr<Script> script;
    std::unique_ptr<ChainRunner> runner;
    std::filesystem::path dbPath;
};

std::string Join(const std::vector<std::string>& parts) {
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out += ",";
        out += parts[i];
    }
    return out;
}

std::string Shape(const Wire& wire) { return Join(wire.roles); }

std::vector<std::string> TurnRoles(const SessionAccess& access) {
    std::vector<std::string> roles;
    for (const auto& turn : access.Turns()) roles.push_back(turn.role);
    return roles;
}

// Two wires carry the same history when every message before the per-step
// system message matches (that message carries elapsed seconds).
bool SameHistory(const Wire& a, const Wire& b) {
    if (a.roles.empty() || a.roles.size() != b.roles.size()) return false;
    for (std::size_t i = 0; i + 1 < a.roles.size(); ++i) {
        if (a.roles[i] != b.roles[i] || a.contents[i] != b.contents[i]) {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// 1. A resubmit carries the stored history and nothing else
// ---------------------------------------------------------------------------

void TestResumeSubmitsHistoryAsIs() {
    Fixture f({Text("continued")});
    SessionAccess session = f.MakeSession();
    const ExecutionRequest req = Fixture::MakeRequest();

    ChainResult r = f.runner->ResumeOnSession(session, req);

    Assert(r.success, "resume succeeds");
    Assert(r.error.empty(), "resume reports no error: " + r.error);
    Assert(r.response == "continued", "resume returns the new reply");
    Assert(f.script->wires.size() == 1, "resume makes exactly one model call");
    if (f.script->wires.size() == 1) {
        const Wire& wire = f.script->wires[0];
        Assert(!wire.stream, "non-streaming resume asks for a non-stream response");
        Assert(Shape(wire) == "system,user,assistant,system",
               "wire is system prompt, stored exchange, step context — got " +
                   Shape(wire));
        Assert(wire.contents.size() == 4 && wire.contents[1] == "hello" &&
                   wire.contents[2] == "hi there",
               "the stored turns go back unchanged");
        Assert(wire.contents.back().rfind("## STEP CONTEXT\nStep 1/", 0) == 0,
               "the per-step system message closes the request, as on every chain call");
    }
    Assert(Join(TurnRoles(session)) == "user,assistant,assistant",
           "resume stores the reply and no user turn — got " + Join(TurnRoles(session)));
    Assert(session.Turns().size() == 3 &&
               session.Turns().back().content == "continued",
           "the stored reply is the new assistant turn");
    Assert(!req.skipUserTurn, "the caller's request is not modified");
}

// ---------------------------------------------------------------------------
// 2. Control: the ordinary entry is unchanged
// ---------------------------------------------------------------------------

void TestExecuteStillStoresTheUserTurn() {
    Fixture f({Text("answered")});
    SessionAccess session = f.MakeSession();

    ChainResult r = f.runner->ExecuteOnSession(session, "next question",
                                               Fixture::MakeRequest());

    Assert(r.success && r.response == "answered", "execute succeeds");
    Assert(f.script->wires.size() == 1, "execute makes one model call");
    if (f.script->wires.size() == 1) {
        const Wire& wire = f.script->wires[0];
        Assert(Shape(wire) == "system,user,assistant,user,system",
               "execute adds the user turn before the step context — got " +
                   Shape(wire));
        Assert(wire.contents.size() == 5 && wire.contents[3] == "next question",
               "the new user message is on the wire");
    }
    Assert(Join(TurnRoles(session)) == "user,assistant,user,assistant",
           "execute stores the user turn and the reply — got " +
               Join(TurnRoles(session)));
}

// ---------------------------------------------------------------------------
// 3. Repeated resubmits send runs of assistant turns
// ---------------------------------------------------------------------------

void TestTwoResumesSendConsecutiveAssistantTurns() {
    Fixture f({Text("continued-1"), Text("continued-2")});
    SessionAccess session = f.MakeSession();
    const ExecutionRequest req = Fixture::MakeRequest();

    f.runner->ResumeOnSession(session, req);
    ChainResult second = f.runner->ResumeOnSession(session, req);

    Assert(second.success && second.response == "continued-2",
           "second resume succeeds");
    Assert(f.script->wires.size() == 2, "two resumes make two model calls");
    if (f.script->wires.size() == 2) {
        const Wire& wire = f.script->wires[1];
        Assert(Shape(wire) == "system,user,assistant,assistant,system",
               "second resume carries the first reply as a second assistant turn — got " +
                   Shape(wire));
        Assert(wire.contents.size() == 5 && wire.contents[2] == "hi there" &&
                   wire.contents[3] == "continued-1",
               "the two assistant turns are separate messages, neither merged nor reworded");
    }
    Assert(Join(TurnRoles(session)) == "user,assistant,assistant,assistant",
           "each resume stores one assistant turn — got " + Join(TurnRoles(session)));
}

// ---------------------------------------------------------------------------
// 4. The loop hazard: a successful chain can leave nothing to resubmit
// ---------------------------------------------------------------------------

void TestEmptyReplyIsSuccessThatStoresNothing() {
    Fixture f({Text(""), Text("")});
    SessionAccess session = f.MakeSession();
    const ExecutionRequest req = Fixture::MakeRequest();

    ChainResult first = f.runner->ResumeOnSession(session, req);
    ChainResult second = f.runner->ResumeOnSession(session, req);

    Assert(first.success && second.success,
           "an empty reply still ends the chain successfully");
    Assert(first.response.empty() && second.response.empty(),
           "and returns nothing");
    Assert(Join(TurnRoles(session)) == "user,assistant",
           "no reply text means no stored turn — got " + Join(TurnRoles(session)));
    Assert(f.script->wires.size() == 2 && SameHistory(f.script->wires[0],
                                                      f.script->wires[1]),
           "so the second resubmit asks the model the identical thing");
}

void TestThinkingOnlyReplyIsStoredButNotReplayed() {
    Fixture f({ThinkingOnly("weighing options"), Text("continued")});
    SessionAccess session = f.MakeSession();
    const ExecutionRequest req = Fixture::MakeRequest();

    ChainResult first = f.runner->ResumeOnSession(session, req);

    Assert(first.success, "a thinking-only reply ends the chain successfully");
    Assert(first.response.empty(), "and has nothing to show");
    Assert(Join(TurnRoles(session)) == "user,assistant,assistant",
           "but it IS stored as a turn — got " + Join(TurnRoles(session)));
    Assert(session.Turns().size() == 3 &&
               session.Turns().back().content.empty() &&
               session.Turns().back().thinking_content == "weighing options",
           "an assistant turn with thinking and no content");

    f.runner->ResumeOnSession(session, req);

    Assert(f.script->wires.size() == 2, "second resume made its model call");
    if (f.script->wires.size() == 2) {
        Assert(Shape(f.script->wires[1]) == "system,user,assistant,system",
               "the thinking-only turn is not sent, so the wire is the same as before — got " +
                   Shape(f.script->wires[1]));
    }
}

// ---------------------------------------------------------------------------
// 5. The streaming entry carries the same guarantee
// ---------------------------------------------------------------------------

void TestStreamingResumeCarriesNoUserTurn() {
    Fixture f({Text("streamed answer")});
    SessionAccess session = f.MakeSession();

    std::string streamed;
    auto onToken = [&streamed](const llm::LLMToken& token) {
        streamed += token.content;
    };
    ChainResult r = f.runner->ResumeStreamingOnSession(
        session, Fixture::MakeRequest(), onToken);

    Assert(r.success && r.response == "streamed answer",
           "streaming resume succeeds");
    Assert(streamed == "streamed answer",
           "tokens reach the caller — got \"" + streamed + "\"");
    Assert(f.script->wires.size() == 1, "streaming resume makes one model call");
    if (f.script->wires.size() == 1) {
        Assert(f.script->wires[0].stream, "streaming resume asks for a stream");
        Assert(Shape(f.script->wires[0]) == "system,user,assistant,system",
               "same wire as the non-streaming resume — got " +
                   Shape(f.script->wires[0]));
    }
    Assert(Join(TurnRoles(session)) == "user,assistant,assistant",
           "one new assistant turn, no user turn — got " + Join(TurnRoles(session)));
}

}  // namespace

int main() {
    std::cout << "[ActiveModeTests] resume entry\n";
    TestResumeSubmitsHistoryAsIs();
    TestExecuteStillStoresTheUserTurn();
    TestTwoResumesSendConsecutiveAssistantTurns();
    TestEmptyReplyIsSuccessThatStoresNothing();
    TestThinkingOnlyReplyIsStoredButNotReplayed();
    TestStreamingResumeCarriesNoUserTurn();

    if (g_failures == 0) {
        std::cout << "[ActiveModeTests] ALL PASS\n";
    } else {
        std::cout << "[ActiveModeTests] " << g_failures << " FAILURE(S)\n";
    }
    return g_failures == 0 ? 0 : 1;
}
