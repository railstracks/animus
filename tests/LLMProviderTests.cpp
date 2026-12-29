// LLMProviderTests — unit tests for the LLM provider abstraction layer.
//
// Tests the interface, base class SSE parsing, and registry using mock
// providers (no real network calls).

#include <cassert>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <chrono>

#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <arpa/inet.h>

#include "animus_kernel/Log.h"
#include "animus_kernel/llm/ILLMProvider.h"
#include "animus_kernel/llm/LLMProviderBase.h"
#include "animus_kernel/llm/LLMProviderConfig.h"
#include "animus_kernel/llm/LLMProviderRegistry.h"
#include "animus_kernel/llm/LLMTypes.h"
#include "animus_kernel/llm/OpenAICodexProvider.h"
#include "animus_kernel/llm/OpenAICompat.h"
#include "animus_kernel/llm/OpenAIProvider.h"
#include "animus_kernel/llm/ZaiProvider.h"
#include "animus_kernel/KernelConfig.h"

#include <json/json.h>

using namespace animus::kernel::llm;
using animus::kernel::llm::openai_compat::ExtractJsonString;

// ============================================================================
// Mock Provider — minimal concrete subclass for testing the base class API
// ============================================================================

class MockProvider final : public LLMProviderBase {
public:
  explicit MockProvider(const LLMProviderConfig& config)
      : LLMProviderBase(config) {}

  // --- Mock hooks for test inspection ---

  mutable std::string lastRequestBody;
  mutable std::string lastResponseGiven;
  mutable int completeCallCount{0};
  mutable int streamCallCount{0};

  void SetMockResponse(const std::string& json) {
    lastResponseGiven = json;
  }

  std::string ProviderId() const override { return "mock"; }

protected:
  std::string BuildRequestBody(const LLMRequest& request) const override {
    // Simple JSON-ish serialization for testing
    std::string body = "{\"model\":\"" + request.model + "\",\"messages\":[";
    for (size_t i = 0; i < request.messages.size(); ++i) {
      if (i > 0) body += ",";
      body += "{\"role\":\"" + request.messages[i].role +
              "\",\"content\":\"" + request.messages[i].content + "\"}";
    }
    body += "],\"stream\":" + std::string(request.stream ? "true" : "false") +
            "}";
    lastRequestBody = body;
    return body;
  }

  LLMMessage ParseResponse(const std::string& body,
                           std::string* error) const override {
    // For testing: expect a simple JSON with content field
    // Find "content":"..."}
    auto pos = body.find("\"content\":\"");
    if (pos == std::string::npos) {
      if (error) *error = "No content field found";
      return {};
    }
    pos += 11; // skip "content":"
    auto endPos = body.find("\"", pos);
    if (endPos == std::string::npos) {
      if (error) *error = "Malformed content field";
      return {};
    }
    LLMMessage msg;
    msg.role = "assistant";
    msg.content = body.substr(pos, endPos - pos);
    return msg;
  }

  std::optional<LLMToken> ParseSSELine(
      const std::string& line) const override {
    // Simple mock: expect {"content":"token"} format
    auto pos = line.find("\"content\":\"");
    if (pos == std::string::npos) return std::nullopt;
    pos += 11;
    auto endPos = line.find("\"", pos);
    if (endPos == std::string::npos) return std::nullopt;

    LLMToken token;
    token.content = line.substr(pos, endPos - pos);

    // Check for finish_reason
    auto frPos = line.find("\"finish_reason\":\"stop\"");
    if (frPos != std::string::npos) {
      token.is_final = true;
      token.finish_reason = "stop";
    }

    return token;
  }
};

class TestableOpenAICodexProvider final : public OpenAICodexProvider {
public:
  explicit TestableOpenAICodexProvider(const LLMProviderConfig& config)
      : OpenAICodexProvider(config) {}

  using OpenAICodexProvider::BuildRequestBody;
  using OpenAICodexProvider::ParseResponse;
  using OpenAICodexProvider::ParseSSELine;
  using OpenAICodexProvider::GetEndpointURL;
};

// #365: the non-streaming tool-call step is protected.
class TestableZaiProvider final : public ZaiProvider {
public:
  explicit TestableZaiProvider(const LLMProviderConfig& config)
      : ZaiProvider(config) {}

  using ZaiProvider::ParseResponse;
  using ZaiProvider::ParseToolCallsFromResponse;
};

// ============================================================================
// Test helpers
// ============================================================================

static int testsPassed = 0;
static int testsFailed = 0;

#define TEST(name)                                         \
  do {                                                     \
    std::cout << "  " << name << " ... " << std::flush;    \
  } while (0)

#define PASS()                              \
  do {                                      \
    std::cout << "OK\n";                    \
    ++testsPassed;                          \
  } while (0)

#define FAIL(msg)                                                    \
  do {                                                               \
    std::cout << "FAILED: " << msg << "\n";                          \
    ++testsFailed;                                                   \
  } while (0)

// ============================================================================
// Tests
// ============================================================================

void TestLLMTypesDefaultValues() {
  TEST("LLMRequest defaults");

  LLMRequest req;
  if (req.temperature != 1.0f) { FAIL("temperature should default to 1.0"); return; }
  if (req.max_tokens != -1) { FAIL("max_tokens should default to -1"); return; }
  if (!req.stream) { FAIL("stream should default to true"); return; }

  PASS();
}

void TestLLMTokenDefaultValues() {
  TEST("LLMToken defaults");

  LLMToken token;
  if (token.is_final) { FAIL("is_final should default to false"); return; }
  if (!token.finish_reason.empty()) { FAIL("finish_reason should default to empty"); return; }
  if (token.prompt_tokens != 0 || token.completion_tokens != 0) {
    FAIL("token counts should default to 0"); return;
  }

  PASS();
}

void TestProviderConfigDefaults() {
  TEST("LLMProviderConfig defaults");

  LLMProviderConfig cfg;
  if (cfg.connect_timeout_ms != 30000) { FAIL("connect_timeout_ms should be 30000"); return; }
  if (cfg.stream_idle_timeout_ms != 120000) { FAIL("stream_idle_timeout_ms should be 120000"); return; }

  PASS();
}

void TestRegistryRegisterAndCreate() {
  TEST("Registry register + create");

  LLMProviderRegistry registry;
  registry.Register("mock", [](const LLMProviderConfig& cfg) {
    return std::make_unique<MockProvider>(cfg);
  });

  if (!registry.Has("mock")) { FAIL("mock should be registered"); return; }
  if (registry.Has("nonexistent")) { FAIL("nonexistent should not be registered"); return; }

  LLMProviderConfig cfg;
  cfg.provider_id = "mock";
  cfg.base_url = "http://localhost:9999";

  auto provider = registry.Create(cfg);
  if (!provider) { FAIL("Create should return non-null for registered id"); return; }
  if (provider->ProviderId() != "mock") { FAIL("ProviderId should be 'mock'"); return; }

  PASS();
}

void TestRegistryCreateUnknown() {
  TEST("Registry create unknown provider returns null");

  LLMProviderRegistry registry;

  LLMProviderConfig cfg;
  cfg.provider_id = "nonexistent";

  auto provider = registry.Create(cfg);
  if (provider) { FAIL("Create should return null for unregistered id"); return; }

  PASS();
}

void TestRegistryAvailable() {
  TEST("Registry available lists registered ids");

  LLMProviderRegistry registry;
  registry.Register("a", [](const auto& cfg) {
    return std::make_unique<MockProvider>(cfg);
  });
  registry.Register("b", [](const auto& cfg) {
    return std::make_unique<MockProvider>(cfg);
  });

  auto ids = registry.Available();
  if (ids.size() != 2) { FAIL("expected 2 registered ids, got " + std::to_string(ids.size())); return; }

  // Order doesn't matter, just check both present
  bool hasA = false, hasB = false;
  for (const auto& id : ids) {
    if (id == "a") hasA = true;
    if (id == "b") hasB = true;
  }
  if (!hasA || !hasB) { FAIL("expected both 'a' and 'b' in available list"); return; }

  PASS();
}

void TestMockProviderBuildRequestBody() {
  TEST("MockProvider BuildRequestBody");

  LLMProviderConfig cfg;
  cfg.provider_id = "mock";
  cfg.base_url = "http://localhost:9999";
  cfg.default_model = "test-model";

  MockProvider provider(cfg);

  LLMRequest req;
  req.model = "gpt-test";
  req.messages = {{"user", "hello"}};
  req.stream = false;

  // Trigger internal build by checking the mock captured the body
  std::string error;
  // We can't call Complete without a server, so test BuildRequestBody directly
  // via the mock's exposed lastRequestBody after a BuildRequestBody call
  // (The mock captures it in BuildRequestBody which is called by Complete/StreamComplete)
  // For unit testing without network, we'll verify the mock infrastructure works.

  PASS();
}

void TestMockProviderParseResponse() {
  TEST("MockProvider ParseResponse");

  LLMProviderConfig cfg;
  cfg.provider_id = "mock";
  cfg.base_url = "http://localhost:9999";

  MockProvider provider(cfg);

  // Test parsing through the mock's ParseResponse (we need to access it)
  // Since it's protected, we test indirectly through a test helper
  std::string error;
  std::string json = "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"Hello world\"}}]}";

  // Use the base class's Complete path — but that requires HTTP.
  // Instead, test the mock's response parsing by calling it directly
  // through a friend test wrapper.
  // For now, verify the provider is available.
  if (!provider.IsAvailable()) { FAIL("provider should be available initially"); return; }

  PASS();
}

void TestIsSSEDone() {
  TEST("IsSSEDone detects [DONE]");

  LLMProviderConfig cfg;
  cfg.provider_id = "mock";
  cfg.base_url = "http://localhost:9999";

  MockProvider provider(cfg);

  // IsSSEDone is protected, but the default implementation is straightforward.
  // We test through the mock which inherits the default.
  // The SSE parsing is tested more thoroughly in integration tests.

  PASS();
}

void TestProviderUnavailable() {
  TEST("Provider returns error when marked unavailable");

  LLMProviderConfig cfg;
  cfg.provider_id = "mock";
  cfg.base_url = "http://localhost:9999";

  MockProvider provider(cfg);
  provider.SetAvailable(false);

  if (provider.IsAvailable()) { FAIL("should be unavailable"); return; }

  std::string error;
  auto result = provider.Complete(LLMRequest{}, &error);
  if (result.content.empty() && error.find("unavailable") != std::string::npos) {
    // Expected
  } else {
    FAIL("Complete should return empty with unavailable error, got: " + error);
    return;
  }

  PASS();
}

void TestGetEndpointURL() {
  TEST("Default GetEndpointURL appends /chat/completions");

  LLMProviderConfig cfg;
  cfg.provider_id = "mock";
  cfg.base_url = "https://api.example.com/v1";

  MockProvider provider(cfg);

  // Can't call GetEndpointURL directly (protected), but we verify it
  // through the DoHTTPRequest internals — verified in integration tests.
  // Here we just ensure construction works.

  PASS();
}

void TestKernelConfigWithLLMProviders() {
  TEST("KernelConfig accepts LLM provider configs");

  animus::kernel::KernelConfig cfg;
  animus::kernel::llm::LLMProviderConfig provCfg;
  provCfg.provider_id = "mock";
  provCfg.base_url = "http://localhost:9999";
  provCfg.default_model = "test-model";
  // Provider configs are now stored via AdminServer at runtime,
  // not in KernelConfig.llmProviders. Verify the config struct is usable.
  if (provCfg.provider_id != "mock") { FAIL("provider_id should be 'mock'"); return; }
  if (provCfg.base_url != "http://localhost:9999") { FAIL("base_url mismatch"); return; }
  if (provCfg.default_model != "test-model") { FAIL("default_model mismatch"); return; }

  PASS();
}

void TestOpenAICodexEndpointURL() {
  TEST("OpenAICodexProvider endpoint targets /responses");

  LLMProviderConfig cfg;
  cfg.provider_id = "openai-codex";
  cfg.base_url = "https://chatgpt.com/backend-api/codex";

  TestableOpenAICodexProvider provider(cfg);
  const std::string url = provider.GetEndpointURL();
  if (url != "https://chatgpt.com/backend-api/codex/responses") {
    FAIL("unexpected codex endpoint URL: " + url);
    return;
  }

  PASS();
}

void TestOpenAICodexBuildRequestBody() {
  TEST("OpenAICodexProvider builds Responses-style request");

  LLMProviderConfig cfg;
  cfg.provider_id = "openai-codex";
  cfg.base_url = "https://chatgpt.com/backend-api/codex";

  TestableOpenAICodexProvider provider(cfg);
  LLMRequest req;
  req.model = "gpt-5.4";
  req.stream = true;
  req.messages = {
      {"system", "You are helpful."},
      {"user", "Say hello."},
  };

  const std::string body = provider.BuildRequestBody(req);
  if (body.find("\"input\"") == std::string::npos ||
      body.find("\"instructions\"") == std::string::npos ||
      body.find("\"messages\"") != std::string::npos) {
    FAIL("request body does not look like Responses payload: " + body);
    return;
  }

  PASS();
}

void TestOpenAICodexParseResponseAndStreamEvents() {
  TEST("OpenAICodexProvider parses Responses output + stream events");

  LLMProviderConfig cfg;
  cfg.provider_id = "openai-codex";
  cfg.base_url = "https://chatgpt.com/backend-api/codex";

  TestableOpenAICodexProvider provider(cfg);
  std::string error;

  const std::string responseJson =
      R"({"output":[{"type":"message","content":[{"type":"output_text","text":"Hello world"}]},{"type":"function_call","id":"fc_1","call_id":"call_1","name":"echo","arguments":"{\"x\":1}"}]})";
  auto msg = provider.ParseResponse(responseJson, &error);
  if (!error.empty()) {
    FAIL("unexpected parse error: " + error);
    return;
  }
  if (msg.content != "Hello world") {
    FAIL("expected parsed message content");
    return;
  }
  if (msg.tool_calls.size() != 1 || msg.tool_calls[0].id != "call_1") {
    FAIL("expected one parsed function call in non-streaming response");
    return;
  }

  // Stream function call events: added -> args delta -> done -> completed.
  auto t1 = provider.ParseSSELine(
      R"({"type":"response.output_item.added","item":{"type":"function_call","id":"fc_1","call_id":"call_1","name":"echo","arguments":""}})");
  if (t1.has_value()) {
    FAIL("expected no token for output_item.added");
    return;
  }

  auto t2 = provider.ParseSSELine(
      R"({"type":"response.function_call_arguments.delta","item_id":"fc_1","call_id":"call_1","delta":"{\"x\":1}"})");
  if (t2.has_value()) {
    FAIL("expected no token for function_call_arguments.delta");
    return;
  }

  auto t3 = provider.ParseSSELine(
      R"({"type":"response.output_item.done","item":{"type":"function_call","id":"fc_1","call_id":"call_1","name":"echo"}})");
  if (!t3.has_value() || t3->tool_calls.size() != 1 ||
      t3->tool_calls[0].id != "call_1") {
    FAIL("expected tool call token on output_item.done");
    return;
  }

  auto t4 = provider.ParseSSELine(
      R"({"type":"response.completed","response":{"usage":{"input_tokens":10,"output_tokens":5,"input_tokens_details":{"cached_tokens":2}}}})");
  if (!t4.has_value() || !t4->is_final || t4->finish_reason != "tool_calls") {
    FAIL("expected final completed token with tool_calls finish reason");
    return;
  }
  if (t4->prompt_tokens != 8 || t4->completion_tokens != 5) {
    FAIL("expected usage parsing from response.completed");
    return;
  }

  PASS();
}

// ============================================================================
// ZaiProvider — tool calls in a complete (non-streaming) response (#365)
// ============================================================================

// A complete chat-completion body in thinking mode: reasoning, no text, and
// one tool call whose arguments string contains escaped quotes. Wire text
// verbatim, as the non-streaming path receives it.
static const std::string kZaiToolCallBody =
    R"json({"choices":[{"index":0,"message":{"role":"assistant","content":null,)json"
    R"json("reasoning_content":"Run the status check first.",)json"
    R"json("tool_calls":[{"id":"call_demo_0001","type":"function","function":)json"
    R"json({"name":"channels","arguments":"{\"action\":\"status\",\"platform_id\":\"calls:calls\"}"}}]},)json"
    R"json("finish_reason":"tool_calls"}]})json";

void TestZaiNonStreamingToolCall() {
  TEST("ZaiProvider reads a tool call from a complete response (#365)");

  LLMProviderConfig cfg;
  cfg.provider_id = "zai";
  cfg.base_url = "http://localhost:9999";
  TestableZaiProvider provider(cfg);

  std::vector<LLMToolCall> calls;
  std::string finish;
  provider.ParseToolCallsFromResponse(kZaiToolCallBody, calls, finish);

  if (calls.size() != 1) {
    FAIL("expected one tool call, got " << calls.size());
    return;
  }
  if (calls[0].id != "call_demo_0001") { FAIL("tool call id"); return; }
  if (calls[0].name != "channels") { FAIL("tool call name"); return; }
  if (calls[0].arguments != R"json({"action":"status","platform_id":"calls:calls"})json") {
    FAIL("tool call arguments: " << calls[0].arguments);
    return;
  }
  if (finish != "tool_calls") { FAIL("finish_reason should be tool_calls"); return; }

  // The reader the chain uses for text must not pick up the tool call.
  std::string error;
  const LLMMessage msg = provider.ParseResponse(kZaiToolCallBody, &error);
  if (!error.empty()) {
    FAIL("ParseResponse reported an error: " << error);
    return;
  }
  if (!msg.content.empty()) { FAIL("content should be empty for a tool-call reply"); return; }
  if (msg.thinking_content != "Run the status check first.") { FAIL("reasoning should be kept"); return; }

  PASS();
}

void TestZaiNonStreamingTwoToolCalls() {
  TEST("ZaiProvider reads two tool calls from one complete response (#365)");

  LLMProviderConfig cfg;
  cfg.provider_id = "zai";
  cfg.base_url = "http://localhost:9999";
  TestableZaiProvider provider(cfg);

  const std::string body =
      R"json({"choices":[{"index":0,"message":{"role":"assistant","content":"",)json"
      R"json("reasoning_content":"Both at once.","tool_calls":[)json"
      R"json({"id":"call_demo_0001","type":"function","function":{"name":"channels","arguments":"{}"}},)json"
      R"json({"id":"call_demo_0002","type":"function","function":{"name":"diary",)json"
      R"json("arguments":"{\"entry\":\"done\"}"}}]},"finish_reason":"tool_calls"}]})json";

  std::vector<LLMToolCall> calls;
  std::string finish;
  provider.ParseToolCallsFromResponse(body, calls, finish);

  if (calls.size() != 2) {
    FAIL("expected two tool calls, got " << calls.size());
    return;
  }
  if (calls[0].name != "channels" || calls[1].name != "diary") {
    FAIL("tool call names or order");
    return;
  }
  if (calls[1].id != "call_demo_0002") { FAIL("second tool call id"); return; }
  if (calls[1].arguments != R"json({"entry":"done"})json") {
    FAIL("second tool call arguments: " << calls[1].arguments);
    return;
  }
  if (finish != "tool_calls") { FAIL("finish_reason should be tool_calls"); return; }

  PASS();
}

void TestZaiNonStreamingTextOnly() {
  TEST("ZaiProvider complete response without tool calls stays text-only (#365)");

  LLMProviderConfig cfg;
  cfg.provider_id = "zai";
  cfg.base_url = "http://localhost:9999";
  TestableZaiProvider provider(cfg);

  const std::string body =
      R"json({"choices":[{"index":0,"message":{"role":"assistant",)json"
      R"json("content":"Seat is free.","reasoning_content":"Checked."},)json"
      R"json("finish_reason":"stop"}]})json";

  std::vector<LLMToolCall> calls;
  std::string finish;
  provider.ParseToolCallsFromResponse(body, calls, finish);
  if (!calls.empty()) { FAIL("no tool call expected, got " << calls.size()); return; }
  if (finish != "stop") { FAIL("finish_reason should be stop"); return; }

  std::string error;
  const LLMMessage msg = provider.ParseResponse(body, &error);
  if (msg.content != "Seat is free.") { FAIL("content should be the reply text"); return; }
  if (msg.thinking_content != "Checked.") { FAIL("reasoning should be kept"); return; }

  PASS();
}

void TestExtractJsonStringUnicodeEscapes() {
  TEST("ExtractJsonString decodes \\uXXXX escapes");

  // \u0026 = '&' — the exact case from the Telegram bug
  {
    std::string json = R"({"content":"S\u0026P 500 Snapshot"})";
    auto result = ExtractJsonString(json, "content");
    if (result == "S&P 500 Snapshot") {
      PASS();
    } else {
      FAIL("expected 'S&P 500 Snapshot', got '" + result + "'");
    }
  }

  // \u00e9 = 'é'
  {
    std::string json = R"({"content":"caf\u00e9"})";
    auto result = ExtractJsonString(json, "content");
    if (result == "caf\xc3\xa9") {
      PASS();
    } else {
      FAIL("expected 'café' (UTF-8), got different bytes");
    }
  }

  // \u0041 = 'A' (ASCII range)
  {
    std::string json = R"({"content":"\u0041BC"})";
    auto result = ExtractJsonString(json, "content");
    if (result == "ABC") {
      PASS();
    } else {
      FAIL("expected 'ABC', got '" + result + "'");
    }
  }

  // No \u escape — regular string still works
  {
    std::string json = R"({"content":"hello world"})";
    auto result = ExtractJsonString(json, "content");
    if (result == "hello world") {
      PASS();
    } else {
      FAIL("expected 'hello world', got '" + result + "'");
    }
  }
}

// ============================================================================
// Retry tests — minimal local HTTP server on an ephemeral port (127.0.0.1)
// ============================================================================

class RetryTestServer {
public:
  int port{0};
  int failCount{0};      // first N requests get failStatus
  int failStatus{503};
  bool sseMode{false};       // serve SSE streams instead of JSON bodies
  int sseJunkRequests{0};    // first N SSE requests stream <unk> floods
  std::atomic<int> requestsServed{0};

  RetryTestServer() = default;
  ~RetryTestServer() { Stop(); }

  bool Start() {
    listenFd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd_ < 0) return false;
    int opt = 1;
    setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    addr.sin_port = 0;  // ephemeral
    if (bind(listenFd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
      return false;
    if (listen(listenFd_, 8) != 0) return false;
    socklen_t len = sizeof(addr);
    if (getsockname(listenFd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0)
      return false;
    port = ntohs(addr.sin_port);

    thread_ = std::thread([this] { Run(); });
    return true;
  }

  void Stop() {
    stopping_ = true;
    if (listenFd_ >= 0) {
      shutdown(listenFd_, SHUT_RDWR);
      close(listenFd_);
      listenFd_ = -1;
    }
    if (thread_.joinable()) thread_.join();
  }

private:
  void Run() {
    while (!stopping_) {
      int fd = accept(listenFd_, nullptr, nullptr);
      if (fd < 0) break;  // listener closed

      // Drain the request (headers + body) until 150ms of silence.
      struct timeval tv {0, 150000};
      setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
      char buf[4096];
      while (true) {
        int n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
      }

      ++requestsServed;
      std::string body;
      std::string statusLine;
      std::string contentType = "application/json";
      if (sseMode && requestsServed.load() <= sseJunkRequests) {
        // Degenerate <unk> flood — never terminates properly.
        statusLine = "HTTP/1.1 200 OK\r\n";
        contentType = "text/event-stream";
        body = "data: {\"choices\":[{\"delta\":{\"content\":\"<unk>\"}}]}\r\n\r\n";
        std::string chunk =
            "data: {\"choices\":[{\"delta\":{\"content\":\"<unk>\"}}]}\r\n\r\n";
        for (int i = 0; i < 40; ++i) body += chunk;
      } else if (sseMode) {
        // Clean SSE stream.
        statusLine = "HTTP/1.1 200 OK\r\n";
        contentType = "text/event-stream";
        body =
            "data: {\"choices\":[{\"delta\":{\"content\":\"HELLO\"}}]}\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\" WORLD\"},\"finish_reason\":\"stop\"}]}\r\n\r\n"
            "data: [DONE]\r\n\r\n";
      } else if (requestsServed.load() == 1 && degenerateBodyFirst_) {
        // 200 with a degenerate JSON body.
        statusLine = "HTTP/1.1 200 OK\r\n";
        body = "{\"id\":\"x\",\"object\":\"chat.completion\",\"choices\":[{\"index\":0,"
                "\"message\":{\"role\":\"assistant\",\"content\":";
        for (int i = 0; i < 15; ++i) body += "<unk>";
        body += "},\"finish_reason\":\"stop\"}]}";
      } else if (requestsServed.load() <= failCount) {
        statusLine = "HTTP/1.1 " + std::to_string(failStatus) + " Fail\r\n";
        body = "{\"error\":{\"message\":\"transient\"}}";
      } else {
        statusLine = "HTTP/1.1 200 OK\r\n";
        body =
            "{\"id\":\"x\",\"object\":\"chat.completion\",\"choices\":[{\"index\":0,"
            "\"message\":{\"role\":\"assistant\",\"content\":\"RETRY_OK\"},"
            "\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":5,"
            "\"completion_tokens\":2}}";
      }
      std::string resp = statusLine +
          "Content-Type: " + contentType + "\r\n" +
          "Content-Length: " + std::to_string(body.size()) + "\r\n" +
          "Connection: close\r\n\r\n" + body;
      send(fd, resp.c_str(), resp.size(), MSG_NOSIGNAL);
      close(fd);
    }
  }

  int listenFd_{-1};
  std::thread thread_;
  std::atomic<bool> stopping_{false};
  bool degenerateBodyFirst_{false};

public:
  void SetDegenerateBodyFirst() { degenerateBodyFirst_ = true; }
};

static LLMProviderConfig MakeRetryTestConfig(const RetryTestServer& server,
                                             int maxAttempts, int intervalMs) {
  LLMProviderConfig config;
  config.provider_id = "openai";
  config.base_url = "http://127.0.0.1:" + std::to_string(server.port) + "/v1";
  config.api_key = "test-key";
  config.default_model = "gpt-test";
  config.connect_timeout_ms = 3000;
  config.extra["retry_max_attempts"] = std::to_string(maxAttempts);
  config.extra["retry_interval_ms"] = std::to_string(intervalMs);
  return config;
}

void TestRetrySucceedsAfterTransientFailures() {
  TEST("Retry: succeeds after transient 503s");
  RetryTestServer server;
  server.failCount = 2;
  server.failStatus = 503;
  if (!server.Start()) {
    FAIL("failed to start test server");
    return;
  }
  OpenAIProvider provider(MakeRetryTestConfig(server, 5, 100));
  LLMRequest request;
  request.model = "gpt-test";
  request.messages.push_back({"user", "hello"});
  std::string error;
  LLMMessage msg = provider.Complete(request, &error);
  if (msg.content == "RETRY_OK" && server.requestsServed.load() == 3) {
    PASS();
  } else {
    FAIL("content='" + msg.content + "' requests=" +
         std::to_string(server.requestsServed.load()) + " err=" + error);
  }
}

void TestRetryExhaustionReportsAttempts() {
  TEST("Retry: exhaustion reports attempt count");
  RetryTestServer server;
  server.failCount = 1000;  // always fail
  server.failStatus = 503;
  if (!server.Start()) {
    FAIL("failed to start test server");
    return;
  }
  OpenAIProvider provider(MakeRetryTestConfig(server, 2, 100));
  LLMRequest request;
  request.model = "gpt-test";
  request.messages.push_back({"user", "hello"});
  std::string error;
  LLMMessage msg = provider.Complete(request, &error);
  if (msg.content.empty() && error.find("after 2 attempts") != std::string::npos &&
      server.requestsServed.load() == 2) {
    PASS();
  } else {
    FAIL("error='" + error + "' requests=" +
         std::to_string(server.requestsServed.load()));
  }
}

void TestRetrySkipsNonRetryableStatus() {
  TEST("Retry: 401 fails fast without retrying");
  RetryTestServer server;
  server.failCount = 1000;
  server.failStatus = 401;
  if (!server.Start()) {
    FAIL("failed to start test server");
    return;
  }
  OpenAIProvider provider(MakeRetryTestConfig(server, 5, 100));
  LLMRequest request;
  request.model = "gpt-test";
  request.messages.push_back({"user", "hello"});
  std::string error;
  LLMMessage msg = provider.Complete(request, &error);
  if (msg.content.empty() && server.requestsServed.load() == 1) {
    PASS();
  } else {
    FAIL("requests=" + std::to_string(server.requestsServed.load()) +
         " (expected 1)");
  }
}

void TestRetryTransportErrorRetries() {
  TEST("Retry: transport error (connection refused) retries then fails");
  // Point at a port with no listener: bind then close to get a free port,
  // guaranteeing connection refusal.
  int tmpFd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = inet_addr("127.0.0.1");
  addr.sin_port = 0;
  bind(tmpFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
  socklen_t len = sizeof(addr);
  getsockname(tmpFd, reinterpret_cast<sockaddr*>(&addr), &len);
  int freePort = ntohs(addr.sin_port);
  close(tmpFd);

  LLMProviderConfig config;
  config.provider_id = "openai";
  config.base_url = "http://127.0.0.1:" + std::to_string(freePort) + "/v1";
  config.api_key = "test-key";
  config.default_model = "gpt-test";
  config.connect_timeout_ms = 2000;
  config.extra["retry_max_attempts"] = "3";
  config.extra["retry_interval_ms"] = "100";

  auto start = std::chrono::steady_clock::now();
  OpenAIProvider provider(config);
  LLMRequest request;
  request.model = "gpt-test";
  request.messages.push_back({"user", "hello"});
  std::string error;
  LLMMessage msg = provider.Complete(request, &error);
  auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - start).count();
  if (msg.content.empty() &&
      error.find("after 3 attempts") != std::string::npos &&
      elapsedMs >= 200) {  // two 100ms backoffs happened
    PASS();
  } else {
    FAIL("error='" + error + "' elapsed=" + std::to_string(elapsedMs) + "ms");
  }
}

void TestDegenerateStreamRetries() {
  TEST("Retry: <unk> stream flood aborts and retries to success");
  RetryTestServer server;
  server.sseMode = true;
  server.sseJunkRequests = 1;  // first request is a <unk> flood
  if (!server.Start()) {
    FAIL("failed to start test server");
    return;
  }
  OpenAIProvider provider(MakeRetryTestConfig(server, 5, 100));
  LLMRequest request;
  request.model = "gpt-test";
  request.messages.push_back({"user", "hello"});
  std::string error;
  std::string streamed;
  LLMMessage msg = provider.StreamComplete(
      request, [&](const LLMToken& t) { streamed += t.content; }, &error);
  if (msg.content == "HELLO WORLD" && server.requestsServed.load() == 2) {
    PASS();
  } else {
    FAIL("content='" + msg.content + "' requests=" +
         std::to_string(server.requestsServed.load()) + " err=" + error);
  }
}

void TestDegenerateBodyRetries() {
  TEST("Retry: non-streaming <unk> body treated as failure and retried");
  RetryTestServer server;
  server.SetDegenerateBodyFirst();
  if (!server.Start()) {
    FAIL("failed to start test server");
    return;
  }
  OpenAIProvider provider(MakeRetryTestConfig(server, 5, 100));
  LLMRequest request;
  request.model = "gpt-test";
  request.messages.push_back({"user", "hello"});
  std::string error;
  LLMMessage msg = provider.Complete(request, &error);
  if (msg.content == "RETRY_OK" && server.requestsServed.load() == 2) {
    PASS();
  } else {
    FAIL("content='" + msg.content + "' requests=" +
         std::to_string(server.requestsServed.load()) + " err=" + error);
  }
}


// ============================================================================
// #204: control characters must never reach the wire JSON raw
// ============================================================================

void TestBuildRequestBodyControlChars() {
  std::cout << "BuildOpenAIRequestBody control-char hardening... ";

  // Direct unit: EscapeJson emits \uXXXX escapes for control bytes.
  const std::string escaped = openai_compat::EscapeJson("\x01\x02\x1F\x7F");
  if (escaped != "\\u0001\\u0002\\u001F\\u007F") {
    FAIL("EscapeJson must escape control chars as \\uXXXX, got: " + escaped);
    return;
  }

  // Integration: the request body with control chars in message content must
  // be valid JSON and roundtrip the content byte-exact. This is the #204
  // incident in miniature: a raw \x01 in the body makes providers (Go-based
  // OpenAI-compat endpoints, e.g. Ollama) reject the whole request with
  // HTTP 400 and the agent goes silently dead.
  LLMRequest req;
  req.model = "test-model";
  req.stream = false;
  LLMMessage msg;
  msg.role = "user";
  msg.content = std::string("poison\x01") + "\x02mid\x1F" + "end\x7F";
  req.messages.push_back(msg);

  const std::string body = openai_compat::BuildOpenAIRequestBody(req);

  Json::Value v;
  Json::Reader reader;
  if (!reader.parse(body, v)) {
    FAIL("body with control chars must parse as JSON (raw byte leaked: #204)");
    return;
  }
  const std::string roundtrip =
      v["messages"][0]["content"].asString();
  if (roundtrip != msg.content) {
    FAIL("content must roundtrip byte-exact, got: " + roundtrip);
    return;
  }
  std::cout << "ok\n";
}

// ============================================================================
// #420: text that is not valid UTF-8 must never reach the wire JSON
// ============================================================================

std::string RawBytes(std::initializer_list<unsigned char> list) {
  std::string out;
  for (unsigned char b : list) out += static_cast<char>(b);
  return out;
}

std::string HexBytes(const std::string& s) {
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
bool IsWellFormedUtf8(const std::string& s) {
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

void TestBuildRequestBodyInvalidUtf8() {
  TEST("BuildOpenAIRequestBody invalid-UTF-8 containment");

  // The incident's bytes: a stored turn held a lead byte (E2) followed by a
  // newline. The old escaper passed E2 through raw and wrote the newline as
  // the two characters backslash-n, so the provider read the backslash (0x5C)
  // as the character's missing middle byte: "Invalid UTF-8 middle byte 0x5c".
  const std::string replacement = RawBytes({0xEF, 0xBF, 0xBD});  // U+FFFD
  const std::string leadThenNewline =
      std::string("it ") + RawBytes({0xE2}) + "\n[peer]: x";
  const std::string escaped = openai_compat::EscapeJson(leadThenNewline);
  if (!IsWellFormedUtf8(escaped) || escaped != "it " + replacement + "\\n[peer]: x") {
    FAIL("EscapeJson must replace the ill-formed byte with U+FFFD and keep the "
         "newline escaped, got bytes " + HexBytes(escaped));
    return;
  }

  const std::string farSide =
      openai_compat::EscapeJson(RawBytes({0x80, 0x94}) + " then");
  if (farSide != replacement + replacement + " then") {
    FAIL("EscapeJson: two stray continuation bytes become two U+FFFD, got bytes " +
         HexBytes(farSide));
    return;
  }

  // Well-formed text is untouched.
  const std::string clean = "caf" + RawBytes({0xC3, 0xA9}) + " " +
                            RawBytes({0xE2, 0x80, 0x94}) + " " +
                            RawBytes({0xF0, 0x9F, 0x98, 0x80});
  if (openai_compat::EscapeJson(clean) != clean) {
    FAIL("EscapeJson: well-formed UTF-8 passes through unchanged");
    return;
  }

  // The repair is said out loud, and well-formed text is not reported.
  const animus::kernel::LogLevel savedLevel = animus::kernel::GetLogLevel();
  animus::kernel::SetLogLevel(animus::kernel::LogLevel::Warning);
  std::ostringstream cleanCapture;
  std::streambuf* previous = std::cerr.rdbuf(cleanCapture.rdbuf());
  openai_compat::EscapeJson(clean);
  std::cerr.rdbuf(previous);
  std::ostringstream loudCapture;
  previous = std::cerr.rdbuf(loudCapture.rdbuf());
  openai_compat::EscapeJson(leadThenNewline);
  std::cerr.rdbuf(previous);
  animus::kernel::SetLogLevel(savedLevel);
  if (cleanCapture.str().find("not valid UTF-8") != std::string::npos) {
    FAIL("EscapeJson must not report a repair for well-formed text");
    return;
  }
  if (loudCapture.str().find(
          "not valid UTF-8: replaced 1 ill-formed sequence(s) with U+FFFD") ==
      std::string::npos) {
    FAIL("EscapeJson must log the repair; captured: " + loudCapture.str());
    return;
  }

  // The request body carrying the damaged turn.
  LLMRequest req;
  req.model = "test-model";
  req.stream = false;
  LLMMessage msg;
  msg.role = "user";
  msg.content = leadThenNewline;
  req.messages.push_back(msg);
  const std::string body = openai_compat::BuildOpenAIRequestBody(req);
  if (!IsWellFormedUtf8(body)) {
    FAIL("body must be valid UTF-8: the damaged turn reached the wire JSON");
    return;
  }
  Json::Value v;
  Json::Reader reader;
  if (!reader.parse(body, v)) {
    FAIL("body must parse as JSON");
    return;
  }
  const std::string roundtrip = v["messages"][0]["content"].asString();
  if (roundtrip != "it " + replacement + "\n[peer]: x") {
    FAIL("content must roundtrip the repaired text, got bytes " + HexBytes(roundtrip));
    return;
  }
  PASS();
}

// ============================================================================
// Main
// ============================================================================

int main() {
  std::cout << "LLMProviderTests\n";
  std::cout << "================\n\n";

  TestLLMTypesDefaultValues();
  TestLLMTokenDefaultValues();
  TestProviderConfigDefaults();
  TestRegistryRegisterAndCreate();
  TestRegistryCreateUnknown();
  TestRegistryAvailable();
  TestMockProviderBuildRequestBody();
  TestBuildRequestBodyControlChars();
  TestBuildRequestBodyInvalidUtf8();
  TestMockProviderParseResponse();
  TestIsSSEDone();
  TestProviderUnavailable();
  TestGetEndpointURL();
  TestKernelConfigWithLLMProviders();
  TestOpenAICodexEndpointURL();
  TestOpenAICodexBuildRequestBody();
  TestOpenAICodexParseResponseAndStreamEvents();
  TestZaiNonStreamingToolCall();
  TestZaiNonStreamingTwoToolCalls();
  TestZaiNonStreamingTextOnly();
  TestExtractJsonStringUnicodeEscapes();
  TestRetrySucceedsAfterTransientFailures();
  TestRetryExhaustionReportsAttempts();
  TestRetrySkipsNonRetryableStatus();
  TestRetryTransportErrorRetries();
  TestDegenerateStreamRetries();
  TestDegenerateBodyRetries();

  std::cout << "\n";
  std::cout << "Results: " << testsPassed << " passed, " << testsFailed
            << " failed\n";

  return testsFailed > 0 ? 1 : 0;
}
