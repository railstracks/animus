#pragma once

#include <string>
#include <vector>

#include "animus_kernel/llm/LLMTypes.h"

namespace animus::kernel {

class Session;
class SessionAccess;

// Estimates token count for budget checks. Very rough: ~4 chars per token.
class TokenEstimator {
public:
    std::size_t Estimate(const std::string& text) const;
    std::size_t EstimateTurns(const std::vector<struct SessionTurn>& turns) const;
    std::size_t EstimateMessages(const std::vector<llm::LLMMessage>& messages) const;
};

// Builds an LLMRequest from session state + user message.
struct PromptAssemblyResult {
    bool needs_compaction{false};
    llm::LLMRequest request;

    // Per-section estimated token counts (populated during Build()).
    std::size_t system_prompt_tokens{0};
    std::size_t compaction_summary_tokens{0};
    std::size_t session_turns_tokens{0};
    std::size_t draft_message_tokens{0};
    std::size_t total_tokens{0};
};

class PromptAssembler {
public:
    // Fraction of the context window at which Build flags compaction.
    static constexpr float kDefaultCompactionThreshold = 0.8f;

    // #295: the rule the render loop applies to every stored turn. A turn
    // that fails it is never sent to the model — a summary marker, a turn
    // compacted away, or a thinking-only turn (kept for display, but nothing
    // a later request can carry). Public so another caller can ask "did the
    // history the model sees grow?" with this same rule rather than a second
    // copy of it.
    static bool IsReplayableTurn(const SessionTurn& turn);
    static std::size_t CountReplayableTurns(const std::vector<SessionTurn>& turns);

    // Build from SessionAccess (primary interface).
    // maxTokens caps one call's completion tokens (reasoning included where
    // the provider counts it); a value <= 0 leaves the provider default.
    PromptAssemblyResult BuildFromAccess(
        const SessionAccess& session,
        const std::string& userMessage,
        const std::string& systemPrompt,
        const std::string& modelId,
        std::size_t contextWindowTokens,
        float compactionThreshold = kDefaultCompactionThreshold,
        int maxTokens = -1) const;

    // Build from raw turn list (for direct use without session).
    PromptAssemblyResult Build(
        const std::vector<SessionTurn>& turns,
        const SessionTurn* compactionSummary,
        const std::string& userMessage,
        const std::string& systemPrompt,
        const std::string& modelId,
        std::size_t contextWindowTokens,
        float compactionThreshold = kDefaultCompactionThreshold,
        int maxTokens = -1) const;

private:
    TokenEstimator m_estimator;
};

} // namespace animus::kernel
