#pragma once

#include "animus_kernel/llm/LLMProviderBase.h"

namespace animus::kernel::llm {

class ZaiProvider : public LLMProviderBase {
public:
  explicit ZaiProvider(const LLMProviderConfig& config)
      : LLMProviderBase(config) {}

  std::string ProviderId() const override { return "zai"; }

  bool FetchCapabilities(const std::string& modelId) override;

protected:
  std::string BuildRequestBody(const LLMRequest& request) const override;
  LLMMessage ParseResponse(const std::string& body,
                           std::string* error) const override;
  // #365: tool calls of a complete (non-streaming) response. The base
  // default is a no-op and the non-streaming chain reads tool calls only
  // from here, so without this override every tool call made in an unstreamed
  // chain (channel dispatch, call speech) was dropped without an error.
  void ParseToolCallsFromResponse(
      const std::string& body,
      std::vector<LLMToolCall>& tool_calls,
      std::string& finish_reason) const override;
  std::optional<LLMToken> ParseSSELine(
      const std::string& line) const override;
  std::vector<std::pair<std::string, std::string>> GetHeaders() const override;
};

} // namespace animus::kernel::llm
