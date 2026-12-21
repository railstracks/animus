#include "animus_kernel/CortexManager.h"

#include <chrono>
#include <iostream>

namespace animus::kernel {

int64_t CortexManager::NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

void CortexManager::DeclareDevices(const std::string& nodeName, const Json::Value& devices) {
    if (nodeName.empty()) {
        std::cerr << "[cortex] DeclareDevices: empty node name, ignored\n";
        return;
    }
    if (!devices.isArray()) {
        std::cerr << "[cortex] DeclareDevices: 'devices' is not an array, ignored\n";
        return;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& d : devices) {
        std::string id = d.get("id", "").asString();
        if (id.empty()) {
            std::cerr << "[cortex] DeclareDevices: entry without id, skipped\n";
            continue;
        }

        CortexDeviceRecord rec;
        rec.id = id;
        rec.node = nodeName;
        rec.declared = true;
        rec.connected = true;

        const Json::Value rateV = d["rate_hz"];
        if (rateV.isNumeric()) rec.rate_hz = rateV.asDouble();

        const Json::Value staleV = d["stale_after_ms"];
        if (staleV.isIntegral() && staleV.asInt64() > 0) {
            rec.stale_after_ms = staleV.asInt64();
        }

        const Json::Value obs = d.get("observables", Json::arrayValue);
        for (const auto& o : obs) {
            CortexObservable ob;
            if (o.isString()) {
                ob.name = o.asString();
            } else if (o.isObject()) {
                ob.name = o.get("name", "").asString();
                ob.unit = o.get("unit", "").asString();
            }
            if (!ob.name.empty()) rec.observables.push_back(std::move(ob));
        }

        auto it = m_devices.find(id);
        if (it != m_devices.end() && it->second.node != nodeName) {
            std::cerr << "[cortex] Device '" << id << "' rebound from node '"
                      << it->second.node << "' to '" << nodeName << "'\n";
        }
        // A (re-)declaration resets the live state: a fresh registration
        // never inherits stale readings from a previous connection.
        m_devices[id] = std::move(rec);
    }
}

void CortexManager::RecordReading(const std::string& nodeName, const Json::Value& payload) {
    if (nodeName.empty()) {
        std::cerr << "[cortex] Reading before register: dropped\n";
        return;
    }
    std::string id = payload.get("device", "").asString();
    if (id.empty()) {
        std::cerr << "[cortex] Reading without device id: dropped\n";
        return;
    }
    const Json::Value values = payload.get("values", Json::Value(Json::objectValue));
    if (!values.isObject() || values.empty()) {
        std::cerr << "[cortex] Reading for '" << id << "' without values: dropped\n";
        return;
    }

    CortexReading reading;
    reading.device = id;
    reading.received_unix_ms = NowMs();
    const Json::Value seqV = payload["seq"];
    if (seqV.isIntegral()) reading.seq = seqV.asInt64();
    const Json::Value tsV = payload["timestamp"];
    if (tsV.isIntegral()) reading.timestamp_unix_ms = tsV.asInt64();

    // Numbers only, no interpretation: the kernel forwards what the driver
    // sent, exactly as received.
    for (const auto& name : values.getMemberNames()) {
        const Json::Value& v = values[name];
        if (v.isNumeric()) {
            reading.values.emplace_back(name, v.asDouble());
        } else {
            std::cerr << "[cortex] Reading for '" << id << "': non-numeric value '"
                      << name << "' skipped\n";
        }
    }
    if (reading.values.empty()) {
        std::cerr << "[cortex] Reading for '" << id << "': no numeric values, dropped\n";
        return;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_devices.find(id);
    if (it == m_devices.end()) {
        // Auto-register: observables inferred from the first reading, units
        // unknown. Only token-holding nodes reach this path — the node token
        // is the stub's trust boundary.
        CortexDeviceRecord rec;
        rec.id = id;
        rec.node = nodeName;
        rec.declared = false;
        for (const auto& kv : reading.values) rec.observables.push_back({kv.first, ""});
        it = m_devices.emplace(id, std::move(rec)).first;
        std::cerr << "[cortex] Auto-registered device '" << id << "' (undeclared)\n";
    } else if (it->second.node != nodeName) {
        // The device belongs to another node; a takeover is a declaration
        // act, not a reading. Drop with a loud log.
        std::cerr << "[cortex] Reading for '" << id << "' from node '" << nodeName
                  << "' but device belongs to node '" << it->second.node
                  << "': dropped\n";
        return;
    }

    CortexDeviceRecord& rec = it->second;
    rec.connected = true;  // a reading proves the node is live
    rec.last_seen_unix_ms = reading.received_unix_ms;
    rec.buffer.push_back(std::move(reading));
    while (rec.buffer.size() > kBufferCap) rec.buffer.pop_front();
}

void CortexManager::MarkNodeDisconnected(const std::string& nodeName) {
    if (nodeName.empty()) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& entry : m_devices) {
        if (entry.second.node == nodeName) entry.second.connected = false;
    }
}

std::vector<CortexDeviceRecord> CortexManager::ListDevices() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<CortexDeviceRecord> out;
    out.reserve(m_devices.size());
    for (const auto& entry : m_devices) out.push_back(entry.second);
    return out;
}

std::optional<CortexDeviceRecord> CortexManager::GetDevice(const std::string& id) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_devices.find(id);
    if (it == m_devices.end()) return std::nullopt;
    return it->second;
}

bool CortexManager::IsStale(const CortexDeviceRecord& record, int64_t nowUnixMs) {
    if (!record.connected) return true;
    if (record.last_seen_unix_ms <= 0) return true;
    return (nowUnixMs - record.last_seen_unix_ms) > record.stale_after_ms;
}

} // namespace animus::kernel
