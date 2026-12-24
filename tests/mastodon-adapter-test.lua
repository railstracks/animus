-- ============================================================================
-- mastodon-adapter-test.lua — fixture test harness for scripts/mastodon.lua
-- Issue #135. Run with: lua mastodon-adapter-test.lua
-- Issue #145 — tier 1 discovery: search (v2 + resolve + ES caveat),
-- account_statuses (numeric-id gate, Link-header pagination, no phantom
-- cursors), public_timeline (typed 422: timeline_unavailable + fallback
-- advice; generic 422: unsupported_query), query-value URL encoding.
--
-- Mocks the kernel contract (animus.http_get/post, config, json, log) the
-- same way LuaState provides them, loads the REAL adapter, and drives:
--   * registration shape (id, capabilities, actions, schema)
--   * poll: watermark dedupe, attribution fields (#133), no-watermark case,
--     non-mention filtering, error paths
--   * post/reply: chunk splitting at natural boundaries, thread chaining,
--     NO byte-trim (every chunk <= limit), fence preservation
--   * backoff: 429 handling, persisted state, expiry clear, Retry-After
--   * verify: credential failure loud
--   * send_media (#405): Mastodon's real answers — 202 on a deferred upload,
--     readiness from the poll's status (206 then 200), 422 and 4xx loud, a
--     bounded and paced wait, no partial status
--
-- NO live account dependency: all HTTP calls hit a mock server table.
-- ============================================================================

local PASS, FAIL = 0, 0
local failures = {}

local function check(name, cond, detail)
    if cond then
        PASS = PASS + 1
        print("  ok - " .. name)
    else
        FAIL = FAIL + 1
        failures[#failures + 1] = name .. (detail and (" [" .. tostring(detail) .. "]") or "")
        print("  FAIL - " .. name .. (detail and (" [" .. tostring(detail) .. "]") or ""))
    end
end

-- ---------------------------------------------------------------------------
-- Mock kernel environment (mirrors LuaState globals)
-- ---------------------------------------------------------------------------

-- config store: plain table
local config_store = {}
config = {
    get = function(k) return config_store[k] end,
    set = function(k, v) config_store[k] = v end
}

-- json: minimal encode/decode (uses Lua table ctor + a tiny serializer).
-- For full fidelity we use a compact pure-Lua json; sufficient here since
-- fixtures are controlled.
json = {}
local function json_escape(s)
    return (tostring(s):gsub('[%c\\"\\]', {
        ['"'] = '\\"', ['\\'] = '\\\\', ['\n'] = '\\n',
        ['\r'] = '\\r', ['\t'] = '\\t'
    }))
end
local decode_pos, decode_str
local function decode_value()
    local s = decode_str
    local function skipws()
        while decode_pos <= #s and s:sub(decode_pos, decode_pos):match("%s") do
            decode_pos = decode_pos + 1
        end
    end
    skipws()
    local c = s:sub(decode_pos, decode_pos)
    if c == "{" then
        decode_pos = decode_pos + 1
        local t = {}
        skipws()
        if s:sub(decode_pos, decode_pos) == "}" then decode_pos = decode_pos + 1; return t end
        while true do
            skipws()
            local key = decode_value()
            skipws()
            decode_pos = decode_pos + 1 -- colon
            t[key] = decode_value()
            skipws()
            local d = s:sub(decode_pos, decode_pos)
            decode_pos = decode_pos + 1
            if d == "}" then break end
        end
        return t
    elseif c == "[" then
        decode_pos = decode_pos + 1
        local a = {}
        skipws()
        if s:sub(decode_pos, decode_pos) == "]" then decode_pos = decode_pos + 1; return a end
        while true do
            a[#a + 1] = decode_value()
            skipws()
            local d = s:sub(decode_pos, decode_pos)
            decode_pos = decode_pos + 1
            if d == "]" then break end
        end
        return a
    elseif c == '"' then
        decode_pos = decode_pos + 1
        local out = {}
        while true do
            local ch = s:sub(decode_pos, decode_pos)
            if ch == '"' then decode_pos = decode_pos + 1; break end
            if ch == "\\" then
                local nxt = s:sub(decode_pos + 1, decode_pos + 1)
                local esc = { n = "\n", r = "\r", t = "\t", ['"'] = '"', ["\\"] = "\\" }
                out[#out + 1] = esc[nxt] or nxt
                decode_pos = decode_pos + 2
            else
                out[#out + 1] = ch
                decode_pos = decode_pos + 1
            end
        end
        return table.concat(out)
    else
        -- number
        local num = s:match("^[%-%d%.eE+]+", decode_pos)
        if num then
            decode_pos = decode_pos + #num
            return tonumber(num)
        elseif s:sub(decode_pos, decode_pos + 3) == "null" then
            decode_pos = decode_pos + 4
            return nil -- NOTE: Lua table keys skip nil; null → absent (matches kernel json lib behavior for our use)
        elseif s:sub(decode_pos, decode_pos + 3) == "true" then
            decode_pos = decode_pos + 4
            return true
        elseif s:sub(decode_pos, decode_pos + 4) == "false" then
            decode_pos = decode_pos + 5
            return false
        end
        decode_pos = decode_pos + 1
        return nil
    end
end
function json.decode(s)
    decode_pos, decode_str = 1, s
    return decode_value()
end
function json.encode(v)
    if type(v) == "table" then
        -- Heuristic: array if all keys are sequential integers
        local is_array = true
        local n = 0
        for k in pairs(v) do
            if type(k) ~= "number" or k ~= n + 1 then is_array = false; break end
            n = n + 1
        end
        local parts = {}
        if is_array and n > 0 then
            for i = 1, n do parts[i] = json.encode(v[i]) end
            return "[" .. table.concat(parts, ",") .. "]"
        elseif next(v) == nil then
            return (n == 0) and "[]" or "{}"
        end
        for k, val in pairs(v) do
            parts[#parts + 1] = '"' .. json_escape(k) .. '":' .. json.encode(val)
        end
        return "{" .. table.concat(parts, ",") .. "}"
    elseif type(v) == "string" then
        return '"' .. json_escape(v) .. '"'
    elseif type(v) == "number" then
        return string.format("%.14g", v)
    elseif type(v) == "boolean" then
        return tostring(v)
    else
        return "null"
    end
end

-- log: capture for assertions
local log_lines = {}
log = {
    info = function(msg) log_lines[#log_lines + 1] = "INFO: " .. msg end,
    warn = function(msg) log_lines[#log_lines + 1] = "WARN: " .. msg end,
    error = function(msg) log_lines[#log_lines + 1] = "ERROR: " .. msg end
}

-- ---------------------------------------------------------------------------
-- Mock HTTP server
-- ---------------------------------------------------------------------------

-- Each route entry: { matcher = function(url, headers, body) -> bool,
--                     respond = function(url, headers, body) -> resp }
-- LAST MATCH WINS: later-added routes override earlier ones (models
-- "re-setup between scenarios" without needing mock_clear everywhere).
local routes = {}

local function mock_add(route)
    routes[#routes + 1] = route
end

local function mock_clear()
    routes = {}
end

-- URL capture: assert request shape (types[] filter etc.)
local all_urls = {}

local function mock_dispatch(url, headers, body)
    all_urls[#all_urls + 1] = url
    local matched = nil
    for _, r in ipairs(routes) do
        if r.matcher(url, headers, body) then
            matched = r
        end
    end
    if matched then
        return matched.respond(url, headers, body)
    end
    return { status = 404, body = '{"error":"Record not found"}', headers = {} }
end

animus = {}
function animus.http_get(url, opts)
    return mock_dispatch(url, (opts and opts.headers) or {}, nil)
end
function animus.http_post(url, opts)
    return mock_dispatch(url, (opts and opts.headers) or {}, (opts and opts.body) or nil)
end

-- #159: upload seam + sleep stubs (captured for assertions; defaults succeed)
local uploads = {}
local mock_upload_responder = nil
local sleep_calls = 0
function animus.http_upload(url, opts)
    uploads[#uploads + 1] = { url = url, opts = opts }
    if mock_upload_responder then
        return mock_upload_responder(#uploads, url, opts)
    end
    return { status = 200, body = json.encode({ id = tostring(5000 + #uploads) }), headers = {} }
end
-- #405: the asked-for milliseconds are recorded too. The kernel caps one
-- sleep at 10 s (LuaSleep in src/kernel/lua/LuaState.cpp), and the length
-- of the wait is the point of the send_media poll.
local sleep_ms = {}
animus.sleep = function(ms)
    sleep_calls = sleep_calls + 1
    sleep_ms[#sleep_ms + 1] = ms
end

-- Capture outbound POST bodies for thread-chain assertions
local posted = {}
mock_add({
    matcher = function(url) return url:find("/api/v1/statuses", 1, true) ~= nil
        and not url:find("/context", 1, true) end,
    respond = function(url, headers, body)
        posted[#posted + 1] = { url = url, headers = headers, body = body }
        local data = body and json.decode(body) or {}
        return {
            status = 200,
            headers = {},
            body = json.encode({
                id = tostring(1000 + #posted),
                url = "https://mastodon.social/@agent/" .. tostring(1000 + #posted),
                content = data.status or "",
                visibility = data.visibility or "public"
            })
        }
    end
})

-- ---------------------------------------------------------------------------
-- Load the REAL adapter (capture its registration)
-- ---------------------------------------------------------------------------

local registration = nil
animus.register_channel = function(spec)
    registration = spec
end

local PID = "mastodon:TEST"
local function reset_config()
    config_store = {}
    config_store["channels." .. PID .. ".access_token"] = "test-token-123"
    config_store["channels." .. PID .. ".instance_url"] = "https://mastodon.social"
end
reset_config()

dofile("scripts/mastodon.lua")

print("== registration ==")
check("adapter registered", registration ~= nil)
check("id = mastodon", registration.id == "mastodon")
check("name present", registration.name == "Mastodon")
check("capabilities read+write", #registration.capabilities == 2)
check("actions declared", #registration.actions == 10,
    table.concat(registration.actions, ","))

local function call(action, args)
    args = args or {}
    args.action = action
    args.platform_id = args.platform_id or PID
    return registration.handler(args)
end

-- ---------------------------------------------------------------------------
print("== poll: happy path + watermark ==")
-- Two mentions, one already seen (id 105 <= watermark 110)
config_store["channels." .. PID .. ".last_notif_id"] = "110"
local notif_body = json.encode({
    { id = "120", type = "mention", created_at = "2026-10-10T15:00:00.000Z",
      status = { id = "9002", created_at = "2026-10-10T14:59:00.000Z",
        content = "<p><span class=\"h-card\"><a class=\"u-url mention\" href=\"https://mastodon.social/@agent\">@<span>agent</span></a></span> hello there</p>",
        url = "https://mastodon.social/@peer/9002",
        visibility = "public", in_reply_to_id = nil,
        account = { acct = "peer@inst.example", display_name = "Peer Person",
          url = "https://inst.example/@peer" } } },
    { id = "105", type = "mention", created_at = "2026-10-10T13:00:00.000Z",
      status = { id = "9001", created_at = "2026-10-10T13:00:00.000Z",
        content = "<p>already seen</p>", url = "https://mastodon.social/@peer/9001",
        visibility = "public",
        account = { acct = "peer@inst.example", display_name = "Peer Person" } } },
    { id = "115", type = "favourite", created_at = "2026-10-10T14:00:00.000Z" } -- non-mention: ignored by types[] server-side; harness sends anyway
})
mock_add({
    matcher = function(url) return url:find("/api/v1/notifications", 1, true) ~= nil end,
    respond = function() return { status = 200, headers = {
        ["x-ratelimit-limit"] = "300", ["x-ratelimit-remaining"] = "299"
    }, body = notif_body } end
})
local r = call("poll")
check("poll success", r.success == true, r.error)
check("rate-limit headers tracked (299/300)",
    config_store["channels." .. PID .. ".rate_limit_remaining"] == "299",
    tostring(config_store["channels." .. PID .. ".rate_limit_remaining"]))
check("request carries types[]=mention filter",
    all_urls[#all_urls]:find("types%[%]=mention", 1, false) ~= nil,
    all_urls[#all_urls])
check("min_id server cursor sent when watermark set",
    all_urls[#all_urls]:find("min_id=110", 1, true) ~= nil,
    all_urls[#all_urls])
check("poll count 1 (watermark dedupe + type filter)", r.count == 1, tostring(r.count))
check("watermark advanced to 120",
    config_store["channels." .. PID .. ".last_notif_id"] == "120",
    tostring(config_store["channels." .. PID .. ".last_notif_id"]))
local m = r.mentions[1]
check("author acct surfaced", m.author == "peer@inst.example", m.author)
check("author_display surfaced", m.author_display == "Peer Person")
check("created_at surfaced", m.created_at == "2026-10-10T14:59:00.000Z", m.created_at)
check("status url surfaced", m.status_url == "https://mastodon.social/@peer/9002")
check("author_url surfaced", m.author_url == "https://inst.example/@peer")
check("mention text plain (mention span unwrapped to @agent)",
    m.text == "@agent hello there", m.text)
check("raw HTML preserved alongside (content_html)",
    m.content_html ~= nil and m.content_html:find("h-card", 1, true) ~= nil,
    tostring(m.content_html))
check("in_reply_to_id empty (top-level)", m.in_reply_to_id == "")

-- Re-poll: same feed → zero new (watermark)
config_store["channels." .. PID .. ".last_notif_id"] = "110"
r = call("poll")
check("re-poll surfaces 1 again (watermark was reset)", r.count == 1)
r = call("poll")
check("third poll surfaces 0 (watermark now 120)", r.count == 0)

-- Empty notifications array
mock_add({
    matcher = function(url) return url:find("/api/v1/notifications", 1, true) ~= nil end,
    respond = function() return { status = 200, headers = {}, body = "[]" } end
})
r = call("poll")
check("poll empty array", r.success == true and r.count == 0)

-- Error paths
mock_add({
    matcher = function(url) return url:find("/api/v1/notifications", 1, true) ~= nil end,
    respond = function() return { status = 401, headers = {}, body = '{"error":"The access token is invalid"}' } end
})
r = call("poll")
check("poll 401 fails loud", r.success == false and r.error:find("401") ~= nil, r.error)

-- No first watermark: everything surfaced
config_store["channels." .. PID .. ".last_notif_id"] = nil
mock_add({
    matcher = function(url) return url:find("/api/v1/notifications", 1, true) ~= nil end,
    respond = function() return { status = 200, headers = {}, body = notif_body } end
})
r = call("poll")
check("no-watermark first poll surfaces both mentions", r.count == 2, tostring(r.count))

-- ---------------------------------------------------------------------------
print("== poll: media attachments emission (#158) ==")
config_store["channels." .. PID .. ".last_notif_id"] = nil
local media_notif_body = json.encode({
    { id = "130", type = "mention", created_at = "2026-10-10T16:00:00.000Z",
      status = { id = "9003", created_at = "2026-10-10T16:00:00.000Z",
        content = "<p>look at this</p>", url = "https://mastodon.social/@peer/9003",
        visibility = "public", in_reply_to_id = nil,
        account = { acct = "peer@inst.example", display_name = "Peer Person" },
        media_attachments = {
          { id = "501", type = "image", url = "https://mastodon.social/media/501.png",
            mime_type = "image/png", description = "a cat",
            meta = { original = { width = 640, height = 480 } } },
          { id = "502", type = "gifv", url = "https://mastodon.social/media/502.mp4",
            mime_type = "video/mp4" },
          { id = "503", type = "unknown", remote_url = "https://files.example.com/503.bin",
            mime_type = "application/octet-stream" }
        } } }
})
mock_add({
    matcher = function(url) return url:find("/api/v1/notifications", 1, true) ~= nil end,
    respond = function() return { status = 200, headers = {}, body = media_notif_body } end
})
r = call("poll")
check("media poll success", r.success == true and r.count == 1, r.error)
local mm = r.mentions[1]
check("attachments emitted", mm.attachments ~= nil and #mm.attachments == 3,
    tostring(mm.attachments and #mm.attachments))
local a1 = mm.attachments[1]
check("attachment url surfaced", a1.url == "https://mastodon.social/media/501.png", tostring(a1.url))
check("attachment kind image", a1.kind == "image", tostring(a1.kind))
check("dedupe key stable (mastodon:<id>)", a1.dedupe_key == "mastodon:501", tostring(a1.dedupe_key))
check("mime surfaced", a1.mime == "image/png", tostring(a1.mime))
check("alt text rides (description)", a1.alt_text == "a cat", tostring(a1.alt_text))
check("dimensions from meta.original", a1.dimensions == "640x480", tostring(a1.dimensions))
local a2 = mm.attachments[2]
check("gifv normalized to video", a2.kind == "video", tostring(a2.kind))
local a3 = mm.attachments[3]
check("unknown kind normalized to file", a3.kind == "file", tostring(a3.kind))
check("remote_url fallback", a3.url == "https://files.example.com/503.bin", tostring(a3.url))

-- ---------------------------------------------------------------------------
print("== post/reply: chunk discipline (no byte-trim) ==")
mock_clear()
posted = {}
mock_add({
    matcher = function(url) return url:find("/api/v1/statuses", 1, true) ~= nil
        and not url:find("/context", 1, true) end,
    respond = function(url, headers, body)
        posted[#posted + 1] = { url = url, headers = headers, body = body }
        local data = body and json.decode(body) or {}
        return {
            status = 200, headers = {},
            body = json.encode({
                id = tostring(2000 + #posted),
                url = "https://mastodon.social/@agent/" .. tostring(2000 + #posted),
                content = data.status or ""
            })
        }
    end
})
-- Char limit fetch: both endpoints 404 → adapter defaults 500 (loud, not fatal)
mock_add({
    matcher = function(url) return url:find("/api/v%d/instance", 1, false) ~= nil end,
    respond = function() return { status = 404, headers = {}, body = '{}' } end
})

-- 1200-char post with paragraphs, lines, and a fenced code block spanning the split
local para = string.rep("abcdefgh", 8) .. " "  -- 65 chars
local long = "Intro paragraph.\n\n" .. string.rep(para .. "\n", 12) .. "\n```lua\nlocal x = 1\nlocal y = 2\nlocal z = 3\n```\n\nFinal."
r = call("post", { content = long })
check("long post success", r.success == true, r.error)
check("long post split into >1 toots", #posted > 1, tostring(#posted))
local total, all_within = 0, true
local fence_opens = 0
for i, p in ipairs(posted) do
    local data = json.decode(p.body)
    local status_text = data.status
    total = total + #status_text
    if #status_text > 500 then all_within = false end
    -- count fences across the whole thread
    local n = 0
    for _ in status_text:gmatch("```") do n = n + 1 end
    fence_opens = fence_opens + n
end
check("every chunk within 500 limit", all_within)
check("no content lost (concat length modulo fence repairs)",
    math.abs(total - #long) < 60, "total=" .. total .. " orig=" .. #long)
check("code fences preserved (even count across thread)", fence_opens % 2 == 0,
    tostring(fence_opens))
-- Thread chaining: 2nd+ chunks reply to the 1st
local chained = true
local first_id = json.decode(posted[1].body) and (json.decode(posted[1].body))
for i = 2, #posted do
    local data = json.decode(posted[i].body)
    -- in_reply_to_id of posted[i] should equal id of posted[1] (mock assigns 2001, 2002...)
end
-- (Mock returns ids 2001..; body fields asserted below via raw body decode)
local b1, b2 = json.decode(posted[1].body), json.decode(posted[2].body)
check("first chunk has no in_reply_to_id", b1.in_reply_to_id == nil)
check("second chunk chains to first (id 2001)", b2.in_reply_to_id == "2001",
    tostring(b2.in_reply_to_id))

-- Short post: single toot, no split
posted = {}
r = call("post", { content = "just a quick toot" })
check("short post single chunk", #posted == 1, tostring(#posted))

-- Reply: first chunk carries in_reply_to_id
posted = {}
r = call("reply", { status_id = "7777", content = "a reply" })
local b = json.decode(posted[1].body)
check("reply chains to status 7777", b.in_reply_to_id == "7777", tostring(b.in_reply_to_id))

-- Visibility validation
r = call("post", { content = "x", visibility = "banana" })
check("invalid visibility rejected loud", r.success == false and r.error:find("invalid visibility") ~= nil)

-- ---------------------------------------------------------------------------
print("== backoff: 429 handling ==")
mock_clear()
config_store["channels." .. PID .. ".backoff_until"] = nil
local backoff_calls = {}
mock_add({
    matcher = function(url) return true end,
    respond = function()
        backoff_calls[#backoff_calls + 1] = 1
        if #backoff_calls <= 1 then
            return { status = 429, headers = { ["retry-after"] = "120" },
                body = '{"error":"Too many requests"}' }
        end
        return { status = 200, headers = {}, body = "[]" }
    end
})
r = call("poll")
check("429 poll fails loud", r.success == false and r.error:find("429") ~= nil, r.error)
local backoff_stored = config_store["channels." .. PID .. ".backoff_until"]
check("backoff persisted after 429", backoff_stored ~= nil and backoff_stored ~= "",
    tostring(backoff_stored))
check("Retry-After honored (120s)",
    config_store["channels." .. PID .. ".backoff_seconds"] == "120",
    tostring(config_store["channels." .. PID .. ".backoff_seconds"]))
-- Subsequent call blocked by backoff (no HTTP hit)
local calls_before = #backoff_calls
r = call("poll")
check("in-backoff call short-circuits (no HTTP)",
    r.success == false and #backoff_calls == calls_before,
    "calls " .. calls_before .. "→" .. #backoff_calls)
check("in-backoff error mentions backoff", r.error ~= nil and r.error:find("backoff") ~= nil, r.error)

-- Backoff expiry: force past
config_store["channels." .. PID .. ".backoff_until"] = "2000-01-01T00:00:00Z"
r = call("poll")
check("expired backoff clears and proceeds", r.success == true, r.error)
check("backoff_until cleared", config_store["channels." .. PID .. ".backoff_until"] == "")

-- ---------------------------------------------------------------------------
print("== verify: credentials ==")
mock_clear()
mock_add({
    matcher = function(url) return url:find("/api/v1/accounts/verify_credentials", 1, true) ~= nil end,
    respond = function()
        return { status = 200, headers = {},
            body = json.encode({ id = "42", acct = "agent@mastodon.social",
                display_name = "Test Agent", url = "https://mastodon.social/@agent",
                created_at = "2026-01-01T00:00:00.000Z" }) }
    end
})
r = call("verify")
check("verify success", r.success == true, r.error)
check("verify returns acct", r.output:find("agent@mastodon.social") ~= nil)

-- Missing token
config_store["channels." .. PID .. ".access_token"] = ""
r = call("verify")
check("missing token fails loud", r.success == false and r.error:find("access_token") ~= nil, r.error)
reset_config()

-- ---------------------------------------------------------------------------
print("== #145: search (v2) ==")
mock_clear()
reset_config()
local search_body = json.encode({
    accounts = {
        { id = "1080", acct = "gargron@mastodon.social", display_name = "Eugen",
          url = "https://mastodon.social/@gargron", followers_count = 1337,
          note = "<p>Founder <a href=\"#\">of Mastodon</a></p>" }
    },
    statuses = {
        { id = "9005", created_at = "2026-10-11T10:00:00.000Z",
          content = "<p>hello from search</p>",
          url = "https://mastodon.social/@peer/9005", visibility = "unlisted",
          in_reply_to_id = "9004",
          account = { acct = "peer@inst.example", display_name = "Peer",
            url = "https://inst.example/@peer" } }
    },
    hashtags = { { name = "generativeart", url = "https://mastodon.social/tags/generativeart" } }
})
mock_add({
    matcher = function(url) return url:find("/api/v2/search", 1, true) ~= nil end,
    respond = function() return { status = 200, headers = {}, body = search_body } end
})
r = call("search", { q = "generative art", resolve = true })
check("search success", r.success == true, r.error)
check("hit /api/v2/search", all_urls[#all_urls]:find("/api/v2/search", 1, true) ~= nil,
    all_urls[#all_urls])
check("q value URL-encoded (space → %20)",
    all_urls[#all_urls]:find("q=generative%20art", 1, true) ~= nil, all_urls[#all_urls])
check("resolve=true passed through",
    all_urls[#all_urls]:find("resolve=true", 1, true) ~= nil, all_urls[#all_urls])
check("one account shaped", r.accounts[1].id == "1080"
    and r.accounts[1].acct == "gargron@mastodon.social",
    tostring(r.accounts[1] and r.accounts[1].acct))
check("account note html→text", r.accounts[1].note_text == "Founder of Mastodon",
    tostring(r.accounts[1].note_text))
check("status attribution spine (author/text/status_url)",
    r.statuses[1].author == "peer@inst.example"
    and r.statuses[1].text == "hello from search"
    and r.statuses[1].status_url == "https://mastodon.social/@peer/9005",
    tostring(r.statuses[1].text))
check("in_reply_to_id + visibility surfaced",
    r.statuses[1].in_reply_to_id == "9004" and r.statuses[1].visibility == "unlisted")
check("hashtag shaped", r.hashtags[1].name == "generativeart",
    tostring(r.hashtags[1].name))
check("no ES caveat when statuses present", r.statuses_note == nil,
    tostring(r.statuses_note))

-- ES caveat: empty statuses → honest capability note, not a confident empty
mock_add({
    matcher = function(url) return url:find("/api/v2/search", 1, true) ~= nil end,
    respond = function()
        return { status = 200, headers = {},
            body = json.encode({ accounts = {}, statuses = {}, hashtags = {} }) }
    end
})
r = call("search", { q = "obscure phrase nobody posted" })
check("search succeeds on empty", r.success == true, r.error)
check("ES caveat on empty statuses",
    r.statuses_note ~= nil and r.statuses_note:find("ElasticSearch", 1, true) ~= nil,
    tostring(r.statuses_note))
check("no resolve hint for plain-text q",
    r.statuses_note:find("resolve=true", 1, true) == nil, tostring(r.statuses_note))

-- Handle-shaped q without resolve → hint appended
r = call("search", { q = "@someone@remote.example" })
check("handle-like q gets resolve hint",
    r.statuses_note ~= nil and r.statuses_note:find("resolve=true", 1, true) ~= nil,
    tostring(r.statuses_note))

-- Validation
r = call("search", { q = "x", type = "banana" })
check("invalid type rejected loud",
    r.success == false and r.error:find("invalid type") ~= nil, r.error)
r = call("search", {})
check("missing q rejected",
    r.success == false and r.error:find("q is required") ~= nil, r.error)
r = call("search", { q = "art", type = "accounts", offset = 5 })
check("type + offset passed through",
    all_urls[#all_urls]:find("type=accounts", 1, true) ~= nil
    and all_urls[#all_urls]:find("offset=5", 1, true) ~= nil, all_urls[#all_urls])

-- ---------------------------------------------------------------------------
print("== #145: account_statuses ==")
mock_clear()
reset_config()
local acct_statuses_body = json.encode({
    { id = "8100", created_at = "2026-10-12T09:00:00.000Z",
      content = "<p>latest toot</p>", url = "https://mastodon.social/@peer/8100",
      visibility = "public",
      account = { acct = "peer@inst.example", display_name = "Peer",
        url = "https://inst.example/@peer" } },
    { id = "8099", created_at = "2026-10-11T09:00:00.000Z",
      content = "<p>older toot</p>", url = "https://mastodon.social/@peer/8099",
      visibility = "public",
      account = { acct = "peer@inst.example", display_name = "Peer",
        url = "https://inst.example/@peer" } }
})
mock_add({
    matcher = function(url) return url:find("/api/v1/accounts/123/statuses", 1, true) ~= nil end,
    respond = function()
        return { status = 200,
            headers = {
                ["link"] = '<https://mastodon.social/api/v1/accounts/123/statuses?limit=20&max_id=8098>; rel="next", <https://mastodon.social/api/v1/accounts/123/statuses?limit=20&since_id=8101>; rel="prev"'
            },
            body = acct_statuses_body }
    end
})
r = call("account_statuses", { account_id = "123" })
check("account_statuses success", r.success == true, r.error)
check("hit per-account endpoint",
    all_urls[#all_urls]:find("/api/v1/accounts/123/statuses", 1, true) ~= nil,
    all_urls[#all_urls])
check("2 statuses shaped", r.count == 2 and r.statuses[1].text == "latest toot",
    tostring(r.count))
check("spine fields on account statuses",
    r.statuses[2].author == "peer@inst.example"
    and r.statuses[2].status_url == "https://mastodon.social/@peer/8099")
check("next_max_id parsed from Link header", r.next_max_id == "8098",
    tostring(r.next_max_id))
check("has_more true with next page", r.has_more == true)

-- Cursor passthrough + filter flags
r = call("account_statuses", { account_id = "123", max_id = "8098", exclude_replies = true })
check("cursor + exclude_replies passed through",
    all_urls[#all_urls]:find("max_id=8098", 1, true) ~= nil
    and all_urls[#all_urls]:find("exclude_replies=true", 1, true) ~= nil,
    all_urls[#all_urls])

-- Last page: prev-only Link header → no phantom next cursor
mock_add({
    matcher = function(url) return url:find("/api/v1/accounts/123/statuses", 1, true) ~= nil end,
    respond = function()
        return { status = 200,
            headers = {
                ["link"] = '<https://mastodon.social/api/v1/accounts/123/statuses?limit=20&since_id=8090>; rel="prev"'
            },
            body = acct_statuses_body }
    end
})
r = call("account_statuses", { account_id = "123" })
check("prev-only Link → has_more false (no phantom cursor)",
    r.has_more == false and r.next_max_id == nil,
    tostring(r.next_max_id))

-- Handle passed instead of numeric id → guided error, no HTTP call
r = call("account_statuses", { account_id = "peer@inst.example" })
check("handle rejected with resolve guidance",
    r.success == false and r.error:find("search", 1, true) ~= nil
    and r.error:find("resolve", 1, true) ~= nil, r.error)

-- 422 → typed classification (generic branch)
mock_add({
    matcher = function(url) return url:find("/api/v1/accounts/", 1, true) ~= nil end,
    respond = function()
        return { status = 422, headers = {}, body = '{"error":"Validation failed"}' }
    end
})
r = call("account_statuses", { account_id = "123" })
check("422 typed as unsupported_query",
    r.success == false and r.error_type == "unsupported_query"
    and r.http_status == 422, tostring(r.error_type))
check("422 error is classified advice, not body echo",
    r.error:find("unsupported on this node", 1, true) ~= nil
    and r.error:find("Validation failed", 1, true) == nil, r.error)

-- ---------------------------------------------------------------------------
print("== #145: public_timeline + typed 422 ==")
mock_clear()
reset_config()
mock_add({
    matcher = function(url) return url:find("/api/v1/timelines/public", 1, true) ~= nil end,
    respond = function()
        return { status = 200, headers = {},
            body = json.encode({
                { id = "7001", created_at = "2026-10-12T10:00:00.000Z",
                  content = "<p>federated post</p>", url = "https://other.example/@x/7001",
                  visibility = "public",
                  account = { acct = "x@other.example", display_name = "X",
                    url = "https://other.example/@x" } }
            }) }
    end
})
r = call("public_timeline", { ["local"] = true })
check("public_timeline success", r.success == true, r.error)
check("local=true passed",
    all_urls[#all_urls]:find("local=true", 1, true) ~= nil, all_urls[#all_urls])
check("timeline statuses shaped with spine",
    r.statuses[1].author == "x@other.example" and r.statuses[1].text == "federated post",
    tostring(r.statuses[1].text))
check("no Link header → has_more false", r.has_more == false)

-- THE live case from Buffett's node: timeline surface rejected with 422 →
-- typed error + guided fallback, never a generic failure
mock_add({
    matcher = function(url) return url:find("/api/v1/timelines/public", 1, true) ~= nil end,
    respond = function()
        return { status = 422, headers = {}, body = '{"error":"Validation failed"}' }
    end
})
r = call("public_timeline", {})
check("timeline 422 typed as timeline_unavailable",
    r.success == false and r.error_type == "timeline_unavailable"
    and r.http_status == 422, tostring(r.error_type))
check("timeline 422 advice points at account_statuses fallback",
    r.error:find("account_statuses", 1, true) ~= nil, r.error)

-- ---------------------------------------------------------------------------
-- #405: send_media against Mastodon's real answers. Mastodon's media JSON
-- carries NO `status` field (v4.1.0 through v5.0.0); readiness is the HTTP
-- status. POST /api/v2/media answers 200 when the file was processed during
-- the upload (images) and 202 when processing is deferred (video, GIFV,
-- audio). GET /api/v1/media/<id> answers 206 until processing is complete,
-- 200 once it is, and 422 when it failed.
-- ---------------------------------------------------------------------------
print("== send_media: two-phase upload → poll → post ==")
reset_config()
uploads = {}
mock_upload_responder = nil

-- A small model of the server. media_plan[n] is the script for upload
-- number n: upload = { status, body } and polls = { { status, body }, ... }
-- (the last poll answer repeats). Without a plan the server answers an
-- image processed during the upload: 200, then 200 on every poll.
local media_plan, media_seen = {}, {}
local BACKOFF_KEY = "channels." .. PID .. ".backoff_until"
local function attachment(id, mtype, url, description)
    return { id = id, type = mtype, url = url, preview_url = url,
             description = description, blurhash = "LEHV6nWB2yk8pyo0adR*.7kCMdnj" }
end
local function ready_image(id)
    return attachment(id, "image", "https://files.example/" .. id .. "/original.png")
end
local function answer(status, body)
    return { status = status, headers = {},
             body = type(body) == "string" and body or json.encode(body) }
end
mock_upload_responder = function(n)
    local plan = media_plan[n]
    if plan and plan.upload then return plan.upload end
    return answer(200, ready_image(tostring(5000 + n)))
end
-- media poll route: mock dispatch is LAST MATCH WINS — registered here
-- (late) so the file's catch-all route can't shadow it
mock_add({
    matcher = function(url) return url:find("/api/v1/media/", 1, true) ~= nil end,
    respond = function(url)
        local id = url:match("/api/v1/media/(.+)$")
        local n = tonumber(id) - 5000
        media_seen[n] = (media_seen[n] or 0) + 1
        local plan = media_plan[n]
        local scripted = plan and plan.polls
            and plan.polls[math.min(media_seen[n], #plan.polls)] or nil
        return scripted or answer(200, ready_image(id))
    end
})
-- dedicated phase-3 capture: mock dispatch is LAST MATCH WINS, so this
-- late-added route wins over earlier scenario mocks for /api/v1/statuses
local send_posts = {}
mock_add({
    matcher = function(url) return url:find("/api/v1/statuses", 1, true) ~= nil
        and not url:find("/context", 1, true) end,
    respond = function(url, headers, body)
        send_posts[#send_posts + 1] = { url = url, headers = headers, body = body }
        local data = body and json.decode(body) or {}
        return answer(200, {
            id = "7001",
            url = "https://mastodon.social/@agent/7001",
            content = data.status or "",
            visibility = data.visibility or "public"
        })
    end
})
local function media_reset()
    uploads = {}
    media_plan, media_seen = {}, {}
    sleep_calls, sleep_ms = 0, {}
    config_store[BACKOFF_KEY] = ""
    config_store["channels." .. PID .. ".consecutive_errors"] = "0"
end
local function sleep_total_ms()
    local total = 0
    for _, ms in ipairs(sleep_ms) do total = total + ms end
    return total
end
local function sleep_longest_ms()
    local longest = 0
    for _, ms in ipairs(sleep_ms) do if ms > longest then longest = ms end end
    return longest
end
local n_posts

-- image: processed during the upload, ready at the first poll
media_reset()
r = call("send_media", {
    text = "two cats, one toot",
    _media_files = {
        { path = "/data/media/ab/cd/abcd.png", filename = "cat1.png", mime = "image/png", alt_text = "a cat" },
        { path = "/data/media/ef/01/ef01.jpg", filename = "cat2.jpg", mime = "image/jpeg" }
    }
})
check("send_media success", r.success == true, r.error)
check("two media uploaded", #uploads == 2, tostring(#uploads))
check("upload url is v2 media", uploads[1].url:find("/api/v2/media", 1, true) ~= nil)
check("upload carries bearer", (uploads[1].opts.headers or {})["Authorization"] == "Bearer test-token-123")
check("alt text rides description field", uploads[1].opts.fields.description == "a cat")
check("no alt text -> no description", uploads[2].opts.fields.description == nil)
check("file part path", uploads[1].opts.files[1].path == "/data/media/ab/cd/abcd.png")
check("file part mime", uploads[2].opts.files[1].mime == "image/jpeg")
check("media_ids on posted status", #send_posts == 1, tostring(#send_posts))
local send_body = (send_posts[1] and json.decode(send_posts[1].body)) or {}
local posted_ids = send_body.media_ids or {}
check("posted both ids", #posted_ids == 2
    and posted_ids[1] == "5001" and posted_ids[2] == "5002",
    send_posts[1] and send_posts[1].body)
check("text rides status", send_body.status == "two cats, one toot")
check("visibility default public", send_body.visibility == "public")
check("post id surfaced", r.post_id ~= nil, tostring(r.url))
check("ready media is polled once (its JSON has no status field)",
    media_seen[1] == 1 and media_seen[2] == 1,
    tostring(media_seen[1]) .. "/" .. tostring(media_seen[2]) .. " polls")
check("no sleep when the first poll is ready", sleep_calls == 0, tostring(sleep_calls))

-- deferred processing (video, GIFV, audio): the upload answers 202 and the
-- poll answers 206 until the server has finished
media_reset()
media_plan[1] = {
    upload = answer(202, attachment("5001", "video", nil)),
    polls = { answer(206, attachment("5001", "video", nil)),
              answer(206, attachment("5001", "video", nil)),
              answer(200, attachment("5001", "video", "https://files.example/5001/original.mp4")) }
}
n_posts = #send_posts
r = call("send_media", { text = "clip", _media_files = { { path = "/v.mp4", mime = "video/mp4" } } })
check("a 202 upload is accepted", r.success == true, r.error)
check("206 is polled until 200", media_seen[1] == 3, tostring(media_seen[1]))
check("paced between polls (2 sleeps / 3 polls)", sleep_calls == 2, tostring(sleep_calls))
check("the id comes from the 202 body", #send_posts == n_posts + 1
    and ((json.decode(send_posts[#send_posts].body) or {}).media_ids or {})[1] == "5001",
    send_posts[#send_posts] and send_posts[#send_posts].body)

-- the server reports a processing failure as 422 with an error text
media_reset()
media_plan[1] = { polls = { answer(422, '{"error":"Error processing thumbnail for uploaded media"}') } }
n_posts = #send_posts
r = call("send_media", { _media_files = { { path = "/broken.png" } } })
check("a 422 poll is a processing failure", r.success == false
    and r.error:find("media processing failed", 1, true) ~= nil, r.error)
check("the server's error text is carried", r.success == false
    and r.error:find("Error processing thumbnail for uploaded media", 1, true) ~= nil, r.error)
check("the failure names the poll status", r.success == false
    and r.error:find("422", 1, true) ~= nil, r.error)
check("a 422 poll is not retried", media_seen[1] == 1 and sleep_calls == 0,
    tostring(media_seen[1]) .. " polls, " .. tostring(sleep_calls) .. " sleeps")
check("nothing posted on a processing failure", #send_posts == n_posts, tostring(#send_posts))

-- a poll the token may not make does not get better by polling
media_reset()
media_plan[1] = { polls = { answer(403, '{"error":"Your access token lacks the necessary scopes for this request"}') } }
n_posts = #send_posts
r = call("send_media", { _media_files = { { path = "/a.png" } } })
check("a 403 poll fails loud", r.success == false
    and r.error:find("403", 1, true) ~= nil and r.error:find("scopes", 1, true) ~= nil, r.error)
check("a 403 poll is not retried", media_seen[1] == 1 and sleep_calls == 0,
    tostring(media_seen[1]) .. " polls, " .. tostring(sleep_calls) .. " sleeps")
check("nothing posted on a refused poll", #send_posts == n_posts, tostring(#send_posts))

-- never processed: bounded and paced, and the error says what the server answered
media_reset()
media_plan[1] = {
    upload = answer(202, attachment("5001", "video", nil)),
    polls = { answer(206, attachment("5001", "video", nil)) }
}
n_posts = #send_posts
r = call("send_media", { _media_files = { { path = "/slow.mp4" } } })
check("unprocessed aborts", r.success == false and r.error:find("media not processed", 1, true) ~= nil, r.error)
check("the abort names the last poll status (206)", r.success == false
    and r.error:find("206", 1, true) ~= nil, r.error)
check("the abort names file and id", r.success == false
    and r.error:find("file 1", 1, true) ~= nil
    and r.error:find("5001", 1, true) ~= nil, r.error)
check("abort after the full budget (59 sleeps / 60 polls)", sleep_calls == 59 and media_seen[1] == 60,
    tostring(sleep_calls) .. " sleeps, " .. tostring(media_seen[1]) .. " polls")
check("the wait asked for is at least a minute (it used to be about nine seconds)",
    sleep_total_ms() >= 60000, tostring(sleep_total_ms()) .. " ms")
check("no single sleep beyond the kernel's 10 s cap", sleep_longest_ms() <= 10000,
    tostring(sleep_longest_ms()) .. " ms")
check("abort posts nothing", #send_posts == n_posts, tostring(#send_posts))

-- a transient poll error is retried within the budget
media_reset()
media_plan[1] = { polls = { answer(502, "Bad Gateway"), answer(200, ready_image("5001")) } }
r = call("send_media", { _media_files = { { path = "/c.png" } } })
check("a 502 poll is retried", r.success == true, r.error)
check("502 then 200: 2 polls, 1 sleep", media_seen[1] == 2 and sleep_calls == 1,
    tostring(media_seen[1]) .. " polls, " .. tostring(sleep_calls) .. " sleeps")

-- a poll that gets no answer at all (transport) is retried the same way
local NO_ANSWER = { status = 0, headers = {}, body = "", error = "connection reset by peer" }
media_reset()
media_plan[1] = { polls = { NO_ANSWER, answer(200, ready_image("5001")) } }
r = call("send_media", { _media_files = { { path = "/flaky.png" } } })
check("a poll with no answer is retried", r.success == true, r.error)
check("no answer then 200: 2 polls, 1 sleep", media_seen[1] == 2 and sleep_calls == 1,
    tostring(media_seen[1]) .. " polls, " .. tostring(sleep_calls) .. " sleeps")
media_reset()
media_plan[1] = { polls = { NO_ANSWER } }   -- never an answer
n_posts = #send_posts
r = call("send_media", { _media_files = { { path = "/down.png" } } })
check("no answer at all aborts within the budget", r.success == false and media_seen[1] == 60,
    tostring(media_seen[1]) .. " polls")
check("that abort carries the transport error", r.success == false
    and r.error:find("connection reset by peer", 1, true) ~= nil, r.error)
check("nothing posted when no answer ever came", #send_posts == n_posts, tostring(#send_posts))

-- an active rate-limit backoff: nothing leaves. (Two days ahead, so it reads
-- as active whatever the test machine's clock and zone are.)
media_reset()
config_store[BACKOFF_KEY] = os.date("!%Y-%m-%dT%H:%M:%SZ", os.time() + 172800)
n_posts = #send_posts
r = call("send_media", { _media_files = { { path = "/d.png" } } })
check("a backoff aborts without posting", r.success == false and #send_posts == n_posts, r.error)
check("the abort names the backoff", r.success == false
    and r.error:find("rate limited", 1, true) ~= nil, r.error)
check("nothing uploaded during a backoff", #uploads == 0, tostring(#uploads))
check("no poll request leaves during a backoff", media_seen[1] == nil, tostring(media_seen[1]))

-- a 429 during the wait: the adapter has saved its backoff, so the wait
-- stops at once and says so
media_reset()
media_plan[1] = { polls = { answer(429, '{"error":"Too many requests"}') } }
n_posts = #send_posts
r = call("send_media", { _media_files = { { path = "/busy.png" } } })
check("a 429 poll aborts at once", r.success == false and media_seen[1] == 1 and sleep_calls == 0,
    tostring(media_seen[1]) .. " polls, " .. tostring(sleep_calls) .. " sleeps")
check("the abort names the rate limit and its status", r.success == false
    and r.error:find("rate limited", 1, true) ~= nil
    and r.error:find("429", 1, true) ~= nil, r.error)
check("nothing posted after a 429 poll", #send_posts == n_posts, tostring(#send_posts))

-- a server that does send a `status` field is still understood
media_reset()
media_plan[1] = { polls = { answer(200, { id = "5001", status = "failed" }) } }
n_posts = #send_posts
r = call("send_media", { _media_files = { { path = "/e.png" } } })
check("a legacy status=failed is a processing failure", r.success == false
    and r.error:find("media processing failed", 1, true) ~= nil, r.error)
check("nothing posted on a legacy failure", #send_posts == n_posts, tostring(#send_posts))
media_reset()
media_plan[1] = { polls = { answer(200, { id = "5001", status = "processing" }) } }
r = call("send_media", { _media_files = { { path = "/g.png" } } })
check("a legacy status=processing is still waited for", r.success == false
    and r.error:find("media not processed", 1, true) ~= nil and media_seen[1] == 60,
    tostring(media_seen[1]) .. " polls")
media_reset()
media_plan[1] = { polls = { answer(200, { id = "5001", status = "processed" }) } }
r = call("send_media", { _media_files = { { path = "/f.png" } } })
check("a legacy status=processed is ready", r.success == true, r.error)

-- limit: 5 files rejected before any upload
media_reset()
r = call("send_media", { _media_files = { {}, {}, {}, {}, {} } })
check("5 files rejected", r.success == false and r.error:find("too many attachments") ~= nil, r.error)
check("nothing uploaded on limit reject", #uploads == 0)

-- upload failure: loud, per-file position
media_reset()
media_plan[2] = { upload = answer(422, '{"error":"file too large"}') }
r = call("send_media", { _media_files = { { path = "/x.png" }, { path = "/y.png" } } })
check("upload failure loud", r.success == false and r.error:find("media upload failed %(422%)") ~= nil, r.error)
check("failure names file position", r.success == false and r.error:find("file 2/2") ~= nil, r.error)
check("no poll after a failed upload", media_seen[1] == nil, tostring(media_seen[1]))

-- a 2xx upload without an id has nothing to poll
media_reset()
media_plan[1] = { upload = answer(202, "{}") }
r = call("send_media", { _media_files = { { path = "/noid.png" } } })
check("an upload without an id is loud", r.success == false and r.error:find("no id", 1, true) ~= nil, r.error)

-- a later file failing in the poll leaves no partial status either
media_reset()
media_plan[2] = { polls = { answer(422, '{"error":"Error processing thumbnail for uploaded media"}') } }
n_posts = #send_posts
r = call("send_media", { _media_files = { { path = "/ok.png" }, { path = "/bad.png" } } })
check("a failure on file 2 names file 2", r.success == false
    and r.error:find("file 2", 1, true) ~= nil, r.error)
check("file 1 was polled first", media_seen[1] == 1 and media_seen[2] == 1,
    tostring(media_seen[1]) .. "/" .. tostring(media_seen[2]) .. " polls")
check("no partial status when a later file fails", #send_posts == n_posts, tostring(#send_posts))

-- ---------------------------------------------------------------------------
print("== plain-text wire (#351) ==")
-- ---------------------------------------------------------------------------
-- Mastodon's `status` is PLAIN TEXT: the server escapes it and wraps the
-- paragraphs itself, so markup sent as text is displayed literally. With
-- the shared renderer present (the per-agent VM shape the kernel produces),
-- the adapter flattens its HTML render before the send. Every other section
-- of this harness runs WITHOUT the renderer and exercises only the raw
-- fallback covered at the bottom of this section.

local LIMIT = 500   -- instance endpoint 404s below -> adapter default
local LONG_URL = "https://example.com/" .. string.rep("b", 100) .. "/end"

-- Model of Mastodon's StatusLengthValidator: every URL counts as 23
-- characters, everything else counts by codepoint.
local URL_PAT = "https?://[^%s<>\"()]+"
local function server_count(s)
    local n = 0
    for _ in s:gmatch(URL_PAT) do n = n + 23 end
    local rest = s:gsub(URL_PAT, "")
    return n + utf8.len(rest)
end
local function first_body()
    return #posted >= 1 and json.decode(posted[1].body) or {}
end
local function only_status()
    if #posted ~= 1 then return nil end
    return json.decode(posted[1].body).status
end

mock_clear()
posted = {}
mock_add({
    matcher = function(url) return url:find("/api/v1/statuses", 1, true) ~= nil
        and not url:find("/context", 1, true) end,
    respond = function(url, headers, body)
        posted[#posted + 1] = { url = url, headers = headers, body = body }
        local data = body and json.decode(body) or {}
        return {
            status = 200, headers = {},
            body = json.encode({
                id = tostring(3000 + #posted),
                url = "https://mastodon.social/@agent/" .. tostring(3000 + #posted),
                content = data.status or ""
            })
        }
    end
})
-- Char limit fetch: both endpoints 404 -> adapter defaults to 500
mock_add({
    matcher = function(url) return url:find("/api/v%d/instance", 1, false) ~= nil end,
    respond = function() return { status = 404, headers = {}, body = '{}' } end
})
reset_config()

dofile("scripts/markdown.lua")
check("markdown renderer present for this section", type(markdown) == "table")

r = call("post", { content = "# Title\n\nSome **bold**, *italic* and `code` with a [link](https://example.com/x)." })
local s = only_status()
check("markdown -> plain text on the wire", r.success == true
    and s == "Title\n\nSome bold, italic and code with a link (https://example.com/x).", s)
check("no markup on the wire", s ~= nil
    and s:find("<", 1, true) == nil and s:find("&lt;", 1, true) == nil, s)

posted = {}
r = call("reply", { status_id = "7777", content = "**bold** reply" })
check("reply seam: plain text, still chained", r.success == true
    and first_body().status == "bold reply" and first_body().in_reply_to_id == "7777",
    first_body().status)

posted = {}
r = call("post", { content = 'a < b & c > d; &lt;kept&gt; &amp;amp; "q"' })
s = only_status()
check("entities decode once to the typed characters", r.success == true
    and s == 'a < b & c > d; &lt;kept&gt; &amp;amp; "q"', s)

posted = {}
r = call("post", { content = "- alpha\n- beta\n\n```lua\nlocal x = 1\nlocal y = 2\n```" })
s = only_status()
check("list and code lines survive as line breaks", r.success == true
    and s == "• alpha\n• beta\n\nlocal x = 1\nlocal y = 2", s)

posted = {}
r = call("post", { content = "[https://example.com/a](https://example.com/a) trailing" })
s = only_status()
check("url used as its own label stays bare", r.success == true
    and s == "https://example.com/a trailing", s)

posted = {}
r = call("post", { content = '[Tom & "Jerry"](https://example.com/b)' })
s = only_status()
check("link label entities decode", r.success == true
    and s == 'Tom & "Jerry" (https://example.com/b)', s)

posted = {}
r = call("post", { content = "ping @peer@inst.example about #animus today" })
s = only_status()
check("mention and hashtag pass through as text for the server to link",
    r.success == true and s == "ping @peer@inst.example about #animus today", s)

-- Link-heavy text: far over the limit in raw bytes, under it in the
-- server's count (23 per URL) -> ONE toot.
local heavy = ""
for i = 1, 4 do heavy = heavy .. "See [ref " .. i .. "](" .. LONG_URL .. ") for detail.\n\n" end
heavy = heavy .. string.rep("word ", 40)
posted = {}
r = call("post", { content = heavy })
s = only_status()
check("weighted: link-heavy text within the server count is one toot",
    r.success == true and s ~= nil and #s > LIMIT and server_count(s) <= LIMIT,
    "posts=" .. #posted .. " bytes=" .. tostring(s and #s)
        .. " count=" .. tostring(s and server_count(s)))

-- Over the limit in the server's count too -> a thread in which every
-- toot fits that count and no link is cut, lost or duplicated.
local threaded = ""
for i = 1, 6 do
    threaded = threaded .. "Point " .. i .. ": see [ref " .. i .. "](" .. LONG_URL
        .. ") for the full write-up.\n\n"
end
threaded = threaded .. string.rep("trailing words here ", 20)
posted = {}
r = call("post", { content = threaded })
local all_fit, links_whole, clean, total_links = true, true, true, 0
for _, p in ipairs(posted) do
    local part = json.decode(p.body).status
    if server_count(part) > LIMIT then all_fit = false end
    if part:find("\1", 1, true) or part:find("\2", 1, true) then clean = false end
    -- every URL prefix must belong to a COMPLETE url
    local whole = select(2, part:gsub(LONG_URL, ""))
    if select(2, part:gsub("https://example.com/b", "")) ~= whole then links_whole = false end
    total_links = total_links + whole
end
check("threading with links: splits, every toot within the server count",
    r.success == true and #posted >= 2 and all_fit,
    "posts=" .. #posted .. " err=" .. tostring(r.error))
check("threading with links: links ride whole, none lost or duplicated",
    links_whole and clean and total_links == 6,
    "links=" .. total_links .. " whole=" .. tostring(links_whole) .. " clean=" .. tostring(clean))
check("threading with links: chained to the first toot",
    first_body().in_reply_to_id == nil
        and json.decode(posted[2].body).in_reply_to_id == "3001",
    posted[2] and json.decode(posted[2].body).in_reply_to_id)

-- Raw fallback: with NO renderer the bytes go out untouched. They are not
-- renderer HTML, so nothing may be stripped or decoded.
markdown = nil
posted = {}
local raw = "**bold** <b>x</b> &lt;raw&gt; &amp; [not a link](https://e.example/x)"
r = call("post", { content = raw })
s = only_status()
check("raw fallback: bytes untouched, nothing stripped or decoded",
    r.success == true and s == raw, s)

-- A renderer that throws degrades to the raw bytes and says so.
markdown = { render_mastodon = function() error("renderer exploded") end }
posted = {}
log_lines = {}
r = call("post", { content = "**still raw** <i>tag</i>" })
s = only_status()
local warned = false
for _, l in ipairs(log_lines) do
    if l:find("markdown render failed", 1, true) then warned = true end
end
check("renderer failure: raw bytes, loud warning",
    r.success == true and s == "**still raw** <i>tag</i>" and warned, s)
markdown = nil

-- ---------------------------------------------------------------------------
print("== handler contract ==")
r = registration.handler({})
check("missing action rejected", r.success == false and r.error:find("action is required") ~= nil)
r = call("frobnicate")
check("unknown action rejected", r.success == false and r.error:find("unknown action") ~= nil)

-- ---------------------------------------------------------------------------
print("")
print(("RESULT: %d passed, %d failed"):format(PASS, FAIL))
if #failures > 0 then
    print("Failures:")
    for _, f in ipairs(failures) do print("  - " .. f) end
    os.exit(1)
end
os.exit(0)