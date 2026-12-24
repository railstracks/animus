#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <json/json.h>

namespace animus::kernel {

// ============================================================================
// CortexManager — live registry of cortex devices and their readings (#394)
//
// Kernel-side seam of the cortex I2C stub. Drivers dial in as nodes over the
// node WebSocket (/ws/node) and
//   - declare devices in the register frame's optional "devices" array
//     (capability record: observables, units, rate);
//   - stream one reading per frame with the new "cortex_reading" type.
//
// The registry is a live view: no persistence, no sensor-specific logic.
// Values pass through exactly as received; staleness is judged from server
// receive time plus the node connection state, so a silent or disconnected
// sensor reads as stale, never as current. A (re-)declaration resets the
// device's live state — a fresh registration never inherits stale data.
// ============================================================================

struct CortexObservable {
    std::string name;
    std::string unit;   // empty when undeclared
};

struct CortexReading {
    std::string device;
    int64_t seq{0};               // driver-assigned, passthrough (0 = absent)
    int64_t timestamp_unix_ms{0};  // driver clock, passthrough (0 = absent)
    int64_t received_unix_ms{0};   // server receive time — staleness ground truth
    // Passthrough values; jsoncpp object members arrive sorted by name.
    std::vector<std::pair<std::string, double>> values;
};

struct CortexDeviceRecord {
    std::string id;
    std::string node;                  // node name the stream arrives via
    std::vector<CortexObservable> observables;
    double rate_hz{0.0};               // declared sample rate, 0 = undeclared
    int64_t stale_after_ms{5000};      // liveness bound on reading age
    bool declared{false};              // arrived via a devices[] declaration
    bool connected{false};             // node connection state
    int64_t last_seen_unix_ms{0};      // receive time of the newest reading
    std::deque<CortexReading> buffer;  // newest last, capped at kBufferCap
};

class CortexManager {
public:
    CortexManager() = default;
    ~CortexManager() = default;
    CortexManager(const CortexManager&) = delete;
    CortexManager& operator=(const CortexManager&) = delete;

    // --- Ingest (called from the node WebSocket thread) ---

    // Apply the register frame's optional "devices" array for a node.
    // Re-declaring resets the device's live state; a device declared by a
    // different node is rebound (with a log line).
    void DeclareDevices(const std::string& nodeName, const Json::Value& devices);

    // Apply one "cortex_reading" frame. A reading for an undeclared device
    // auto-registers it with observables inferred from the value names.
    // A reading from a node that does not own the device is dropped.
    void RecordReading(const std::string& nodeName, const Json::Value& payload);

    // Mark every device of a node stale-by-disconnect.
    void MarkNodeDisconnected(const std::string& nodeName);

    // --- Query (called from the chain thread via CortexTool) ---

    std::vector<CortexDeviceRecord> ListDevices() const;
    std::optional<CortexDeviceRecord> GetDevice(const std::string& id) const;

    // A disconnected node or an over-age reading is stale, never current.
    static bool IsStale(const CortexDeviceRecord& record, int64_t nowUnixMs);

    static constexpr size_t kBufferCap = 32;
    static constexpr int64_t kDefaultStaleAfterMs = 5000;

private:
    static int64_t NowMs();

    mutable std::mutex m_mutex;
    std::map<std::string, CortexDeviceRecord> m_devices;  // ordered for stable listing
};

} // namespace animus::kernel
