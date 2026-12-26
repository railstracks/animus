-- ============================================================================
-- mattermost-adapter-test.lua — fixture test harness for scripts/mattermost.lua
-- Issue #411. Run from the repo root:  lua tests/mattermost-adapter-test.lua
--
-- Mocks the kernel contract the way LuaState provides it (animus.http_*,
-- config, json, log), loads the REAL adapter, and drives it against answers
-- shaped like mattermost-server v11.7.18's:
--   * registration, and that actions, schema and handler agree
--   * addressing: platform_id must name a mattermost channel; a missing
--     server_url or token means nothing is sent at all
--   * verify: identity cache, credential rotation, the post-size limit
--   * rate limit: 429/503, a persisted backoff, the ladder, expiry
--   * error shaping: AppError id + status, a raising transport, strict codes
--   * post/reply: split at natural boundaries and never trim, thread
--     chaining, the character boundary at a hard break, reply roots —
--     and a failed send answers a failure table, never nil
--   * poll: baseline, watermark + boundary, what counts as addressed, the
--     scan cap, a float-encoded cursor
--   * read, react, unreact, delete_post, send_media, join, leave,
--     list_channels
--
-- Where the fixtures come from:
--   * The 401 body is a captured answer of a live v11.7.18 (2026-12-24, no
--     credential), request_id dropped.
--   * Error IDs and the 429 body were read in the server's source at the
--     tag: api4/post.go, api4/channel.go, app/app-post.go, api4/ratelimit.go.
--   * Everything else is built from the model structs' JSON tags.
--   * Message WORDINGS are stand-ins unless marked as captured; ids that
--     start with "harness." belong to this file alone.
--
-- Two mocks differ from the mastodon harness ON PURPOSE:
--   * config.get returns "" for a key that was never set. That is what the
--     kernel does; a nil-returning mock hides a whole family of bugs.
--   * routes know the HTTP method, so a DELETE and a GET on one path differ.
--
-- NO live server: every request hits a route table.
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

-- config: the kernel's config.get returns "" for a key that was never set —
-- never nil, so `value or default` never fires there. The mock does the
-- same ON PURPOSE.
local config_store = {}
config = {
    get = function(k)
        local v = config_store[k]
        if v == nil then return "" end
        return v
    end,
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
-- Fixtures
-- ---------------------------------------------------------------------------

-- A Mattermost id: 26 lowercase letters and digits (model.NewId()).
local function mkid(tag, n)
    local base = (tag:lower():gsub("[^%a%d]", "")):sub(1, 12)
    local num = tostring(n)
    return base .. string.rep("0", 26 - #base - #num) .. num
end
local function P(n) return mkid("post", n) end
local function F(n) return mkid("file", n) end

local ME_ID, ME2_ID, U1_ID, U2_ID = mkid("user", 1), mkid("user", 2), mkid("user", 3), mkid("user", 4)
local TEAM, TEAM2 = mkid("team", 1), mkid("team", 2)
local CH_DM, CH_EMPTY, CH_DEV, CH_TOWN = mkid("chan", 1), mkid("chan", 2), mkid("chan", 3), mkid("chan", 4)
local CH_G1, CH_G2, CH_ANN = mkid("chan", 5), mkid("chan", 6), mkid("chan", 7)

local NOW = 1769999999999                 -- a fixed server clock, in ms
local PID = "mattermost:TEST"
local BASE = "https://chat.example.com"
local TOKEN_A, TOKEN_B = "token-account-a", "token-account-b"
local TOKEN_OLD = "token-account-a-revoked"   -- a third token, for the 401 test

-- User records (model/user.go's tags). The e-mail addresses are here to
-- prove they stay out of every result.
local USERS = {
    [ME_ID]  = { id = ME_ID, username = "kestrelbot", nickname = "", first_name = "Kestrel",
                 last_name = "Bot", roles = "system_user", is_bot = false,
                 email = "kestrelbot@example.invalid" },
    [ME2_ID] = { id = ME2_ID, username = "otherbot", nickname = "", first_name = "",
                 last_name = "", roles = "system_user", is_bot = true,
                 email = "otherbot@example.invalid" },
    [U1_ID]  = { id = U1_ID, username = "melvin", nickname = "Mel", first_name = "",
                 last_name = "", roles = "system_admin", is_bot = false,
                 email = "u1@example.invalid" },
    [U2_ID]  = { id = U2_ID, username = "devex", nickname = "", first_name = "Dev",
                 last_name = "Ex", roles = "system_user", is_bot = true,
                 email = "u2@example.invalid" },
}
local TEAMS = {
    { id = TEAM, name = "steadyfort", display_name = "Steadyfort" },
    { id = TEAM2, name = "lab", display_name = "Lab" },
}
local function channel(id, name, ctype, team_id, display_name)
    return { id = id, name = name, display_name = display_name or "", type = ctype,
             team_id = team_id, total_msg_count = 0 }
end
-- Exactly as GET /users/{id}/channels lists them for this account.
local MEMBER_CHANNELS = {
    channel(CH_TOWN, "town-square", "O", TEAM),
    channel(CH_DEV, "release", "P", TEAM),
    channel(CH_EMPTY, "quiet", "O", TEAM),
    channel(CH_G1, "general", "O", TEAM),
    channel(CH_G2, "general", "O", TEAM2),
    channel(CH_DM, ME_ID .. "_" .. U1_ID, "D", "", "melvin"),
}

-- A Post as the server encodes it (model/post.go's tags).
local function post(n, user_id, channel_id, message, at, extra)
    extra = extra or {}
    return {
        id = P(n), create_at = at, update_at = extra.update_at or at,
        edit_at = extra.edit_at or 0, delete_at = extra.delete_at or 0, is_pinned = false,
        user_id = user_id, channel_id = channel_id, root_id = extra.root_id or "",
        original_id = "", message = message, type = extra.type or "",
        props = {}, hashtags = "", file_ids = extra.file_ids or {},
        reply_count = extra.reply_count or 0, metadata = extra.metadata,
    }
end

-- A PostList: posts keyed by id; `order` newest first, as the server pages.
local function post_list(posts, order)
    local out = { order = order or {}, posts = {} }
    for _, p in ipairs(posts) do out.posts[p.id] = p end
    if not order then
        for i = #posts, 1, -1 do out.order[#out.order + 1] = posts[i].id end
    end
    return json.encode(out)
end

local function resp(status, body, headers)
    return { status = status, body = body, headers = headers or {} }
end
-- An AppError: the shape of every error answer (model/app_error.go).
local function app_error(status, id, message, headers)
    return resp(status, json.encode({ id = id, message = message, detailed_error = "",
        request_id = "", status_code = status }), headers)
end
-- GET /api/v4/users/me's answer to an absent token, captured; the mock
-- answers a revoked token the same way.
local function captured_401()
    return resp(401, '{"id":"api.context.session_expired.app_error","message":"Invalid or expired session, please login again.","detailed_error":"","request_id":"","status_code":401}')
end
local function bearer(headers) return (headers.Authorization or ""):match("^Bearer (.+)$") end

-- ---------------------------------------------------------------------------
-- Mock HTTP server
-- ---------------------------------------------------------------------------

-- A route is { method = "GET"|"POST"|"DELETE"|nil (any), match, respond }.
-- LAST MATCH WINS: a test adds a route over the default server's.
local routes, calls = {}, {}
local every, every_upload = {}, {}       -- every request of the whole run
local raise_with = nil                   -- make the transport raise (an SSRF block does)

local function mock_add(route) routes[#routes + 1] = route end
-- Drop every route: the default server is installed over an empty table.
local function mock_clear() routes = {} end

local function path_segments(url)
    -- A request arrives as a full URL and a shape as a path: the scheme and
    -- host are not path.
    local path = url:match("^[a-z][%w+.-]*://[^/?#]*(/[^?]*)") or url:match("^/[^?]*") or ""
    local out = {}
    for seg in path:gmatch("[^/]+") do out[#out + 1] = seg end
    return out
end

local function query(url)
    local out = {}
    for name, value in (url:match("%?(.*)$") or ""):gmatch("([^&=]+)=([^&]*)") do
        out[name] = value
    end
    return out
end

-- Register a route for a shape such as "/api/v4/posts/{post_id}"; a {name}
-- segment captures and reaches the responder as caps.name.
local function on(method, shape, respond)
    local want = path_segments(shape)
    mock_add({
        method = method,
        match = function(url)
            local got = path_segments(url)
            if #got ~= #want then return false end
            for i = 1, #want do
                if want[i]:sub(1, 1) ~= "{" and want[i] ~= got[i] then return false end
            end
            return true
        end,
        respond = function(url, headers, body)
            local caps, got = {}, path_segments(url)
            for i = 1, #want do
                if want[i]:sub(1, 1) == "{" then caps[want[i]:sub(2, -2)] = got[i] end
            end
            return respond(url, headers, body, caps)
        end
    })
end

local function mock_dispatch(method, url, opts)
    if raise_with then
        local msg = raise_with
        raise_with = nil
        error(msg, 0)                  -- no position prefix: the message as raised
    end
    opts = opts or {}
    local c = { method = method, url = url, headers = opts.headers or {}, body = opts.body }
    calls[#calls + 1] = c
    every[#every + 1] = c
    local matched = nil
    for _, route in ipairs(routes) do
        if (route.method == nil or route.method == method) and route.match(url, c.headers, c.body) then
            matched = route
        end
    end
    if matched then return matched.respond(url, c.headers, c.body) end
    return resp(404, '{"id":"harness.unrouted.app_error","message":"the harness has no route for this request","status_code":404}')
end

animus = {}
function animus.http_get(url, opts) return mock_dispatch("GET", url, opts) end
function animus.http_post(url, opts) return mock_dispatch("POST", url, opts) end
function animus.http_delete(url, opts) return mock_dispatch("DELETE", url, opts) end

-- The upload seam (file bytes never enter Lua). Defaults to Mattermost's 201:
-- one file_infos entry per part, client_ids in order (FileUploadResponse).
local uploads = {}
local upload_responder = nil
function animus.http_upload(url, opts)
    if raise_with then
        local msg = raise_with
        raise_with = nil
        error(msg, 0)
    end
    local u = { url = url, opts = opts }
    uploads[#uploads + 1] = u
    every_upload[#every_upload + 1] = u
    if upload_responder then return upload_responder(#uploads, url, opts) end
    local infos, client_ids = {}, {}
    for i, f in ipairs(opts.files or {}) do
        infos[i] = { id = F(i), name = f.filename, size = 1024, mime_type = f.mime }
        client_ids[i] = tostring(i)
    end
    return resp(201, json.encode({ file_infos = infos, client_ids = client_ids }))
end

-- ---------------------------------------------------------------------------
-- A default server
-- ---------------------------------------------------------------------------

local feed, known, client_config, post_status, post_error, next_post

local function new_state()
    feed = {
        [CH_TOWN] = {
            post(1, U1_ID, CH_TOWN, "welcome to the square", NOW - 5000),
            post(2, ME_ID, CH_TOWN, "I am here — say @kestrelbot to reach me", NOW - 4000),
            post(3, U2_ID, CH_TOWN, "deploying the build now", NOW - 3000),
            -- a mention older than any poll: backlog, not news
            post(4, U1_ID, CH_TOWN, "@kestrelbot status?", NOW - 2000),
            post(5, U1_ID, CH_TOWN, "the latest post before the first poll", NOW - 1000),
        },
        [CH_DM] = {}, [CH_EMPTY] = {}, [CH_DEV] = {}, [CH_G1] = {}, [CH_G2] = {},
    }
    known = {}
    client_config = { ActiveSearchBackend = "database", status = "OK" }
    post_status, post_error, next_post = 201, nil, 100
end

local function serve_default()
    mock_clear()

    on("GET", "/api/v4/users/me", function(url, headers)
        local token = bearer(headers)
        if token == TOKEN_A then return resp(200, json.encode(USERS[ME_ID])) end
        if token == TOKEN_B then return resp(200, json.encode(USERS[ME2_ID])) end
        return captured_401()
    end)
    on("POST", "/api/v4/users/ids", function(url, headers, body)
        -- a user the server does not return is simply absent
        local out = {}
        for _, id in ipairs(json.decode(body)) do
            if USERS[id] then out[#out + 1] = USERS[id] end
        end
        return resp(200, json.encode(out))
    end)
    on("GET", "/api/v4/users/{id}/channels", function()
        return resp(200, json.encode(MEMBER_CHANNELS))
    end)
    on("GET", "/api/v4/users/{id}/teams", function()
        return resp(200, json.encode(TEAMS))
    end)
    on("GET", "/api/v4/teams/name/{team}/channels/name/{channel}", function(url, headers, body, caps)
        if caps.team == "steadyfort" and caps.channel == "announcements" then
            return resp(200, json.encode(channel(CH_ANN, "announcements", "O", TEAM)))
        end
        return app_error(404, "harness.no_such_channel.app_error", "no such channel")
    end)
    on("GET", "/api/v4/config/client", function()
        return resp(200, json.encode(client_config))
    end)

    -- GET /channels/{id}/posts: paged (newest first), or filtered by since.
    -- The since filter is the store's — UpdateAt > since (post_store.go) —
    -- and a reply travels with its root.
    on("GET", "/api/v4/channels/{id}/posts", function(url, headers, body, caps)
        local all, q, picked = feed[caps.id] or {}, query(url), {}
        if q.since then
            local since, by_id, seen, out = tonumber(q.since), {}, {}, {}
            for _, p in ipairs(all) do by_id[p.id] = p end
            local function add(p)
                if p and not seen[p.id] then seen[p.id] = true; out[#out + 1] = p end
            end
            for _, p in ipairs(all) do
                if p.update_at > since then add(p) end
            end
            for _, p in ipairs(all) do
                if p.update_at > since then add(by_id[p.root_id]) end
            end
            picked = out
        else
            local per_page = tonumber(q.per_page) or 60
            local skip = (tonumber(q.page) or 0) * per_page   -- pages count from the newest
            for i = #all, 1, -1 do
                if #picked >= per_page then break end
                if skip > 0 then skip = skip - 1 else picked[#picked + 1] = all[i] end
            end
        end
        return resp(200, post_list(picked))
    end)
    on("POST", "/api/v4/posts", function(url, headers, body)
        if post_status ~= 201 then
            return app_error(post_status, post_error.id, post_error.message)
        end
        local data, n = json.decode(body), next_post
        next_post = n + 1
        return resp(201, json.encode(post(n, ME_ID, data.channel_id, data.message, NOW + n,
            { root_id = data.root_id or "", file_ids = data.file_ids })))
    end)
    local function find_post(id)
        for _, list in pairs(feed) do
            for _, p in ipairs(list) do if p.id == id then return p end end
        end
        return known[id]
    end
    on("GET", "/api/v4/posts/{id}", function(url, headers, body, caps)
        local p = find_post(caps.id)
        if p then return resp(200, json.encode(p)) end
        -- a post the store does not have: 404 with this id (app/app-post.go)
        return app_error(404, "app.post.get.app_error", "Post not found")
    end)
    on("GET", "/api/v4/posts/{id}/thread", function(url, headers, body, caps)
        local picked = {}
        local root = find_post(caps.id)
        if root then
            picked[1] = root
            for _, p in ipairs(feed[root.channel_id] or {}) do
                if p.root_id == caps.id then picked[#picked + 1] = p end
            end
        end
        return resp(200, post_list(picked))
    end)
    on("DELETE", "/api/v4/posts/{id}", function()
        return resp(200, '{"status":"OK"}')
    end)

    -- addChannelMember: idempotent (201 again), and a direct or group
    -- channel is refused (api4/channel.go).
    on("POST", "/api/v4/channels/{id}/members", function(url, headers, body, caps)
        for _, c in ipairs(MEMBER_CHANNELS) do
            if c.id == caps.id and (c.type == "D" or c.type == "G") then
                return app_error(400, "api.channel.add_user_to_channel.type.app_error",
                    "Cannot add a user to a direct channel")
            end
        end
        local data = json.decode(body)
        return resp(201, json.encode({ channel_id = caps.id, user_id = data.user_id,
            roles = "channel_user", last_viewed_at = 0, msg_count = 0, mention_count = 0,
            notify_props = {}, last_update_at = NOW }))
    end)
    -- removeChannelMember answers 200 with a status body.
    on("DELETE", "/api/v4/channels/{id}/members/{user}", function()
        return resp(200, '{"status":"OK"}')
    end)
    -- saveReaction answers 200 — also when the reaction already existed.
    on("POST", "/api/v4/reactions", function(url, headers, body)
        local data = json.decode(body)
        return resp(200, json.encode({ user_id = data.user_id, post_id = data.post_id,
            emoji_name = data.emoji_name, create_at = NOW }))
    end)
    on("DELETE", "/api/v4/users/{user}/posts/{post}/reactions/{emoji}", function()
        return resp(200, '{"status":"OK"}')
    end)
end

local function reset()
    config_store = {}
    config_store["channels." .. PID .. ".server_url"] = BASE
    config_store["channels." .. PID .. ".access_token"] = TOKEN_A
    new_state()
    serve_default()
    calls, uploads, log_lines = {}, {}, {}
    raise_with, upload_responder = nil, nil
end

-- ---------------------------------------------------------------------------
-- Load the REAL adapter (capture its registration)
-- ---------------------------------------------------------------------------

local registration = nil
animus.register_channel = function(spec) registration = spec end

reset()
dofile("scripts/mattermost.lua")

-- ---------------------------------------------------------------------------
-- Test helpers
-- ---------------------------------------------------------------------------

local function call(action, args)
    args = args or {}
    args.action = action
    args.platform_id = args.platform_id or PID
    return registration.handler(args)
end
-- A config key as the kernel would answer it: "" when it was never set.
local function cfg(key)
    local v = config_store["channels." .. PID .. "." .. key]
    if v == nil then return "" end
    return v
end
local function setcfg(key, value) config_store["channels." .. PID .. "." .. key] = value end

-- The requests made since the last reset: by method, and whose path starts
-- with `prefix` — a path shape, e.g. "/api/v4/posts", compared segment by
-- segment (a request is a full URL; the scheme and host are not path).
local function sent(method, prefix)
    local out = {}
    local want = prefix and path_segments(prefix) or nil
    for _, c in ipairs(calls) do
        local got, under = path_segments(c.url), (want == nil)
        if want and #got >= #want then
            under = true
            for i = 1, #want do
                if got[i] ~= want[i] then under = false break end
            end
        end
        if (method == nil or c.method == method) and under then
            out[#out + 1] = c
        end
    end
    return out
end
local function body_of(c) return json.decode(c.body) end
local function has_log(level, needle)
    for _, l in ipairs(log_lines) do
        if l:sub(1, #level + 2) == level .. ": " and l:find(needle, 1, true) then return true end
    end
    return false
end
local function all_of(t, fn)
    for _, v in ipairs(t) do if not fn(v) then return false end end
    return true
end
-- Strict UTF-8: every byte belongs to a well-formed sequence.
local function utf8_valid(s)
    local i, n = 1, #s
    while i <= n do
        local b, need = string.byte(s, i), 0
        if b < 0x80 then need = 0
        elseif b >= 0xC2 and b <= 0xDF then need = 1
        elseif b >= 0xE0 and b <= 0xEF then need = 2
        elseif b >= 0xF0 and b <= 0xF4 then need = 3
        else return false end
        for k = 1, need do
            local c = string.byte(s, i + k)
            if not c or c < 0x80 or c >= 0xC0 then return false end
        end
        i = i + need + 1
    end
    return true
end
-- The posts a send made, in order.
local function posted()
    local out = {}
    for _, c in ipairs(sent("POST", "/api/v4/posts")) do out[#out + 1] = body_of(c) end
    return out
end
local function messages_of(parts)
    local out = {}
    for i, p in ipairs(parts) do out[i] = p.message end
    return table.concat(out)
end
-- The parts of a split send, with the fence repair removed (a trailing
-- close on every part but the last, a leading reopen on every part but the
-- first) — which must give back the exact text.
local function unrepaired(parts)
    local out = {}
    for i, p in ipairs(parts) do
        local m = p.message
        if i > 1 then m = m:gsub("^```\n", "") end
        if i < #parts then m = m:gsub("\n```$", "") end
        out[i] = m
    end
    return table.concat(out)
end
-- "post…041,post…042" -> "41,42"
local function numbers_of(posts)
    local out = {}
    for i, p in ipairs(posts) do out[i] = tostring(tonumber(p.message_id:match("%d+$"))) end
    return table.concat(out, ",")
end
-- The last three characters of each record's id, comma-joined.
local function tails_of(list)
    local out = {}
    for i, v in ipairs(list) do out[i] = v.id:sub(-3) end
    return table.concat(out, ",")
end
local function busy_square()
    local T = CH_TOWN
    table.insert(feed[T], post(41, U1_ID, T, "hey @kestrelbot, ping", NOW + 100))
    table.insert(feed[T], post(42, U2_ID, T, "unrelated chatter", NOW + 200))
    table.insert(feed[T], post(43, ME_ID, T, "ping @kestrelbot myself", NOW + 300))
    table.insert(feed[T], post(44, U2_ID, T, "", NOW + 400, { type = "system_join_leave" }))
    table.insert(feed[T], post(45, U2_ID, T, "deleted later", NOW + 500,
        { delete_at = NOW + 600, update_at = NOW + 600 }))
    table.insert(feed[T], post(46, U2_ID, T, "@kestrelbot2 is someone else", NOW + 700))
    table.insert(feed[T], post(47, U2_ID, T, "write to bot@kestrelbot.example — that is not a mention", NOW + 800))
    table.insert(feed[T], post(48, U2_ID, T, "(@KestrelBot) case does not matter", NOW + 900))
    table.insert(feed[T], post(49, U1_ID, T, "@channel standup in five", NOW + 1000))
    table.insert(feed[T], post(50, U2_ID, T, "the build finished", NOW + 1100, { root_id = P(2) }))
    table.insert(feed[T], post(51, U1_ID, T, "a thread by melvin", NOW + 1200))
    table.insert(feed[T], post(52, U2_ID, T, "a reply in melvin's thread", NOW + 1300, { root_id = P(51) }))
    table.insert(feed[CH_DM], post(60, U1_ID, CH_DM, "psst — a direct message", NOW + 1400))
    table.insert(feed[CH_DEV], post(61, U2_ID, CH_DEV, "private chatter, no mention", NOW + 1500))
end

-- ---------------------------------------------------------------------------
print("== fixtures ==")
check("ids are 26 lowercase letters and digits",
    #ME_ID == 26 and #P(12345) == 26 and P(1) ~= P(100) and P(1):match("^[a-z0-9]+$") ~= nil)
check("the clock's milliseconds are exact as a Lua number", NOW == math.floor(NOW) and NOW + 1 == 1769999999000 + 1000)

-- ---------------------------------------------------------------------------
print("== registration ==")
check("adapter registered", registration ~= nil)
check("id = mattermost", registration.id == "mattermost")
check("name present", registration.name == "Mattermost")
check("capabilities = read, write, react", #registration.capabilities == 3
    and table.concat(registration.capabilities, ",") == "read,write,react")
check("12 actions declared", #registration.actions == 12, table.concat(registration.actions, ","))

local declared = {}
for _, a in ipairs(registration.actions) do declared[a] = true end
local schema_count = 0
for action, rows in pairs(registration.schema) do
    schema_count = schema_count + 1
    check("schema of '" .. action .. "' belongs to a declared action", declared[action] == true)
    check("schema of '" .. action .. "' is a list of parameter rows", type(rows) == "table", action)
    for _, row in ipairs(rows) do
        check("parameter '" .. action .. "." .. tostring(row.name) .. "' carries name/type/required/description",
            type(row.name) == "string" and type(row.type) == "string"
            and type(row.required) == "boolean" and type(row.description) == "string", action)
    end
end
check("every declared action has a schema block", schema_count == #registration.actions, schema_count)

reset()
for _, action in ipairs(registration.actions) do
    local ok, out = pcall(registration.handler, { action = action, platform_id = PID })
    check("handler routes '" .. action .. "'",
        ok and type(out) == "table"
        and not (type(out.error) == "string" and out.error:find("unknown action", 1, true)),
        ok and tostring(out.error) or tostring(out))
end
for _, action in ipairs({ "read", "post", "reply", "delete_post", "react", "unreact",
                          "send_media", "join", "leave" }) do
    local out = registration.handler({ action = action, platform_id = PID })
    check("'" .. action .. "' without its arguments is refused by the adapter itself",
        out.success == false and type(out.error) == "string", out.error)
end
check("no action is refused", registration.handler({ platform_id = PID }).error == "action is required")
check("an unknown action is refused",
    registration.handler({ action = "browse", platform_id = PID }).error == "unknown action: browse")

-- ---------------------------------------------------------------------------
print("== addressing and configuration ==")
local r

reset()
r = registration.handler({ action = "verify" })
check("a missing platform_id is refused, naming the form", r.success == false
    and r.error:find("platform_id is required", 1, true)
    and r.error:find("mattermost:<name>", 1, true), r.error)
r = registration.handler({ action = "verify", platform_id = "slack:work" })
check("another adapter's platform_id is refused", r.success == false
    and r.error:find("does not name a mattermost channel", 1, true), r.error)
r = registration.handler({ action = "verify", platform_id = "mattermost:" })
check("a platform_id without an instance is refused", r.success == false, r.error)
check("…and none of that reached the network", #calls == 0, #calls)

reset()
setcfg("server_url", "")
r = call("post", { channel_id = CH_TOWN, content = "hello" })
check("no server_url: not sent, and the error names the key", r.success == false
    and r.error == "post failed (not sent): no server_url configured for " .. PID
        .. " (set channels." .. PID .. ".server_url)", r.error)
check("no server_url: nothing reached the network", #calls == 0, #calls)
r = call("verify")
check("no server_url: every action fails the same way", r.success == false
    and r.error:find("failed (not sent): no server_url configured", 1, true), r.error)

reset()
setcfg("access_token", "")
r = call("react", { post_id = P(5), emoji = "eyes" })
check("no access_token: not sent, and the error names the key", r.success == false
    and r.error:find("failed (not sent): no access_token configured", 1, true)
    and r.error:find("channels." .. PID .. ".access_token", 1, true), r.error)
r = call("send_media", { channel_id = CH_TOWN, _media_files = { { path = "/data/a.png" } } })
check("no access_token: send_media fails the same way (nothing uploaded)", r.success == false
    and r.error:find("failed (not sent): no access_token configured", 1, true) and #uploads == 0, r.error)
check("no access_token: nothing reached the network", #calls == 0, #calls)

reset()
setcfg("server_url", BASE .. "/")
r = call("verify")
local doubled = 0
for _, c in ipairs(calls) do
    if c.url:find("//api", 1, true) then doubled = doubled + 1 end
end
check("a trailing slash on server_url is harmless", r.success == true and #calls > 0 and doubled == 0, r.error)
check("every request went under /api/v4 of the configured server",
    all_of(calls, function(c) return c.url:sub(1, #BASE + 8) == BASE .. "/api/v4/" end))

-- ---------------------------------------------------------------------------
print("== verify ==")
reset()
r = call("verify")
check("verify succeeds", r.success == true, r.error)
check("the client config is asked for in the old format",
    sent("GET", "/api/v4/config/client")[1].url == BASE .. "/api/v4/config/client?format=old")
local d = r.output.data
check("reports the account", d.id == ME_ID and d.username == "kestrelbot", tostring(d.id))
check("reports roles and that the account is not a bot", d.roles == "system_user" and d.is_bot == false)
check("lists the teams", #d.teams == 2 and d.teams[1].name == "steadyfort" and d.teams[2].name == "lab")
check("the post limit falls back to the documented default",
    d.post_size_limit == 16383 and d.post_size_limit_source == "default")
check("the default is NOT cached — a failed read must not pin it", cfg("max_post_size") == "",
    tostring(cfg("max_post_size")))
check("the e-mail address stays out of the result",
    not json.encode(r.output):find("example.invalid", 1, true) and d.email == nil)
check("summary reads well", r.output.summary == "Authenticated as @kestrelbot (a user) in 2 team(s); "
    .. "the post limit is 16383 characters (default)", r.output.summary)
check("the account is cached for later calls", cfg("self_id") == ME_ID and cfg("self_username") == "kestrelbot")

calls = {}
call("verify")
check("a cached account is still confirmed live (verify always reads the user)", #sent("GET", "/api/v4/users/me") == 1)

reset()
client_config.MaxPostSize = "4000"          -- the client config carries it as a string
r = call("verify")
check("the server's MaxPostSize is read", r.output.data.post_size_limit == 4000
    and r.output.data.post_size_limit_source == "server")
check("…and cached", cfg("max_post_size") == "4000")
calls = {}
call("verify")
check("a cached limit is not fetched again", #sent("GET", "/api/v4/config/client") == 0)
client_config.MaxPostSize = "invalid"
check("…even after the server's answer stops making sense", call("verify").output.data.post_size_limit == 4000)

reset()
on("GET", "/api/v4/config/client", function()
    return app_error(500, "harness.config_unavailable.app_error", "try later")
end)
r = call("verify")
check("a config read that fails falls back to the default", r.success == true
    and r.output.data.post_size_limit == 16383 and r.output.data.post_size_limit_source == "default")
check("…without caching it", cfg("max_post_size") == "")

reset()
setcfg("access_token", TOKEN_OLD)
r = call("verify")
check("a revoked token fails loud, with the server's id", r.success == false and r.http_status == 401
    and r.error:find("HTTP 401, api.context.session_expired.app_error", 1, true), r.error)
check("…and the server's message, as captured", r.error:find("Invalid or expired session, please login again.", 1, true))
check("…and nothing was cached as the account", cfg("self_id") == "" and cfg("self_username") == "")

-- ---------------------------------------------------------------------------
print("== credential rotation ==")
reset()
call("verify")
check("the account was read under the first token", cfg("self_id") == ME_ID)
setcfg("access_token", TOKEN_B)
calls = {}
r = call("react", { post_id = P(5), emoji = "eyes" })
check("a rotated token re-reads the account before anything else", r.success == true and #calls == 2
    and calls[1].method == "GET" and calls[1].url == BASE .. "/api/v4/users/me"
    and calls[2].method == "POST", tostring(#calls) .. " " .. tostring(r.error))
check("…and acts as the NEW account", body_of(calls[2]).user_id == ME2_ID, body_of(calls[2]).user_id)
check("…never as the old one", body_of(calls[2]).user_id ~= ME_ID)
check("the lineage change is logged", has_log("INFO", "credential changed"))
check("the cached identity is the new account's", cfg("self_id") == ME2_ID and cfg("self_username") == "otherbot")
calls = {}
call("react", { post_id = P(5), emoji = "eyes" })
check("the same token keeps using the cached identity (one request)", #calls == 1 and calls[1].method == "POST")

-- ---------------------------------------------------------------------------
print("== rate limit and backoff ==")
reset()
on("POST", "/api/v4/posts", function()
    -- api4/ratelimit.go: plain text, plus these headers
    return resp(429, "limit exceeded\n", { ["Retry-After"] = "7", ["X-RateLimit-Limit"] = "10",
        ["X-RateLimit-Remaining"] = "0", ["X-RateLimit-Reset"] = "1" })
end)
r = call("post", { channel_id = CH_TOWN, content = "hello" })
check("a 429 fails loud", r.success == false and r.http_status == 429
    and r.error:find("HTTP 429", 1, true), r.error)
check("the server's words are kept, without the trailing newline",
    r.error:find("limit exceeded", 1, true) and not r.error:find("\n", 1, true), r.error)
check("Retry-After is surfaced", r.retry_after == 7)
check("the backoff is persisted for the seconds the server asked",
    tonumber(cfg("backoff_until")) - os.time() >= 6, tostring(cfg("backoff_until")))
check("the error counter counts", cfg("consecutive_errors") == "1")
check("it is logged", has_log("WARN", "rate limited"))
calls = {}
r = call("post", { channel_id = CH_TOWN, content = "hello again" })
check("during the backoff nothing is sent", #calls == 0 and r.success == false, tostring(#calls))
check("…and the error says why, and for how long", r.error:find("not sent", 1, true)
    and r.error:find("rate limited earlier", 1, true) and r.retry_after >= 1 and r.retry_after <= 7, r.error)
r = call("poll", { channel_id = "town-square" })
check("the backoff gates reads too", r.success == false and r.retry_after ~= nil
    and r.error:find("rate limited earlier", 1, true), r.error)
serve_default()                           -- the server is healthy again
setcfg("backoff_until", tostring(os.time() - 1))
calls = {}
r = call("post", { channel_id = CH_TOWN, content = "after the backoff" })
check("an expired backoff lets the request through and clears itself",
    r.success == true and #sent("POST", "/api/v4/posts") == 1 and cfg("backoff_until") == "",
    tostring(cfg("backoff_until")))

reset()
on("POST", "/api/v4/posts", function()
    return resp(429, "limit exceeded\n")      -- no Retry-After this time
end)
call("post", { channel_id = CH_TOWN, content = "one" })
local ladder1 = tonumber(cfg("backoff_until")) - os.time()
check("without Retry-After the ladder starts at 30 seconds", ladder1 >= 29 and ladder1 <= 30, ladder1)
setcfg("backoff_until", tostring(os.time() - 1))
call("post", { channel_id = CH_TOWN, content = "two" })
local ladder2 = tonumber(cfg("backoff_until")) - os.time()
check("a second consecutive 429 doubles it", cfg("consecutive_errors") == "2"
    and ladder2 >= 59 and ladder2 <= 60, ladder2)
setcfg("backoff_until", "")
setcfg("consecutive_errors", "50")
call("post", { channel_id = CH_TOWN, content = "far up the ladder" })
check("the ladder caps at ten minutes", tonumber(cfg("backoff_until")) - os.time() >= 599, cfg("backoff_until"))

reset()
r = call("post", { channel_id = CH_TOWN, content = "fine" })
check("a success writes the error counter back to 0", r.success == true
    and cfg("consecutive_errors") == "0", r.error)

reset()
on("POST", "/api/v4/posts", function()
    -- the header arrives in lower case here: the lookup must not care
    return resp(503, '{"id":"harness.unavailable.app_error","message":"maintenance","status_code":503}',
        { ["retry-after"] = "3" })
end)
r = call("post", { channel_id = CH_TOWN, content = "hello" })
check("a 503 starts a backoff too, honouring a lower-case Retry-After",
    r.success == false and r.http_status == 503
    and tonumber(cfg("backoff_until")) - os.time() >= 2, r.error)

-- ---------------------------------------------------------------------------
print("== error shaping ==")
reset()
client_config.MaxPostSize = "4000"
call("verify")
check("(the limit is cached)", cfg("max_post_size") == "4000")
post_status, post_error = 400,
    { id = "model.post.is_valid.message_length.app_error", message = "Message is too long" }
r = call("post", { channel_id = CH_TOWN, content = "hello" })
check("an AppError is reported by status and id", r.success == false and r.http_status == 400
    and r.error:find("HTTP 400, model.post.is_valid.message_length.app_error", 1, true), r.error)
check("…carrying the server's message", r.error:find("Message is too long", 1, true))
check("a length refusal drops the cached limit", cfg("max_post_size") == "", tostring(cfg("max_post_size")))
check("…and the error says a retry reads it again", r.error:find("the cached limit was dropped, so a retry reads it again", 1, true), r.error)

reset()
client_config.MaxPostSize = "4000"
call("verify")
raise_with = "blocked: the address is private"
r = call("post", { channel_id = CH_TOWN, content = "hello" })
check("a transport that raises comes back as a failure, not a crash", r.success == false
    and r.error == "post failed (not sent): blocked: the address is private", r.error)

reset()
raise_with = "connection refused"
r = call("read", { channel_id = "town-square" })
check("…on a read as well", r.success == false
    and r.error:find("failed (not sent): connection refused", 1, true), r.error)

reset()
on("POST", "/api/v4/posts", function()
    return resp(200, '{"id":"' .. P(7) .. '","channel_id":"' .. CH_TOWN .. '","message":"hello"}')
end)
r = call("post", { channel_id = CH_TOWN, content = "hello" })
check("a 200 where a 201 belongs is not taken for a post", r.success == false
    and r.error:find("HTTP 200", 1, true), r.error)
check("…and a Post in the body is not mistaken for an AppError",
    r.error:find("HTTP 200): {", 1, true) ~= nil, r.error)

reset()
on("POST", "/api/v4/posts", function()
    return resp(500, "<html>500 Internal Server Error</html>")
end)
r = call("post", { channel_id = CH_TOWN, content = "hello" })
check("a non-JSON 5xx is reported with its status and an excerpt", r.success == false
    and r.http_status == 500 and r.error:find("HTTP 500", 1, true)
    and r.error:find("Internal Server Error", 1, true), r.error)

reset()
on("POST", "/api/v4/posts", function() return resp(502, "") end)
r = call("post", { channel_id = CH_TOWN, content = "hello" })
check("an empty error body still says something", r.success == false
    and r.error:find("HTTP 502", 1, true) and r.error:find("empty body", 1, true), r.error)

reset()
on("GET", "/api/v4/users/{id}/channels", function() return resp(200, "") end)
r = call("list_channels")
check("an empty 200 body is an error, not a crash", r.success == false
    and r.error == "list_channels: unexpected answer from GET /users/" .. ME_ID .. "/channels", r.error)

reset()
on("GET", "/api/v4/users/me", function() return resp(200, "not json") end)
r = call("poll", { channel_id = "town-square" })
check("an account record that is not JSON is an error, not a crash", r.success == false
    and r.error:find("could not read the account", 1, true), r.error)

reset()
on("GET", "/api/v4/users/me", function() return resp(200, '{"username":"noid"}') end)
r = call("verify")
check("an account record without an id is an error, not a crash", r.success == false
    and r.error:find("could not read the account", 1, true), r.error)

-- ---------------------------------------------------------------------------
print("== post ==")
reset()
client_config.MaxPostSize = "4000"
r = call("post", { channel_id = CH_TOWN, content = "hello **square**" })
local reqs = sent("POST", "/api/v4/posts")
check("post succeeds", r.success == true, r.error)
check("POST /api/v4/posts, once", #reqs == 1, #reqs)
local b = body_of(reqs[1])
check("the body is channel_id + message — Markdown untouched, no root_id key",
    b.channel_id == CH_TOWN and b.message == "hello **square**" and b.root_id == nil)
check("the request is JSON carrying the bearer token",
    reqs[1].headers["Content-Type"] == "application/json"
    and reqs[1].headers.Authorization == "Bearer " .. TOKEN_A)
check("post_id is on the result and in output.data — the shape the kernel's bridge reads",
    r.post_id == P(100) and r.output.data.post_id == P(100) and r.output.data.channel_id == CH_TOWN)
check("a plain post is one part and not in a thread", r.output.data.root_id == "" and r.output.data.parts == 1)
check("summary names the channel as it was given — here its id",
    r.output.summary == "Posted " .. P(100) .. " to " .. CH_TOWN, r.output.summary)
check("the limit it was split for is reported", r.output.limit.chars == 4000
    and r.output.limit.source == "server")
check("one post is not logged as a split", not has_log("INFO", "auto-split"))

calls = {}
r = call("post", { channel_id = "quiet", content = "psst" })
check("a channel NAME resolves among the account's channels", r.success == true
    and body_of(sent("POST", "/api/v4/posts")[1]).channel_id == CH_EMPTY, r.error)
check("…by reading the account once, the member list and the teams — four requests in all",
    #sent("GET", "/api/v4/users/me") == 1
    and #sent("GET", "/api/v4/users/" .. ME_ID .. "/channels") == 1
    and #sent("GET", "/api/v4/users/" .. ME_ID .. "/teams") == 1 and #calls == 4, #calls)
check("…and the summary then names the channel by team and name",
    r.output.summary == "Posted " .. P(101) .. " to steadyfort/quiet", r.output.summary)
r = call("post", { channel_id = "general", content = "which one?" })
check("an ambiguous name is refused, never guessed", r.success == false
    and r.error:find("matches 2 channels", 1, true) and r.error:find("pass team_name", 1, true)
    and r.error:find("steadyfort/general (" .. CH_G1 .. ")", 1, true)
    and r.error:find("lab/general (" .. CH_G2 .. ")", 1, true), r.error)
r = call("post", { channel_id = "general", team_name = "lab", content = "this one" })
check("team_name settles it", r.success == true
    and body_of(sent("POST", "/api/v4/posts")[2]).channel_id == CH_G2, r.error)
check("…a name is resolved afresh each time — membership can change — but the account is read once",
    #sent("GET", "/api/v4/users/" .. ME_ID .. "/channels") == 3 and #sent("GET", "/api/v4/users/me") == 1,
    #sent("GET", "/api/v4/users/" .. ME_ID .. "/channels"))
r = call("post", { channel_id = "general", team_name = "nowhere", content = "x" })
check("a name that exists — but not in that team — says exactly that", r.success == false
    and r.error:find("none in team 'nowhere'", 1, true), r.error)
r = call("post", { channel_id = "no-such-channel", content = "hello?" })
check("an unknown name is refused with a way forward", r.success == false
    and r.error:find("no channel named 'no-such-channel'", 1, true)
    and r.error:find("list_channels", 1, true) and r.error:find("join", 1, true), r.error)

calls = {}
r = call("post", { channel_id = CH_TOWN })
check("post without content is refused", r.error == "post: content is required" and #calls == 0)
r = call("post", { channel_id = CH_TOWN, content = "   " })
check("…whitespace is content (the adapter does not judge it)", r.success == true, r.error)
r = call("post", { channel_id = CH_TOWN, content = "x", root_id = "not-an-id" })
check("a malformed root_id is refused before any request", r.success == false
    and r.error:find("root_id must be a post id", 1, true), r.error)
r = call("post", { content = "x" })
check("post without a channel says what is accepted", r.success == false
    and r.error:find("channel_id is required", 1, true)
    and r.error:find("a channel id, or the name of a channel", 1, true), r.error)

reset()
client_config.MaxPostSize = "4000"
r = call("post", { channel_id = CH_TOWN, content = "in the thread", root_id = P(5) })
check("root_id puts the post in that thread", body_of(sent("POST", "/api/v4/posts")[1]).root_id == P(5)
    and r.output.data.root_id == P(5))

-- ---------------------------------------------------------------------------
print("== post: split at a boundary, never trim ==")
local function paragraphs(n)
    return string.rep(string.rep("alpha bravo charlie delta echo ", 10) .. "\n\n", n)
end
reset()
client_config.MaxPostSize = "4000"
local text = paragraphs(30)                  -- 9660 bytes
r = call("post", { channel_id = CH_TOWN, content = text })
local parts = posted()
check("a long post is split at paragraph boundaries", r.success == true and #parts == 3, #parts)
check("…each part ends on a paragraph break", parts[1].message:sub(-2) == "\n\n"
    and parts[2].message:sub(-2) == "\n\n" and parts[3].message:sub(-2) == "\n\n")
check("every part is within the limit in BYTES — so in characters",
    all_of(parts, function(p) return #p.message <= 4000 end))
check("the parts reassemble to the exact text", messages_of(parts) == text)
check("the first part starts the thread; the rest hang off it",
    parts[1].root_id == nil and parts[2].root_id == P(100) and parts[3].root_id == P(100)
    and parts[2].channel_id == CH_TOWN and parts[3].channel_id == CH_TOWN)
check("the result reports the parts", r.output.data.parts == 3 and r.post_id == P(100))
check("…and so does the summary", r.output.summary:find("— 3 parts, the rest in its thread", 1, true), r.output.summary)
check("the split is logged", has_log("INFO", "auto-split into 3 posts"))

local run = string.rep("漢", 3000)             -- 9000 bytes, not one space or line
reset()
client_config.MaxPostSize = "4000"
r = call("post", { channel_id = CH_TOWN, content = run })
parts = posted()
check("control: a plain byte cut at the budget WOULD split a character (3976 is not a multiple of 3)",
    not utf8_valid(run:sub(1, 3976)))
check("a run with no boundary is still split within the limit", r.success == true and #parts == 3, #parts)
check("…and every part is valid UTF-8", all_of(parts, function(p) return utf8_valid(p.message) end))
check("…within the limit", all_of(parts, function(p) return #p.message <= 4000 end))
check("…and they reassemble to the exact text", messages_of(parts) == run)

local fenced = "```go\n" .. run .. "\n```\n"
reset()
client_config.MaxPostSize = "4000"
r = call("post", { channel_id = CH_TOWN, content = fenced })
parts = posted()
local function fences_balanced(p)
    local _, n = p.message:gsub("```", "")
    return n % 2 == 0
end
check("a code block across the parts: still split, still valid UTF-8", r.success == true and #parts == 3
    and all_of(parts, function(p) return utf8_valid(p.message) and #p.message <= 4000 end), #parts)
check("…and the fence is balanced inside every part", all_of(parts, fences_balanced))
check("…and with the fence repair removed they reassemble to the exact text", unrepaired(parts) == fenced)

local one_line = string.rep("word ", 2000)      -- 10000 bytes, one line, spaces only
reset()
client_config.MaxPostSize = "4000"
r = call("post", { channel_id = CH_TOWN, content = one_line })
parts = posted()
check("a single long line splits on spaces", r.success == true and #parts == 3
    and all_of(parts, function(p) return #p.message <= 4000 end)
    and messages_of(parts) == one_line, #parts)

-- A part the server refuses: the send fails, and the failure says how far
-- it got.
reset()
client_config.MaxPostSize = "4000"
local gone = 0
on("POST", "/api/v4/posts", function(url, headers, body)
    gone = gone + 1
    local data = json.decode(body)
    if gone == 2 then return app_error(500, "harness.blowup.app_error", "boom") end
    return resp(201, json.encode(post(100 + gone, ME_ID, data.channel_id, data.message, NOW + gone,
        { root_id = data.root_id })))
end)
r = call("post", { channel_id = CH_TOWN, content = paragraphs(30) })
check("a part the server refuses fails the send as a failure table — never nil",
    type(r) == "table" and r.success == false and r.http_status == 500 and #posted() == 2,
    type(r) == "table" and r.error or "nil")
check("…saying how many parts went before, and which post started the thread",
    r.post_id == P(101)
        and r.error:find("1 of 3 part(s) were already delivered, the first as post " .. P(101), 1, true),
    r.error)

-- ---------------------------------------------------------------------------
print("== reply ==")
-- A cached account and a cached limit — a warm adapter — so that a check
-- counts exactly the requests its action makes.
local function ready()
    client_config.MaxPostSize = "4000"
    call("verify")
    calls = {}
end
local function root_post()
    known[P(5)] = post(5, U1_ID, CH_TOWN, "the latest post before the first poll", NOW - 1000)
end
reset()
ready()
root_post()
r = call("reply", { post_id = P(5), content = "on it" })
check("reply with a post_id alone looks the post up, then posts", r.success == true and #calls == 2
    and calls[1].method == "GET" and calls[1].url == BASE .. "/api/v4/posts/" .. P(5)
    and calls[2].method == "POST", tostring(#calls) .. " " .. tostring(r.error))
b = body_of(calls[2])
check("…into the post's own thread when it IS the root", b.root_id == P(5) and b.channel_id == CH_TOWN)
check("…and reports the thread", r.output.data.root_id == P(5)
    and r.output.summary == "Replied as post " .. P(100) .. " in the thread of " .. P(5), r.output.summary)

reset()
known[P(21)] = post(21, U1_ID, CH_TOWN, "a reply in that thread", NOW - 500, { root_id = P(5) })
r = call("reply", { post_id = P(21), content = "deeper" })
check("a reply to a reply stays in the ROOT's thread, not the reply's",
    body_of(sent("POST", "/api/v4/posts")[1]).root_id == P(5))

reset()
ready()
root_post()
r = call("reply", { post_id = P(5), root_id = P(5), channel_id = CH_TOWN, content = "no lookup" })
check("post_id + root_id + channel_id — how the kernel fills a reply — needs no lookup",
    r.success == true and #calls == 1 and calls[1].method == "POST"
    and body_of(calls[1]).root_id == P(5), tostring(#calls) .. " " .. tostring(r.error))

calls = {}
r = call("reply", { post_id = P(5), root_id = "", channel_id = CH_TOWN, content = "empty root" })
check("an EMPTY root_id means the post's own thread — never a new root post", r.success == true
    and body_of(sent("POST", "/api/v4/posts")[1]).root_id == P(5), r.error)
check("…found by looking the post up", #sent("GET", "/api/v4/posts/" .. P(5)) == 1)

reset()
r = call("reply", { post_id = P(77), content = "nobody home" })
check("a missing post is the server's 404, with its id", r.success == false and r.http_status == 404
    and r.error:find("HTTP 404, app.post.get.app_error", 1, true), r.error)
check("…and nothing was posted", #sent("POST", "/api/v4/posts") == 0)

reset()
ready()
root_post()
post_status, post_error = 500, { id = "harness.blowup.app_error", message = "boom" }
r = call("reply", { post_id = P(5), content = "on it" })
check("a reply the server refuses answers a failure table — never nil", type(r) == "table"
    and r.success == false and r.http_status == 500
    and r.error:find("reply failed (HTTP 500, harness.blowup.app_error): boom", 1, true),
    type(r) == "table" and r.error or "nil")

reset()
calls = {}
r = call("reply", { post_id = "123", content = "x" })
check("a malformed post_id is refused before any request", r.success == false and #calls == 0, r.error)
r = call("reply", { post_id = P(5) })
check("reply without content is refused", r.error == "reply: content is required")
r = call("reply", { content = "x" })
check("reply without a post is refused with what is needed", r.success == false
    and r.error:find("reply: post_id is required", 1, true), r.error)

reset()
root_post()
r = call("reply", { post_id = P(5), content = "x", root_id = "not-an-id", channel_id = CH_TOWN })
check("a malformed root_id beside a channel is refused", r.success == false
    and r.error:find("root_id must be the id of the post's thread root", 1, true), r.error)

-- ---------------------------------------------------------------------------
print("== delete_post, react, unreact ==")
reset()
r = call("delete_post", { post_id = P(5) })
check("delete_post issues DELETE /posts/{id}", r.success == true
    and calls[#calls].method == "DELETE" and calls[#calls].url == BASE .. "/api/v4/posts/" .. P(5)
    and r.output.summary == "Deleted post " .. P(5), r.error)
on("DELETE", "/api/v4/posts/{id}", function()
    return app_error(403, "harness.not_your_post.app_error", "not yours")
end)
r = call("delete_post", { post_id = P(5) })
check("someone else's post is the server's refusal, surfaced", r.success == false and r.http_status == 403)
calls = {}
r = call("delete_post", { post_id = "nope" })
check("a malformed post_id is refused before any request", r.success == false and #calls == 0)

reset()
r = call("react", { post_id = P(5), emoji = ":ThumbsUp:" })
check("react succeeds", r.success == true, r.error)
check("POST /reactions with the account's REAL id, never the literal me", #calls == 2
    and calls[2].method == "POST" and calls[2].url == BASE .. "/api/v4/reactions"
    and body_of(calls[2]).user_id == ME_ID and body_of(calls[2]).post_id == P(5)
    and body_of(calls[2]).emoji_name == "thumbsup", calls[2] and calls[2].url)
calls = {}
r = call("react", { post_id = P(5), emoji = "eyes" })
check("the second reaction needs one request only", r.success == true and #calls == 1)
on("POST", "/api/v4/reactions", function()
    return app_error(400, "harness.reaction_refused.app_error", "refused")
end)
r = call("react", { post_id = P(5), emoji = "eyes" })
check("a refused reaction is the server's error, surfaced", r.success == false and r.http_status == 400)

reset()
calls = {}
r = call("react", { post_id = P(5), emoji = "thumbs up" })
check("an emoji with a space in it is refused before any request", r.success == false and #calls == 0, r.error)
r = call("react", { post_id = P(5), emoji = "👍" })
check("an emoji CHARACTER is refused — the server wants the name", r.success == false
    and r.error:find("emoji is required", 1, true), r.error)
r = call("react", { post_id = P(5), emoji = "heart" })
check("a plain name works too", r.success == true and body_of(calls[#calls]).emoji_name == "heart")

reset()
r = call("unreact", { post_id = P(5), emoji = "eyes" })
check("unreact issues DELETE /users/{real id}/posts/{post}/reactions/{emoji}", r.success == true
    and calls[#calls].method == "DELETE"
    and calls[#calls].url == BASE .. "/api/v4/users/" .. ME_ID .. "/posts/" .. P(5) .. "/reactions/eyes", r.error)
on("DELETE", "/api/v4/users/{user}/posts/{post}/reactions/{emoji}", function()
    return app_error(400, "harness.reaction_missing.app_error", "no such reaction")
end)
r = call("unreact", { post_id = P(5), emoji = "eyes" })
check("a missing reaction is the server's answer, surfaced", r.success == false and r.http_status == 400)

-- ---------------------------------------------------------------------------
print("== send_media ==")
local MEDIA = {
    { path = "/data/shot.png", filename = "shot.png", mime = "image/png" },
    { path = "/data/report.pdf", filename = "report.pdf", mime = "application/pdf" },
}
reset()
client_config.MaxPostSize = "4000"
r = call("send_media", { channel_id = "town-square", text = "see attached", _media_files = MEDIA })
check("send_media succeeds", r.success == true, r.error)
check("ONE multipart upload to /api/v4/files", #uploads == 1 and uploads[1].url == BASE .. "/api/v4/files", #uploads)
local u = uploads[1].opts
check("the form field is channel_id", u.fields.channel_id == CH_TOWN and type(u.fields.channel_id) == "string")
check("the parts are named `files`, carrying the kernel's descriptors",
    #u.files == 2 and u.files[1].field == "files" and u.files[2].field == "files"
    and u.files[1].path == "/data/shot.png" and u.files[1].filename == "shot.png"
    and u.files[1].mime == "image/png" and u.files[2].filename == "report.pdf")
check("the upload carries the bearer token", u.headers.Authorization == "Bearer " .. TOKEN_A)
local posts_now = sent("POST", "/api/v4/posts")
check("then ONE post, with the file ids in order", #posts_now == 1
    and body_of(posts_now[1]).file_ids[1] == F(1) and body_of(posts_now[1]).file_ids[2] == F(2)
    and body_of(posts_now[1]).message == "see attached", #posts_now)
check("summary counts the files", r.output.summary == "Posted 2 file(s) as post " .. P(100)
    .. " to steadyfort/town-square", r.output.summary)

reset()
r = call("send_media", { channel_id = CH_TOWN, _media_files = { { path = "/data/only.png" } } })
check("files without text post an empty message", r.success == true
    and body_of(sent("POST", "/api/v4/posts")[1]).message == "", r.error)

reset()
r = call("send_media", { channel_id = CH_TOWN, files = { { ref = "media://abc" } } })
check("files[] the kernel did not resolve is explained, nothing uploaded", r.success == false
    and r.error:find("no resolved attachments", 1, true) and r.error:find("files[]", 1, true) and #uploads == 0, r.error)
r = call("send_media", { channel_id = CH_TOWN, _media_files = { { filename = "x.png" } } })
check("a descriptor without a path is named", r.success == false
    and r.error:find("file 1 carries no path", 1, true) and #uploads == 0, r.error)

reset()
upload_responder = function() return resp(413, "request entity too large\n") end
r = call("send_media", { channel_id = CH_TOWN, _media_files = MEDIA })
check("a refused upload is reported with its status", r.success == false
    and r.error:find("send_media failed (upload, HTTP 413): request entity too large", 1, true), r.error)
check("…and nothing was posted", #sent("POST", "/api/v4/posts") == 0)

reset()
post_status, post_error = 400, { id = "harness.post_refused.app_error", message = "refused" }
r = call("send_media", { channel_id = CH_TOWN, _media_files = MEDIA })
check("a post refused after a good upload is the server's error, surfaced — never nil",
    type(r) == "table" and r.success == false and r.http_status == 400 and #uploads == 1,
    type(r) == "table" and r.error or "nil")

reset()
upload_responder = function()
    return resp(201, json.encode({ file_infos = { { id = F(1) } }, client_ids = { "1" } }))
end
r = call("send_media", { channel_id = CH_TOWN, _media_files = MEDIA })
check("an answer with fewer file_infos than files posts nothing", r.success == false
    and r.error:find("one file_infos entry per file", 1, true)
    and r.error:find("nothing was posted", 1, true) and #sent("POST", "/api/v4/posts") == 0, r.error)

reset()
upload_responder = function()
    return resp(201, json.encode({ file_infos = { { id = F(1) }, { name = "no id" } }, client_ids = { "1", "2" } }))
end
r = call("send_media", { channel_id = CH_TOWN, _media_files = MEDIA })
check("a file_infos entry without an id posts nothing", r.success == false
    and r.error:find("file_infos[2] carries no id", 1, true) and #sent("POST", "/api/v4/posts") == 0, r.error)

reset()
upload_responder = function()
    -- the upload seam answers a transport failure as { status = 0, error }
    return { status = 0, error = "dial tcp: i/o timeout" }
end
r = call("send_media", { channel_id = CH_TOWN, _media_files = MEDIA })
check("an upload that never got an answer reports the transport's reason", r.success == false
    and r.error:find("(upload, HTTP 0): dial tcp: i/o timeout", 1, true), r.error)

reset()
upload_responder = function()
    return resp(429, "limit exceeded\n", { ["Retry-After"] = "9" })
end
r = call("send_media", { channel_id = CH_TOWN, _media_files = MEDIA })
check("a rate-limited upload starts the backoff like any other call", r.success == false
    and tonumber(cfg("backoff_until")) - os.time() >= 8
    and r.error:find("(upload, HTTP 429)", 1, true), r.error)

reset()
raise_with = "upload: read failed"
r = call("send_media", { channel_id = CH_TOWN, _media_files = MEDIA })
check("an upload seam that raises comes back as a failure, not a crash", r.success == false
    and r.error:find("send_media failed (upload raised): upload: read failed", 1, true), r.error)

reset()
setcfg("backoff_until", tostring(os.time() + 30))
r = call("send_media", { channel_id = CH_TOWN, _media_files = MEDIA })
check("during a backoff nothing is uploaded", r.success == false and #uploads == 0
    and r.error:find("not sent", 1, true) and r.error:find("rate limited earlier", 1, true), r.error)

-- ---------------------------------------------------------------------------
print("== join and leave ==")
reset()
r = call("join", { channel_id = CH_G1 })
check("join by id: POST /channels/{id}/members with the REAL id", r.success == true
    and body_of(sent("POST", "/api/v4/channels/" .. CH_G1 .. "/members")[1]).user_id == ME_ID
    and r.output.data.joined == true, r.error)
r = call("join", { channel_id = "release" })
check("join by name (a member already — idempotent, 201 again)", r.success == true
    and body_of(sent("POST", "/api/v4/channels/" .. CH_DEV .. "/members")[1]).user_id == ME_ID
    and r.output.summary == "Joined steadyfort/release", r.output.summary)

reset()
r = call("join", { channel_id = "announcements", team_name = "steadyfort" })
check("join a channel the account is NOT in: the server resolves team + name", r.success == true
    and sent("GET", "/api/v4/teams/name/steadyfort/channels/name/announcements")[1] ~= nil
    and body_of(sent("POST", "/api/v4/channels/" .. CH_ANN .. "/members")[1]).user_id == ME_ID
    and r.output.summary == "Joined steadyfort/announcements", r.error)
r = call("join", { channel_id = "announcements" })
check("…without the team it cannot be among the account's own channels", r.success == false
    and r.error:find("no channel named 'announcements'", 1, true)
    and r.error:find("join adds one", 1, true), r.error)
calls = {}
r = call("join", { channel_id = "nope", team_name = "nowhere" })
check("an unknown team/channel is the server's 404, surfaced", r.success == false and r.http_status == 404
    and #calls == 1, r.error)
r = call("join", { channel_id = CH_DM })
check("a direct channel cannot be joined — the server's id is surfaced", r.success == false
    and r.http_status == 400
    and r.error:find("HTTP 400, api.channel.add_user_to_channel.type.app_error", 1, true), r.error)
r = call("join", {})
check("join without a channel is refused", r.success == false
    and r.error:find("join: channel_id is required", 1, true), r.error)

reset()
r = call("leave", { channel_id = "release" })
check("leave: DELETE /channels/{id}/members/{real id}", r.success == true
    and calls[#calls].method == "DELETE"
    and calls[#calls].url == BASE .. "/api/v4/channels/" .. CH_DEV .. "/members/" .. ME_ID
    and r.output.summary == "Left steadyfort/release", r.error)
on("DELETE", "/api/v4/channels/{id}/members/{user}", function()
    return app_error(403, "harness.not_a_member.app_error", "not a member")
end)
r = call("leave", { channel_id = CH_DEV })
check("a refused leave is the server's answer, surfaced", r.success == false and r.http_status == 403)
r = call("leave", {})
check("leave without a channel is refused", r.success == false, r.error)

-- ---------------------------------------------------------------------------
print("== list_channels ==")
reset()
r = call("list_channels")
check("list_channels succeeds", r.success == true, r.error)
local ch = r.output.data.channels
check("every channel of the account, by team then name", #ch == 6 and ch[1].id == CH_DM
    and ch[2].id == CH_G2 and ch[3].id == CH_G1 and ch[4].id == CH_EMPTY and ch[5].id == CH_DEV
    and ch[6].id == CH_TOWN, tails_of(ch))
check("type names are readable", ch[6].type_name == "public" and ch[5].type_name == "private"
    and ch[1].type_name == "direct")
check("the team is resolved to its name", ch[6].team == "steadyfort" and ch[2].team == "lab" and ch[1].team == "")
check("summary counts channels and teams", r.output.summary == "6 channel(s) across 2 team(s)", r.output.summary)

-- ---------------------------------------------------------------------------
print("== read ==")
reset()
table.insert(feed[CH_TOWN], post(6, U2_ID, CH_TOWN, "", NOW + 100, { type = "system_join_leave" }))
table.insert(feed[CH_TOWN], post(7, U1_ID, CH_TOWN, "removed later", NOW + 200,
    { delete_at = NOW + 250, update_at = NOW + 250 }))
table.insert(feed[CH_TOWN], post(8, U1_ID, CH_TOWN, "the log", NOW + 300, { file_ids = { F(1) },
    metadata = { files = { { id = F(1), name = "build.log", size = 4096, mime_type = "text/plain",
        path = "teams/x/channels/y/build.log" } } } }))
r = call("read", { channel_id = "town-square" })
local q = query(sent("GET", "/api/v4/channels/" .. CH_TOWN .. "/posts")[1].url)
check("read pages the channel: page 0, 30 posts", q.page == "0" and q.per_page == "30")
local posts = r.output.posts
check("read succeeds, skipping the system post and the deleted one", r.success == true and #posts == 6, #posts)
check("oldest first, as a transcript reads", numbers_of(posts) == "1,2,3,4,5,8", numbers_of(posts))
check("authors are resolved — one POST /users/ids for all of them", posts[1].author_handle == "melvin"
    and posts[1].author_display == "Mel" and posts[3].author_display == "Dev Ex"
    and posts[2].author_id == ME_ID and #sent("POST", "/api/v4/users/ids") == 1
    and body_of(sent("POST", "/api/v4/users/ids")[1])[1] == U1_ID)
check("timestamps are ISO 8601 UTC", posts[1].created_at == os.date("!%Y-%m-%dT%H:%M:%SZ", math.floor((NOW - 5000) / 1000)))
check("the text is the message, as typed", posts[4].text == "@kestrelbot status?")
check("files are listed by id, name and size ONLY — no path, no url", posts[6].files[1].id == F(1)
    and posts[6].files[1].name == "build.log" and posts[6].files[1].size == 4096
    and posts[6].files[1].path == nil and posts[6].files[1].url == nil)
check("…and the summary names the channel", r.output.summary == "6 post(s) from steadyfort/town-square", r.output.summary)

call("read", { channel_id = "town-square", limit = 500 })
q = query(sent("GET", "/api/v4/channels/" .. CH_TOWN .. "/posts")[2].url)
check("the limit is capped at the server's 200 per page", q.per_page == "200", q.per_page)
call("read", { channel_id = "town-square", limit = 0 })
q = query(sent("GET", "/api/v4/channels/" .. CH_TOWN .. "/posts")[3].url)
check("…and never below 1", q.per_page == "1", q.per_page)

reset()
feed[CH_TOWN] = {
    post(5, U1_ID, CH_TOWN, "root", NOW - 1000),
    post(21, U2_ID, CH_TOWN, "first reply", NOW - 500, { root_id = P(5) }),
    post(22, ME_ID, CH_TOWN, "my reply", NOW - 250, { root_id = P(5) }),
}
r = call("read", { thread_of = P(5) })
check("thread_of reads the thread route", r.success == true
    and sent("GET", "/api/v4/posts/" .. P(5) .. "/thread")[1] ~= nil, r.error)
check("…root first, then its replies", #r.output.posts == 3 and numbers_of(r.output.posts) == "5,21,22"
    and r.output.posts[2].thread_root_id == P(5), numbers_of(r.output.posts))
r = call("read", { thread_of = "nope" })
check("a malformed thread_of is refused before any request", r.success == false
    and r.error:find("thread_of must be a post id", 1, true), r.error)
r = call("read", {})
check("read without a channel or a thread is refused with what is accepted", r.success == false
    and r.error:find("channel_id is required", 1, true), r.error)

reset()
feed[CH_TOWN] = { post(31, mkid("ghost", 1), CH_TOWN, "from someone the directory does not return", NOW - 100) }
r = call("read", { channel_id = CH_TOWN })
check("an author the server does not return leaves the fields empty, not broken", r.success == true
    and r.output.posts[1].author_handle == "" and r.output.posts[1].author_display == ""
    and r.output.posts[1].author_id == mkid("ghost", 1), r.error)

-- ---------------------------------------------------------------------------
print("== poll: one channel, by name ==")
reset()
r = call("poll", { channel_id = "town-square" })
local town_reqs = sent("GET", "/api/v4/channels/" .. CH_TOWN .. "/posts")
check("the first poll on a channel is a baseline — the newest post only", r.success == true
    and #town_reqs == 1 and query(town_reqs[1].url).per_page == "1"
    and query(town_reqs[1].url).since == nil, r.error)
check("…that surfaces nothing", #r.output.posts == 0 and r.output.baselined[1] == "steadyfort/town-square")
check("…and says so", r.output.summary == "nothing surfaced — this was the first poll on 1 channel(s), "
    .. "which records where their history ends", r.output.summary)
check("the watermark is the newest post's update_at", cfg("since." .. CH_TOWN) == tostring(NOW - 1000),
    tostring(cfg("since." .. CH_TOWN)))
check("the digest names the account", r.output.self.id == ME_ID and r.output.self.username == "kestrelbot")

r = call("poll", { channel_id = "town-square" })
town_reqs = sent("GET", "/api/v4/channels/" .. CH_TOWN .. "/posts")
check("the next poll asks for what changed since the watermark minus 1 ms (the server's filter is strict)",
    query(town_reqs[2].url).since == tostring(NOW - 1001), town_reqs[2].url)
check("nothing new is nothing new — the backlog mention is not news", #r.output.posts == 0
    and r.output.summary == "nothing new across 1 channel(s) polled", r.output.summary)

busy_square()
r = call("poll", { channel_id = "town-square" })
local got = r.output.posts
check("with a channel named, everything new by OTHERS comes back", r.success == true and #got == 9
    and numbers_of(got) == "41,42,46,47,48,49,50,51,52", numbers_of(got))
check("…in the order it happened", got[1].message_id == P(41) and got[9].message_id == P(52))
check("…never the account's own posts, system posts or deleted ones",
    not numbers_of(got):find("43", 1, true) and not numbers_of(got):find("44", 1, true)
    and not numbers_of(got):find("45", 1, true), numbers_of(got))
check("authors are resolved for the digest", got[1].author_handle == "melvin" and got[1].author_display == "Mel"
    and got[1].created_at == os.date("!%Y-%m-%dT%H:%M:%SZ", math.floor((NOW + 100) / 1000)))
check("a mention is flagged", got[1].mentions_me == true and got[1].mentions_all == false)
check("@kestrelbot2 is not a mention of kestrelbot", got[3].mentions_me == false, got[3].text)
check("bot@kestrelbot.example is not a mention either", got[4].mentions_me == false, got[4].text)
check("case does not matter for a mention", got[5].mentions_me == true, got[5].text)
check("@channel is flagged as addressed to all", got[6].mentions_me == false and got[6].mentions_all == true)
check("a reply in the account's own thread is flagged", got[7].reply_to_own_post == true
    and got[7].thread_root_id == P(2))
check("each item carries its channel", got[1].channel == "steadyfort/town-square"
    and got[1].channel_id == CH_TOWN and got[1].channel_type == "O")
check("the watermark moved to the newest post", cfg("since." .. CH_TOWN) == tostring(NOW + 1300),
    tostring(cfg("since." .. CH_TOWN)))
check("the summary counts the posts and names the channel — everything new was asked for",
    r.output.summary == "9 post(s) new in steadyfort/town-square", r.output.summary)
check("one lookup resolves every author", #sent("POST", "/api/v4/users/ids") == 1)

r = call("poll", { channel_id = "town-square" })
town_reqs = sent("GET", "/api/v4/channels/" .. CH_TOWN .. "/posts")
check("a quiet poll asks from the new watermark", query(town_reqs[#town_reqs].url).since == tostring(NOW + 1299))
check("…and the post that set the watermark does not come back as new", #r.output.posts == 0
    and r.output.baselined == nil)

-- ---------------------------------------------------------------------------
print("== poll: every channel, addressed only ==")
reset()
r = call("poll")
check("a poll without a channel baselines every channel of the account", r.success == true
    and #r.output.baselined == 6 and #r.output.posts == 0, r.error)
check("…with one request per channel — there is no posts-for-user endpoint",
    #sent("GET", "/api/v4/channels/") == 6, #sent("GET", "/api/v4/channels/"))
check("an EMPTY channel gets a cursor too (of 1)", cfg("since." .. CH_EMPTY) == "1",
    tostring(cfg("since." .. CH_EMPTY)))

-- Only now does anything happen: everything below the baseline is backlog.
busy_square()
r = call("poll")
got = r.output.posts
local empty_req = sent("GET", "/api/v4/channels/" .. CH_EMPTY .. "/posts")[2]
check("the quiet channel is no longer reported as a first poll", r.output.baselined == nil)
check("…and is read from the beginning", empty_req ~= nil and query(empty_req.url).since == "0", empty_req and empty_req.url)
check("only what is addressed comes back: a direct message, mentions, @channel, own-thread replies",
    r.success == true and #got == 5 and numbers_of(got) == "60,41,48,49,50", numbers_of(got))
check("a direct message needs no mention", got[1].mentions_me == false and got[1].channel == "melvin"
    and got[1].channel_type == "D")
check("chatter in a private channel, a stranger's thread, or a look-alike handle does not",
    not numbers_of(got):find("61", 1, true) and not numbers_of(got):find("52", 1, true)
    and not numbers_of(got):find("46", 1, true), numbers_of(got))
check("the summary counts the channels polled", r.output.summary == "5 post(s) addressed to @kestrelbot "
    .. "across 6 channel(s) polled", r.output.summary)

table.insert(feed[CH_EMPTY], post(70, U1_ID, CH_EMPTY,
    "the first post in a fresh channel — @kestrelbot are you there?", NOW + 2000))
r = call("poll")
check("the FIRST post in a channel that was empty at its baseline is news", #r.output.posts == 1
    and r.output.posts[1].message_id == P(70), numbers_of(r.output.posts))

-- ---------------------------------------------------------------------------
print("== poll: the cursor as a whole number ==")
reset()
local raw = '{"order":["' .. P(81) .. '"],"posts":{"' .. P(81) .. '":{"id":"' .. P(81)
    .. '","create_at":1.769999999999999e+15,"update_at":1.769999999999999e+15,"edit_at":0,"delete_at":0,'
    .. '"user_id":"' .. U1_ID .. '","channel_id":"' .. CH_TOWN .. '","root_id":"","message":"float stamps","type":""}}}'
on("GET", "/api/v4/channels/{id}/posts", function() return resp(200, raw) end)
call("poll", { channel_id = "town-square" })
check("a watermark that arrives as a float is stored as the whole number",
    cfg("since." .. CH_TOWN) == "1769999999999999", tostring(cfg("since." .. CH_TOWN)))
calls = {}
call("poll", { channel_id = "town-square" })
check("…and goes back out as one", query(sent("GET", "/api/v4/channels/" .. CH_TOWN .. "/posts")[1].url).since
    == "1769999999999998")

-- ---------------------------------------------------------------------------
print("== poll: a late post in the watermark's own millisecond ==")
reset()
feed[CH_TOWN] = { post(90, U1_ID, CH_TOWN, "@kestrelbot first", NOW) }
call("poll", { channel_id = "town-square" })
table.insert(feed[CH_TOWN], post(91, U1_ID, CH_TOWN, "@kestrelbot second, same millisecond", NOW))
r = call("poll", { channel_id = "town-square" })
check("a post that lands in the watermark's own millisecond is still news", #r.output.posts == 1
    and r.output.posts[1].message_id == P(91), numbers_of(r.output.posts))
r = call("poll", { channel_id = "town-square" })
check("…exactly once", #r.output.posts == 0, numbers_of(r.output.posts))

-- ---------------------------------------------------------------------------
print("== poll: the server's scan cap, and a channel that refuses ==")
reset()
call("poll", { channel_id = "town-square" })
local order = {}
for i = 1, 1000 do order[i] = '"' .. mkid("fill", i) .. '"' end
local capped = '{"order":[' .. table.concat(order, ",") .. '],"posts":{"' .. P(95) .. '":{"id":"' .. P(95)
    .. '","create_at":' .. (NOW + 5000) .. ',"update_at":' .. (NOW + 5000)
    .. ',"edit_at":0,"delete_at":0,"user_id":"' .. U1_ID .. '","channel_id":"' .. CH_TOWN
    .. '","root_id":"","message":"@kestrelbot at the cap","type":""}}}'
on("GET", "/api/v4/channels/{id}/posts", function() return resp(200, capped) end)
r = call("poll", { channel_id = "town-square" })
check("a full scan window is flagged, never passed off as quiet", r.output.truncated == true
    and #r.output.posts == 1, tostring(r.output.truncated))
check("…and logged", has_log("WARN", "scan cap"))

reset()
-- #415: a sweep that meets a channel it cannot read keeps going, instead
-- of returning the failure and dropping what the channels before it had
-- gathered (their cursors were already saved, so those posts were lost for
-- good). `release` refuses while release_refuses is set; refuse_all makes
-- every channel refuse, for the case where nothing at all is read.
local release_refuses, refuse_all = true, false
on("GET", "/api/v4/channels/{id}/posts", function(url, headers, body, caps)
    if refuse_all or (release_refuses and caps.id == CH_DEV) then
        return app_error(403, "harness.forbidden.app_error", "forbidden")
    end
    return resp(200, post_list(feed[caps.id] or {}))
end)
r = call("poll")
-- A failed poll carries no output: read the digest through a stand-in so
-- that a regression prints as FAIL lines instead of stopping the harness.
local out = r.output or { posts = {}, baselined = {} }
check("a first sweep past a channel that refuses the read still answers", r.success == true
    and type(out.baselined) == "table" and #out.baselined == 5 and #out.posts == 0, r.error)
check("…reports the refusing channel in errors: name, id, status and reason",
    type(out.errors) == "table" and #out.errors == 1
    and out.errors[1].channel == "steadyfort/release"
    and out.errors[1].channel_id == CH_DEV
    and out.errors[1].http_status == 403
    and out.errors[1].error:find("HTTP 403", 1, true) ~= nil,
    out.errors and json.encode(out.errors) or "no errors in the digest")
check("…and leaves the refusing channel's cursor alone (it is not baselined)",
    cfg("since." .. CH_DEV) == "", tostring(cfg("since." .. CH_DEV)))

-- The point of the fix: the five channels that do answer are still delivered.
busy_square()
r = call("poll")
out = r.output or { posts = {}, baselined = {} }
check("the sweep delivers what the readable channels gathered", r.success == true
    and #out.posts == 5 and numbers_of(out.posts) == "60,41,48,49,50",
    r.output and numbers_of(out.posts) or r.error)
check("…and still reports the refusal, once", type(out.errors) == "table"
    and #out.errors == 1 and out.baselined == nil, out.errors and json.encode(out.errors) or "no errors in the digest")
check("…and its summary counts both sides", out.summary == "5 post(s) addressed to @kestrelbot "
    .. "across 6 channel(s) polled; 1 channel(s) could not be read", out.summary)

-- The channel becomes readable again: the next sweep reads it like any first
-- poll — its backlog is not news — and the refusals end.
release_refuses = false
r = call("poll")
out = r.output or { posts = {}, baselined = {} }
check("a channel that recovers is baselined like a first poll, not replayed", r.success == true
    and #out.posts == 0 and out.errors == nil
    and type(out.baselined) == "table" and #out.baselined == 1
    and out.baselined[1] == "steadyfort/release", json.encode(out))
check("…and now holds a cursor", cfg("since." .. CH_DEV) ~= "", tostring(cfg("since." .. CH_DEV)))

-- An explicit poll of the refusing channel alone reads nothing: that is the
-- failed poll it always was.
release_refuses = true
r = call("poll", { channel_id = "release" })
check("an explicit poll of a channel that refuses the read fails, naming the channel",
    r.success == false and r.http_status == 403 and r.output == nil
    and r.error:find("[channel steadyfort/release]", 1, true) ~= nil, r.error)

-- So is a sweep in which every channel refuses.
refuse_all = true
r = call("poll")
check("a sweep in which every channel refuses the read is a failed poll", r.success == false
    and r.http_status == 403 and r.output == nil
    and r.error:find("[channel ", 1, true) ~= nil, r.error)

-- ---------------------------------------------------------------------------
print("== every request of the run ==")
local noauth, hasme, acct, badbase = 0, 0, 0, 0
-- The one route that takes the literal me: reading the account.
local ACCOUNT_ROUTE = "/api/v4/users/me"
-- The header a request must carry: the scheme and a token this harness
-- configured — TOKEN_A, TOKEN_B after the rotation, TOKEN_OLD in the 401 test.
local function known_auth(h)
    return h == "Bearer " .. TOKEN_A or h == "Bearer " .. TOKEN_B
        or h == "Bearer " .. TOKEN_OLD
end
for _, c in ipairs(every) do
    if not known_auth(c.headers.Authorization) then noauth = noauth + 1 end
    if c.url:match("^[^?]*") == BASE .. ACCOUNT_ROUTE then
        acct = acct + 1
    elseif ("/" .. c.url:match("^[^?]*") .. "/"):find("/me/", 1, true) then
        hasme = hasme + 1
    end
    if c.url:sub(1, #BASE) ~= BASE then badbase = badbase + 1 end
end
for _, u in ipairs(every_upload) do
    if not known_auth(u.opts.headers.Authorization) then noauth = noauth + 1 end
end
check("every request carried the token it was configured with (" .. (#every + #every_upload) .. " requests)", noauth == 0, noauth)
check("the literal me appears in one path only, the account route (" .. acct .. " reads); everywhere else the real id is resolved first",
    hasme == 0 and acct > 0, hasme .. " elsewhere, " .. acct .. " account reads")
check("every request went to the configured server", badbase == 0, badbase)

-- ---------------------------------------------------------------------------
print("")
print(("RESULT: %d passed, %d failed"):format(PASS, FAIL))
if #failures > 0 then
    print("Failures:")
    for _, f in ipairs(failures) do print("  - " .. f) end
    os.exit(1)
end
os.exit(0)
