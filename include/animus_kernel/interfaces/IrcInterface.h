#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// Forward-declare SSL type to avoid pulling OpenSSL headers into every
// translation unit that includes this header.
typedef struct ssl_st SSL;

#include <json/value.h>

namespace animus::kernel {

class IrcInterfaceRuntime : public std::enable_shared_from_this<IrcInterfaceRuntime> {
public:
    struct ChannelConfig {
        std::string name;
        std::string key;
    };

    struct Config {
        std::string host;
        int port{6667};
        std::string serverPassword;
        std::string nick;
        std::string username{"animus"};
        std::string realname{"Animus Agent"};
        std::vector<ChannelConfig> channels;
        bool reconnectEnabled{true};
        int reconnectInitialDelayMs{1000};
        int reconnectMaxDelayMs{60000};
        bool forceIpv4{true};  // IPv6 often unavailable in containers/networks
        bool useTls{false};      // IRC over TLS (port 6697)
    };

    using MessageCallback =
        std::function<void(const std::string& nick, const std::string& target, const std::string& message, bool isNotice)>;
    using StatusCallback = std::function<void(bool connected, const std::string& error)>;

    static bool ParseConfig(const Json::Value& input, Config* out, std::string* error);

    IrcInterfaceRuntime(
        std::string interfaceName,
        Config config,
        MessageCallback messageCallback,
        StatusCallback statusCallback);
    ~IrcInterfaceRuntime();

    void Start();
    void Stop();
    bool SendPrivmsg(const std::string& target, const std::string& message);

    // --- #204 / #420: text normalization + outbound actions ---
    // Inbound: CTCP frames and mIRC formatting codes are converted to safe
    // markdown-ish text; no raw control byte ever reaches the message
    // callback (raw \x01 in stored turns kills every later LLM call with
    // HTTP 400 — providers reject illegal control bytes in JSON strings).
    // Returns nullopt for non-ACTION CTCP (VERSION, PING, DCC ...): machine
    // probes that must never become conversational turns.
    // The result is well-formed UTF-8 (#420): text that arrives ill-formed
    // (a peer on a legacy encoding, an older build that split a character)
    // has each ill-formed subsequence replaced by U+FFFD, and
    // `repairedUtf8`, when given, receives how many were.
    static std::optional<std::string> NormalizeIncomingText(const std::string& text,
                                                            std::size_t* repairedUtf8 = nullptr);
    // Outbound: markdown emphasis pairs -> IRC formatting codes.
    // Conservative: non-empty inner without the marker char, no space at
    // inner edges, word boundaries for single-char markers, bullet lines
    // and snake_case left alone.
    static std::string MarkdownToIrcFormat(const std::string& text);
    // Wrap a chunk in a CTCP ACTION frame.
    static std::string ActionFrame(const std::string& chunk);
    // Send a /me-style action message to a channel or nick.
    bool SendAction(const std::string& target, const std::string& message);

    // --- #420: pieces that end on a character boundary ---
    // The pieces SendPrivmsg and SendAction put on the wire: each at most
    // `maxChunk` bytes and ending on a UTF-8 character boundary. A cut at a
    // byte count can split a multi-byte character, and the receiving side then
    // holds text that is not valid UTF-8. Joining the pieces gives `body`.
    static std::vector<std::string> SplitForWire(const std::string& body, std::size_t maxChunk = 380);

    // --- #205: dynamic channel membership ---
    // Build a validated JOIN wire command. Target must be channel-shaped
    // (one of # & ! + as first byte), with no spaces, control bytes, or
    // overlength content — a crafted "channel" like "#foo\r\nQUIT" must
    // never reach the socket. Key is optional; empty key is omitted.
    // Returns nullopt when the target or key is invalid.
    static std::optional<std::string> BuildJoinCommand(const std::string& channel,
                                                       const std::string& key = "");
    // Build a validated PART wire command. Reason is optional; control
    // bytes in the reason are neutralized (replaced with spaces) so it can
    // never inject a second IRC command.
    static std::optional<std::string> BuildPartCommand(const std::string& channel,
                                                       const std::string& reason = "");
    // Join/part a channel on the live connection. Return false when the
    // command is invalid or no connection is established (SendRaw on a
    // closed socket returns false).
    bool Join(const std::string& channel, const std::string& key = "");
    bool Part(const std::string& channel, const std::string& reason = "");

    // Single-line dispatch (public for tests; safe without a connection —
    // SendRaw on a closed socket returns false).
    void HandleLine(const std::string& line, bool* joined);

private:
    struct ParsedLine {
        std::string prefix;
        std::string command;
        std::vector<std::string> params;
        std::string trailing;
    };

    static ParsedLine ParseLine(const std::string& line);
    static std::string NickFromPrefix(const std::string& prefix);

    void ReportStatus(bool connected, const std::string& error);
    void RunLoop();
    bool ConnectAndRun(std::string* error);
    bool Connect(std::string* error);
    bool SendRaw(const std::string& line);
    void CloseSocket();

    Config m_config;
    MessageCallback m_messageCallback;
    StatusCallback m_statusCallback;
    std::thread m_thread;
    std::atomic<bool> m_started{false};
    std::atomic<bool> m_stopRequested{false};
    std::atomic<int> m_socket{-1};
    std::mutex m_sendMutex;
    SSL* m_ssl{nullptr};  // Non-null when using TLS
};

} // namespace animus::kernel
