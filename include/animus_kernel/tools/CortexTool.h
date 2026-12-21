#pragma once

#include "animus_kernel/tools/ToolRegistry.h"

#include <string>

namespace animus::kernel {

class CortexManager;
class NodeManager;

// ============================================================================
// CortexTool — agent-facing tool over the cortex device registry (#394)
//
// Actions: list, read
//
// list — devices visible to this agent (id, node, status, observables, rate)
// read — one device's latest readings (ring buffer, staleness included)
//
// Visibility follows nodes: a device is visible iff its node is allowed for
// the agent (empty allowed_nodes = all nodes). Readings pass through with no
// sensor-specific interpretation; a silent or disconnected device reads as
// stale, never as current.
// ============================================================================

class CortexTool : public IToolHandler {
public:
    CortexTool(CortexManager* cortexManager, NodeManager* nodeManager);

    ToolDefinition GetDefinition() const override;
    ToolResult Execute(const ToolCall& call) override;

private:
    ToolResult HandleList(const std::string& agentId);
    ToolResult HandleRead(const std::string& agentId, const std::string& rawArgs);

    CortexManager* m_cortexManager;
    NodeManager* m_nodeManager;
};

} // namespace animus::kernel
