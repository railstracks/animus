#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

namespace animus::kernel {

/// Fully resolved execution parameters for a chain run.
///
/// All fields are resolved before ChainRunner is invoked — no further
/// agent/provider lookups are needed inside the chain loop. Callers
/// (ChatSessionService, AgentKernel, ConsolidationPipeline) fill this
/// struct via their own resolution path, then pass it to ChainRunner.
///
/// For backward compatibility, the old ExecuteOnSession / ExecuteStreamingOnSession
/// overloads that take individual string/size_t parameters still work — they
/// internally resolve into an ExecutionRequest via ResolveAgentOverrides().
struct ExecutionRequest {
    // --- Provider resolution ---
    std::string providerId;       // Registry key (e.g., "ollama", "openai")
    std::string configId;         // Config-lookup key (provider instance/config ID)
    std::string model;            // Resolved model name

    // --- Token budget ---
    std::size_t contextWindow = 128000;  // Resolved context window (tokens)

    // --- Prompt ---
    std::string systemPrompt;     // Base system prompt (before context provider blocks)

    // --- Attribution (#133) ---
    // Author handle of the message triggering this run ("" when none —
    // API runs, scheduler turns, agent-native paths). Copied onto the
    // stored user turn and rendered block-level at prompt assembly.
    std::string author;

    // --- Reasoning ---
    bool reasoningEnabled = false;
    std::string reasoningEffort;

    // --- Chain budgets ---
    std::uint32_t maxChainSteps = 200;
    std::uint32_t maxToolCallsPerChain = 100;
    std::uint32_t timeoutSeconds = 1800;  // Agent timeout for display + enforcement

    // --- Resubmit (#295 active mode) ---
    // True only on a resubmit: the chain entries then store no user turn and
    // send the session history back as it stands. Set by
    // ChainRunner::ResumeOnSession / ResumeStreamingOnSession; leave false.
    bool skipUserTurn = false;

    // --- Completion cap (#295 active mode) ---
    // Cap on one model call's completion tokens, reasoning included where the
    // provider counts it against the cap. -1 = the provider's default, which
    // is what every caller gets unless it sets this; the active loop sets it
    // from the agent's active.max_completion_tokens.
    int maxCompletionTokens = -1;

    // --- Cancellation ---
    // When set to true, the chain loop should abort at the next step boundary.
    // Checked between chain steps and between tool calls.
    std::shared_ptr<std::atomic<bool>> stopSignal;
};

} // namespace animus::kernel
