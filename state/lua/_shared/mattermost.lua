-- ============================================================================
-- Mattermost Channel Adapter for Animus
--
-- Issue #411, step 1: outbound actions plus a caller-driven poll.
--
-- A stateless adapter registered via animus.register_channel(). The
-- kernel's social poll loop (#415) calls `poll` at a cadence for a channel
-- of this type and wakes the agent on what it surfaces; `poll` stays
-- callable by hand. Waking an agent from an arriving message is kernel
-- work and is not in this file.
--
-- Contract source: mattermost-server v11.7.18 — api4/{post,channel,reaction,
-- file,user,team}.go, web/params.go, api4/post_store.go and
-- server/public/model/{post,post_list,channel,user,team,file_info}.go at
-- that tag. A fact that was not read there says so where it is used.
--
-- Auth: one static token (a personal access token or a bot-account token)
-- in `access_token`, sent as "Authorization: Bearer <token>". Some routes
-- take the literal "me" in place of a user id and some refuse it (join,
-- react), so the account's REAL id is read once from GET /api/v4/users/me and
-- used everywhere.
--
-- Channel config — every key is already mirrored by the kernel
-- (ChannelCredentialKeys(), src/kernel/ChannelManager.cpp):
--   server_url      e.g. https://chat.example.com   (required; no default)
--   access_token    the token                        (required)
--   poll_interval   seconds; a hint for whoever schedules `poll`
-- plus `agent_id` on the channel: credentials are mirrored under that
-- agent's namespace, so call this adapter from the channel's own agent.
-- Only allowlisted keys reach this sandbox, so anything else (which
-- channels to poll, how to gate) is a call argument, never a config key.
--
-- The `message` field is Markdown that Mattermost's clients render, so
-- content goes on the wire as typed — there is no render step. Content
-- over the server's post limit is split at natural boundaries and chained
-- into a thread; it is never trimmed.
--
-- Poll state lives per channel under channels.<platform_id>.since.<id>.
-- The watermark is the highest `update_at` seen, because the server's
-- `since` filter is UpdateAt > since — an edited post comes back, and a
-- thread's root comes back with every reply.
--
-- Harness: tests/mattermost-adapter-test.lua (standalone, not in ctest).
-- ============================================================================

-- ---------------------------------------------------------------------------
-- Constants and small helpers
-- ---------------------------------------------------------------------------

local ID_LEN = 26                -- a Mattermost id: 26 lowercase letters/digits
local POLL_CAP = 1000            -- GetPostsSince caps its scan at 1000 rows (post_store.go)
local DEFAULT_POST_SIZE = 16383  -- Mattermost's documented default; the server sets the real value

--- Build a config key for this instance.
local function cfg_key(platform_id, key)
    return "channels." .. platform_id .. "." .. key
end

--- Safely decode JSON. Returns table or nil + error_string.
local function json_decode_safe(str)
    if not str or str == "" then return nil, "empty body" end
    local ok, data = pcall(json.decode, str)
    if ok then return data end
    return nil, "json decode failed: " .. tostring(data)
end

--- Truncate a string to max_len, appending "..." if truncated.
-- FOR ERROR MESSAGES ONLY. Never used on outgoing message content
-- (chunk discipline: split, don't trim).
local function truncate(str, max_len)
    if not str then return "" end
    if #str <= max_len then return str end
    return str:sub(1, max_len - 3) .. "..."
end

--- A whole number as a decimal string. A JSON number may arrive as a float
--- (1769999999999.0), and tostring would print it in exponent notation and
--- corrupt a cursor; %d takes a float only when its value is a whole
--- number, and refuses it otherwise.
local function num_str(v)
    if type(v) ~= "number" then return nil end
    local ok, s = pcall(string.format, "%d", v)
    if ok then return s end
    return nil
end

--- Percent-encode a query VALUE. Keys are adapter-controlled (safe
--- charset); values may carry arbitrary text — search q especially —
--- and must not leak spaces/&/# raw into the URL.
local function url_encode(v)
    return (tostring(v):gsub("[^%w%-._~]", function(c)
        return string.format("%%%02X", string.byte(c))
    end))
end

--- Response header by name, whatever its case on the wire.
local function header(resp, name)
    local h = resp and resp.headers
    if type(h) ~= "table" then return nil end
    if h[name] ~= nil then return h[name] end
    local lower = name:lower()
    for k, v in pairs(h) do
        if type(k) == "string" and k:lower() == lower then return v end
    end
    return nil
end

-- ---------------------------------------------------------------------------
-- Platform and configuration
-- ---------------------------------------------------------------------------

--- Every action starts from the platform id, which must name this adapter
--- and an instance. Nothing else can supply it: the kernel fills a missing
--- platform_id from the session's latest arrival, which a channel of this
--- type has only once its inbound lane (#415) has delivered one. An action
--- run by hand states it.
local function platform_of(args, action)
    local pid = args.platform_id
    if not pid or pid == "" then
        return nil, { success = false,
            error = action .. ": platform_id is required — the channel's id, in the form mattermost:<name>" }
    end
    if pid:sub(1, 11) ~= "mattermost:" or pid:sub(12) == "" then
        return nil, { success = false,
            error = action .. ": platform_id '" .. pid .. "' does not name a mattermost channel — the form is mattermost:<name>" }
    end
    return pid
end

--- Self-hosted software has no instance to fall back on: no URL, no calls.
local function get_server_url(platform_id)
    local url = config.get(cfg_key(platform_id, "server_url"))
    if not url or url == "" then
        return nil, "no server_url configured for " .. platform_id
            .. " (set channels." .. platform_id .. ".server_url)"
    end
    url = url:gsub("/+$", "")
    return url
end

local function get_token(platform_id)
    local token = config.get(cfg_key(platform_id, "access_token"))
    if not token or token == "" then
        return nil, "no access_token configured for " .. platform_id
            .. " (set channels." .. platform_id .. ".access_token)"
    end
    return token
end

-- ---------------------------------------------------------------------------
-- Rate limit / backoff
-- ---------------------------------------------------------------------------

-- Mattermost answers 429 with Retry-After (seconds) and X-RateLimit-* headers
-- (api4/ratelimit.go at the tag). The backoff is persisted so it survives
-- script re-invocation and a kernel restart.

--- Seconds of backoff left; 0 when there is none. An expired one clears itself.
local function backoff_left(platform_id)
    local until_epoch = tonumber(config.get(cfg_key(platform_id, "backoff_until"))) or 0
    if until_epoch <= 0 then return 0 end
    local left = until_epoch - os.time()
    if left <= 0 then
        config.set(cfg_key(platform_id, "backoff_until"), "")
        return 0
    end
    return left
end

local function note_rate_limit(platform_id, resp)
    -- "" from config.get must not defeat the counter: floor it explicitly.
    local consecutive = (tonumber(config.get(cfg_key(platform_id, "consecutive_errors"))) or 0) + 1
    config.set(cfg_key(platform_id, "consecutive_errors"), tostring(consecutive))
    local seconds
    local retry_after = tonumber(header(resp, "retry-after") or "")
    if retry_after and retry_after > 0 then
        seconds = retry_after
    else
        -- Escalating ladder, capped at ten minutes
        seconds = math.min(600, 30 * consecutive)
    end
    config.set(cfg_key(platform_id, "backoff_until"), tostring(os.time() + seconds))
    log.warn("[mattermost] rate limited (" .. tostring(resp.status) .. ") on " .. platform_id
        .. " — backing off " .. tostring(seconds) .. "s")
end

-- ---------------------------------------------------------------------------
-- HTTP
-- ---------------------------------------------------------------------------

-- One primitive for every call. `segments` is an array of path segments
-- under /api/v4 (each percent-encoded, so an id can never carry a slash)
-- and `query` an array of {name, value} pairs in call order — the caller
-- fixes the wire shape, so a test can assert it. A raised Lua error (an
-- SSRF-blocked URL raises instead of returning) comes back as a failed
-- response like any other. `opts.probe` marks a measuring read (the
-- post-limit probe): its success does not reset the rate-limit ladder — it
-- runs before every send while the limit is uncached, and a 200 there says
-- nothing about the route that was limited.
local HTTP_FN = {
    GET = function(url, opts) return animus.http_get(url, opts) end,
    POST = function(url, opts) return animus.http_post(url, opts) end,
    DELETE = function(url, opts) return animus.http_delete(url, opts) end,
}

local function api(platform_id, method, segments, opts)
    opts = opts or {}
    local left = backoff_left(platform_id)
    if left > 0 then
        return { status = 0, backoff = left,
            body = "rate limited earlier, backing off for " .. tostring(left) .. "s more" }
    end

    local base, err = get_server_url(platform_id)
    if not base then return { status = 0, body = err, error = err } end
    local token
    token, err = get_token(platform_id)
    if not token then return { status = 0, body = err, error = err } end

    local url = base .. "/api/v4"
    for _, seg in ipairs(segments or {}) do
        url = url .. "/" .. url_encode(seg)
    end
    if opts.query and #opts.query > 0 then
        local parts = {}
        for _, pair in ipairs(opts.query) do
            parts[#parts + 1] = url_encode(pair[1]) .. "=" .. url_encode(pair[2])
        end
        url = url .. "?" .. table.concat(parts, "&")
    end

    local headers = { ["Authorization"] = "Bearer " .. token, ["Accept"] = "application/json" }
    local request = { headers = headers }
    if opts.json ~= nil then
        headers["Content-Type"] = "application/json"
        request.body = json.encode(opts.json)
    end
    if opts.timeout then request.timeout = opts.timeout end

    local ok, resp = pcall(HTTP_FN[method], url, request)
    if not ok then
        local reason = tostring(resp)
        return { status = 0, body = reason, error = reason }
    end
    if type(resp) ~= "table" then
        local reason = "the HTTP layer returned no response"
        return { status = 0, body = reason, error = reason }
    end

    if resp.status == 429 or resp.status == 503 then
        note_rate_limit(platform_id, resp)
    elseif resp.status >= 200 and resp.status < 300 and not opts.probe then
        config.set(cfg_key(platform_id, "consecutive_errors"), "0")
    end
    return resp
end

--- Uniform action-failure shaping: the HTTP status, the server's error id
--- when the body is an AppError (the part that says what went wrong), and
--- the transport's own reason when there was no answer at all.
--- Leading and trailing whitespace off. (gsub answers with a count too;
--- the parentheses keep just the string.)
local function trimmed(s)
    return (s:gsub("^%s+", ""):gsub("%s+$", ""))
end

--- The AppError an error answer carries, or nil. Every error route answers
--- one — id, message, detailed_error, request_id and status_code
--- (model/app_error.go) — and the status_code is what tells it from any
--- other JSON a route might return where an error was not expected.
local function app_error_of(body)
    if type(body) ~= "string" then return nil end
    local data = json_decode_safe(body)
    if type(data) == "table" and type(data.id) == "string" and data.id ~= ""
        and tonumber(data.status_code) ~= nil then
        return data
    end
    return nil
end

--- The id of the AppError an error answer carries, or nil.
local function server_error_id(resp)
    local data = type(resp) == "table" and app_error_of(resp.body) or nil
    return data and data.id or nil
end

local function fail_for(action, resp)
    resp = resp or {}
    if resp.backoff then
        return { success = false,
            error = action .. " not sent — " .. tostring(resp.body),
            retry_after = resp.backoff }
    end
    local status = tonumber(resp.status) or 0
    local data = app_error_of(resp.body)
    -- The transport's own words, when there was nothing to answer.
    local reason = nil
    if type(resp.error) == "string" and resp.error ~= "" then reason = resp.error end
    local label
    if status == 0 then
        label = reason and "not sent" or "no answer from the server"
    else
        label = "HTTP " .. tostring(status)
    end
    if data then
        label = label .. ", " .. data.id
    end
    local excerpt = tostring(resp.body or "")
    if status == 0 then excerpt = reason or excerpt end
    -- The server's message when it sent one; else the body as it came,
    -- kept short: this string is read by a model.
    local detail = ""
    if data and type(data.message) == "string" then detail = trimmed(data.message) end
    if detail == "" then detail = trimmed(excerpt) end
    if detail == "" then detail = "an empty body" end
    detail = truncate(detail, 300)
    local failure = { success = false,
        error = action .. " failed (" .. label .. "): " .. detail,
        http_status = status }
    if status == 429 then
        local retry_after = tonumber(header(resp, "retry-after") or "")
        if retry_after and retry_after > 0 then failure.retry_after = retry_after end
    end
    return failure
end

-- ---------------------------------------------------------------------------
-- Who am I — cached, and keyed to the token it was read under
-- ---------------------------------------------------------------------------

-- The credential-lineage guard (#48, as bluesky.lua keeps its tokens): the
-- account's id and username are cached beside a digest of the token. A
-- rotation changes the digest and the cached identity is dropped before
-- any use, so a new token can never act under the old account's id.
-- Pure-Lua djb2 — this sandbox has no crypto primitive, and the stamp
-- lives beside the token it derives from.
local function cred_stamp(platform_id)
    local mat = tostring(config.get(cfg_key(platform_id, "access_token")) or "")
    local h = 5381
    for i = 1, #mat do
        h = (h * 33 + string.byte(mat, i)) % 4294967296
    end
    return string.format("%08x", h)
end

local function cache_lineage_check(platform_id)
    local stamp_key = cfg_key(platform_id, "self_stamp")
    local current = cred_stamp(platform_id)
    local stored = config.get(stamp_key)
    if stored ~= current then
        if stored ~= "" then
            log.info("[mattermost] credential changed for " .. platform_id
                .. " — dropping the cached identity from the old lineage")
        end
        config.set(cfg_key(platform_id, "self_id"), "")
        config.set(cfg_key(platform_id, "self_username"), "")
        config.set(stamp_key, current)
    end
end

--- { id = ..., username = ... } for the configured token, or nil + a failure.
local function resolve_self(platform_id)
    cache_lineage_check(platform_id)
    local id = config.get(cfg_key(platform_id, "self_id"))
    local username = config.get(cfg_key(platform_id, "self_username"))
    if id ~= "" and username ~= "" then
        return { id = id, username = username }
    end

    local resp = api(platform_id, "GET", { "users", "me" })
    if resp.status ~= 200 then
        return nil, fail_for("reading the account (GET /api/v4/users/me)", resp)
    end
    local data = json_decode_safe(resp.body)
    if type(data) ~= "table" or type(data.id) ~= "string" or data.id == "" then
        return nil, { success = false,
            error = "could not read the account from GET /api/v4/users/me: " .. truncate(tostring(resp.body), 300) }
    end
    config.set(cfg_key(platform_id, "self_id"), data.id)
    config.set(cfg_key(platform_id, "self_username"), data.username or "")
    return { id = data.id, username = data.username or "" }
end

-- ---------------------------------------------------------------------------
-- Post size
-- ---------------------------------------------------------------------------

-- Mattermost counts a post's length in CHARACTERS — utf8.RuneCountInString
-- in model/post.go IsValid and api4/post.go rejectOversizedMessage at the
-- tag; over the limit is a 400 carrying the id
-- model.post.is_valid.message_length.app_error. A UTF-8 string has at least
-- as many bytes as characters, so a budget in BYTES can never exceed it.
local function post_size_limit(platform_id)
    local cached = tonumber(config.get(cfg_key(platform_id, "max_post_size")))
    if cached and cached > 0 then return cached, "cached" end

    -- ClientConfigWithComputed sets MaxPostSize, as a string. The client
    -- config served without a credential does not carry the key, so this
    -- read rides the token; any failure falls back to the documented
    -- default.
    local limit, source = nil, "default"
    local resp = api(platform_id, "GET", { "config", "client" },
        { query = { { "format", "old" } }, probe = true })
    if resp.status == 200 then
        local data = json_decode_safe(resp.body)
        limit = type(data) == "table" and tonumber(data.MaxPostSize) or nil
    end
    if limit and limit > 0 then
        source = "server"
        config.set(cfg_key(platform_id, "max_post_size"), num_str(limit))
    else
        -- Not cached: a read that failed must not pin the default for good.
        limit = DEFAULT_POST_SIZE
    end
    return limit, source
end

-- ---------------------------------------------------------------------------
-- Channels
-- ---------------------------------------------------------------------------

-- model/channel.go at the tag
local CHANNEL_TYPES = { O = "public", P = "private", D = "direct", G = "group" }

local function is_id(v)
    return type(v) == "string" and #v == ID_LEN and v:match("^[a-z0-9]+$") ~= nil
end

local function channel_brief(ch, team_name)
    return {
        id = ch.id,
        name = ch.name or "",
        display_name = ch.display_name or "",
        type = ch.type or "",
        type_name = CHANNEL_TYPES[ch.type] or ch.type or "",
        team_id = ch.team_id or "",
        team = team_name or ""
    }
end

--- The name a reader knows a channel by: a direct or group channel by its
--- display name, anything else by team and name.
local function channel_label(ch)
    if not ch then return "" end
    if (ch.type == "D" or ch.type == "G") and ch.display_name and ch.display_name ~= "" then
        return ch.display_name
    end
    if ch.team and ch.team ~= "" then return ch.team .. "/" .. ch.name end
    return ch.name or ch.id or ""
end

--- Every channel the account is a member of, by team then name
--- (GET /users/{id}/channels, then GET /users/{id}/teams for the names).
local function member_channels(platform_id, self)
    local resp = api(platform_id, "GET", { "users", self.id, "channels" })
    if resp.status ~= 200 then return nil, fail_for("list_channels", resp) end
    local data = json_decode_safe(resp.body)
    if type(data) ~= "table" then
        return nil, { success = false,
            error = "list_channels: unexpected answer from GET /users/" .. self.id .. "/channels" }
    end

    local teams = {}
    local tresp = api(platform_id, "GET", { "users", self.id, "teams" })
    if tresp.status == 200 then
        local tdata = json_decode_safe(tresp.body)
        if type(tdata) == "table" then
            for _, t in ipairs(tdata) do
                if type(t) == "table" and t.id then teams[t.id] = t.name or "" end
            end
        end
    end

    local list = {}
    for _, ch in ipairs(data) do
        if type(ch) == "table" and ch.id then
            list[#list + 1] = channel_brief(ch, teams[ch.team_id or ""])
        end
    end
    table.sort(list, function(a, b)
        if a.team ~= b.team then return a.team < b.team end
        return a.name < b.name
    end)
    return list
end

--- The channel an argument names: an id, or a name among the account's own
--- channels, optionally narrowed by team_name. An unknown or ambiguous
--- name is an error that names what would have matched — never a guess.
local function resolve_channel(platform_id, ref, team_name)
    if ref == nil or ref == "" then
        return nil, { success = false,
            error = "channel_id is required — a channel id, or the name of a channel this account is a member of" }
    end
    if is_id(ref) then return { id = ref } end

    local self, err = resolve_self(platform_id)
    if not self then return nil, err end
    local list
    list, err = member_channels(platform_id, self)
    if not list then return nil, err end

    local same_name = {}
    for _, ch in ipairs(list) do
        if ch.name == ref then same_name[#same_name + 1] = ch end
    end
    local hits = {}
    for _, ch in ipairs(same_name) do
        if team_name == nil or team_name == "" or ch.team == team_name then
            hits[#hits + 1] = ch
        end
    end
    if #hits == 1 then return hits[1] end

    local candidates = {}
    for _, ch in ipairs(same_name) do
        candidates[#candidates + 1] = ch.team .. "/" .. ch.name .. " (" .. ch.id .. ")"
    end
    local what
    if #same_name == 0 then
        what = "no channel named '" .. ref .. "' among the channels @" .. self.username
            .. " is a member of (list_channels shows them; join adds one)"
    elseif #hits == 0 then
        what = "the name '" .. ref .. "' matches " .. tostring(#same_name)
            .. " channel(s), none in team '" .. team_name .. "': " .. table.concat(candidates, ", ")
    else
        what = "the name '" .. ref .. "' matches " .. tostring(#same_name)
            .. " channels — pass team_name: " .. table.concat(candidates, ", ")
    end
    return nil, { success = false, error = what }
end

--- A channel the account need not be a member of: team name plus channel
--- name, resolved by the server
--- (GET /teams/name/{team}/channels/name/{channel}).
local function channel_by_team_name(platform_id, team_name, channel_name)
    local resp = api(platform_id, "GET", { "teams", "name", team_name, "channels", "name", channel_name })
    if resp.status ~= 200 then return nil, fail_for("join", resp) end
    local data = json_decode_safe(resp.body)
    if type(data) ~= "table" or not is_id(data.id) then
        return nil, { success = false,
            error = "join: unexpected answer looking up " .. team_name .. "/" .. channel_name }
    end
    return channel_brief(data, team_name)
end

-- ---------------------------------------------------------------------------
-- Users
-- ---------------------------------------------------------------------------

--- Profiles for a list of user ids in one call (POST /users/ids). A user
--- the server does not return is simply absent.
local function lookup_users(platform_id, ids)
    local out = {}
    if #ids == 0 then return out end
    local resp = api(platform_id, "POST", { "users", "ids" }, { json = ids })
    if resp.status == 200 then
        local data = json_decode_safe(resp.body)
        if type(data) == "table" then
            for _, u in ipairs(data) do
                if type(u) == "table" and u.id then out[u.id] = u end
            end
        end
    end
    return out
end

--- What a reader knows a user by: the nickname, then first and last name,
--- then the username (model/user.go at the tag).
local function display_name(u)
    if type(u) ~= "table" then return "" end
    if type(u.nickname) == "string" and u.nickname ~= "" then return u.nickname end
    local full = tostring(u.first_name or "") .. " " .. tostring(u.last_name or "")
    full = full:gsub("^%s+", "")
    full = full:gsub("%s+$", "")
    if full ~= "" then return full end
    return tostring(u.username or "")
end

-- ---------------------------------------------------------------------------
-- Posts
-- ---------------------------------------------------------------------------

local function iso_time(ms)
    local n = tonumber(ms)
    if not n or n <= 0 then return "" end
    return os.date("!%Y-%m-%dT%H:%M:%SZ", math.floor(n / 1000))
end

--- Files on a post by name and size ONLY. Mattermost serves a file through
--- /api/v4/files/{id} behind the same bearer token this adapter holds, and
--- nothing outside this sandbox can add that header — so no url is
--- published here (model/file_info.go at the tag).
local function file_list(post)
    local out = {}
    local meta = type(post.metadata) == "table" and post.metadata or {}
    local files = type(meta.files) == "table" and meta.files or {}
    for _, f in ipairs(files) do
        if type(f) == "table" and f.id then
            out[#out + 1] = {
                id = f.id,
                name = f.name or "",
                size = f.size or 0,
                mime_type = f.mime_type or ""
            }
        end
    end
    return out
end

--- One post as a reader sees it. The author keys are the ones the kernel's
--- attribution seam reads (author_handle, author_id), and message_id and
--- thread_root_id are its routing keys — an inbound lane can pass a post
--- straight through.
local function post_view(post, post_id, users)
    local u = users[post.user_id or ""]
    local root = ""
    if type(post.root_id) == "string" then root = post.root_id end
    return {
        message_id = post_id,
        author_id = post.user_id or "",
        author_handle = (u and u.username) or "",
        author_display = display_name(u),
        created_at = iso_time(post.create_at),
        text = post.message or "",
        thread_root_id = root,
        files = file_list(post)
    }
end

--- The posts of a PostList in the order they happened (oldest first). The
--- server's `order` is its own business; a transcript should not lean on it.
local function posts_oldest_first(data)
    local out = {}
    if type(data) ~= "table" or type(data.posts) ~= "table" then return out end
    for post_id, post in pairs(data.posts) do
        if type(post) == "table" then
            out[#out + 1] = { at = tonumber(post.create_at) or 0, id = post_id, post = post }
        end
    end
    table.sort(out, function(a, b)
        if a.at ~= b.at then return a.at < b.at end
        return a.id < b.id
    end)
    return out
end

--- The highest update_at in a PostList, and the ids sitting at it.
local function top_of(data)
    local top, ids = 0, {}
    if type(data) == "table" and type(data.posts) == "table" then
        for post_id, post in pairs(data.posts) do
            if type(post) == "table" then
                local at = tonumber(post.update_at) or 0
                if at > top then
                    top = at
                    ids = {}
                end
                if at == top and top > 0 then ids[post_id] = true end
            end
        end
    end
    return top, ids
end

--- Does `text` contain "@handle" as a whole word? A username is lowercase
--- letters, digits, ".", "_" and "-", so the match must end before a
--- character that could continue one ("@bot2" is not a mention of "bot")
--- and begin after one ("mail@bot" is not either). This is the adapter's
--- reading of the text and not a server rule: a post carries no mention
--- field, so the text is all a poll can go by.
local function has_handle(text, handle)
    if type(text) ~= "string" or type(handle) ~= "string" or handle == "" then return false end
    local lower = text:lower()
    local pattern = "@" .. handle:lower():gsub("([%.%-%+%[%]%(%)%$%^%?%*])", "%%%1") .. "%f[^%w._%-]"
    local from = 1
    while true do
        local s = lower:find(pattern, from, false)
        if not s then return false end
        local before = (s > 1) and lower:sub(s - 1, s - 1) or ""
        if before == "" or not before:match("^[%w._%-]$") then return true end
        from = s + 1
    end
end

--- "@channel", "@here" and "@all" address every member of the channel,
--- this account included.
local function mentions_all(text)
    if type(text) ~= "string" then return false end
    return has_handle(text, "channel") or has_handle(text, "here") or has_handle(text, "all")
end

-- ---------------------------------------------------------------------------
-- Poll cursor
-- ---------------------------------------------------------------------------

-- Per channel: the highest update_at seen, and the ids of the posts sitting
-- exactly at that millisecond. The next poll asks for everything from one
-- millisecond EARLIER — the server's filter is UpdateAt > since — so a post
-- that landed in the watermark's own millisecond, after the previous answer
-- was assembled, is still returned; the boundary ids tell it from the post
-- that set the watermark. A channel that was EMPTY at its first poll holds
-- 1 rather than 0: 0 means "never polled".
local function load_cursor(platform_id, channel_id)
    local since = tonumber(config.get(cfg_key(platform_id, "since." .. channel_id))) or 0
    local boundary = {}
    for id in tostring(config.get(cfg_key(platform_id, "boundary." .. channel_id)) or ""):gmatch("[^,]+") do
        boundary[id] = true
    end
    return since, boundary
end

local function save_cursor(platform_id, channel_id, since, boundary)
    config.set(cfg_key(platform_id, "since." .. channel_id), num_str(since) or "0")
    local ids = {}
    for id in pairs(boundary) do ids[#ids + 1] = id end
    table.sort(ids)
    config.set(cfg_key(platform_id, "boundary." .. channel_id), table.concat(ids, ","))
end

-- ---------------------------------------------------------------------------
-- poll
-- ---------------------------------------------------------------------------

local function do_poll(args)
    local platform_id, perr = platform_of(args, "poll")
    if not platform_id then return perr end
    local self, err = resolve_self(platform_id)
    if not self then return err end

    -- With a channel: everything new there is for this caller. Without: a
    -- sweep of every channel the account is in, surfacing only what is
    -- addressed to it.
    local explicit = (args.channel_id ~= nil and args.channel_id ~= "")
    local channels
    if explicit then
        local ch
        ch, err = resolve_channel(platform_id, args.channel_id, args.team_name)
        if not ch then return err end
        channels = { ch }
    else
        channels, err = member_channels(platform_id, self)
        if not channels then return err end
    end

    local items, baselined, unreadable = {}, {}, {}
    local truncated = false
    local author_ids = {}
    -- The first channel that could not be read, as the failure it was.
    local first_failure = nil

    for _, ch in ipairs(channels) do
        local channel_id = ch.id
        local since, boundary = load_cursor(platform_id, channel_id)
        local resp

        if since <= 0 then
            -- First poll on this channel: note where the history ends and
            -- surface nothing — the backlog is not news. The latest post's
            -- update_at is the watermark: it is at least its create_at, so
            -- anything created later is later than it.
            resp = api(platform_id, "GET", { "channels", channel_id, "posts" },
                { query = { { "per_page", "1" } } })
        else
            resp = api(platform_id, "GET", { "channels", channel_id, "posts" },
                { query = { { "since", num_str(since - 1) } } })
        end
        -- A channel that cannot be read is recorded and skipped: its cursor
        -- stays where it was, so the next poll tries it again, and what the
        -- channels before it gathered is still delivered (#415). Only a
        -- sweep in which EVERY channel refused is itself a failure — that
        -- is judged after the loop.
        if resp.status ~= 200 then
            local failure = fail_for("poll", resp)
            failure.error = failure.error .. " [channel " .. channel_label(ch) .. "]"
            unreadable[#unreadable + 1] = { channel = channel_label(ch), channel_id = channel_id,
                error = failure.error, http_status = failure.http_status }
            first_failure = first_failure or failure
            goto continue
        end
        local data = json_decode_safe(resp.body)
        if type(data) ~= "table" then
            local failure = { success = false,
                error = "poll: unexpected answer from the posts of " .. channel_label(ch) }
            unreadable[#unreadable + 1] = { channel = channel_label(ch), channel_id = channel_id,
                error = failure.error }
            first_failure = first_failure or failure
            goto continue
        end

        local top, new_boundary = top_of(data)
        if since > 0 then
            -- The server caps one since-scan at 1000 changed posts and
            -- offers no cursor for the rest: say so, never pass it off as quiet.
            if type(data.order) == "table" and #data.order >= POLL_CAP then
                truncated = true
                log.warn("[mattermost] poll on " .. channel_label(ch) .. " reached the server's "
                    .. tostring(POLL_CAP) .. "-post scan cap — some posts may be missing")
            end

            local batch = {}
            for _, entry in ipairs(posts_oldest_first(data)) do
                local post = entry.post
                -- New, as opposed to a thread's root (the server returns it
                -- with each reply) or a post edited since it was last seen.
                local fresh = entry.at > since
                    or (entry.at == since and not boundary[entry.id])
                if fresh
                    and (tonumber(post.delete_at) or 0) <= 0
                    and post.user_id ~= self.id
                    and (post.type or "") == "" then
                    local root = nil
                    if type(post.root_id) == "string" and post.root_id ~= "" then
                        root = data.posts[post.root_id]
                    end
                    local own_root = type(root) == "table" and root.user_id == self.id
                    local mentioned = has_handle(post.message, self.username)
                    local to_all = mentions_all(post.message)
                    local direct = (ch.type == "D" or ch.type == "G")
                    if explicit or direct or mentioned or to_all or own_root then
                        local view = post_view(post, entry.id, {})
                        view.channel_id = channel_id
                        view.channel = channel_label(ch)
                        view.channel_type = ch.type or ""
                        view.mentions_me = mentioned
                        view.mentions_all = to_all
                        view.reply_to_own_post = own_root
                        batch[#batch + 1] = view
                        author_ids[post.user_id or ""] = true
                    end
                end
            end
            for _, view in ipairs(batch) do items[#items + 1] = view end
        end

        if top > 0 or since <= 0 then
            -- A channel that was empty at its first poll takes a cursor of 1:
            -- the next poll is then a normal read from the beginning, and the
            -- first post there is news instead of being swallowed by a
            -- baseline that would otherwise repeat on every poll.
            save_cursor(platform_id, channel_id, math.max(top, 1), new_boundary)
        end
        if since <= 0 then
            baselined[#baselined + 1] = channel_label(ch)
        end
        ::continue::
    end

    -- Every channel refused the read (an explicit poll of one channel that
    -- refuses included): nothing was read, so this is the failed poll it
    -- always was.
    if #unreadable > 0 and #unreadable == #channels then
        return first_failure
    end

    local ids = {}
    for id in pairs(author_ids) do ids[#ids + 1] = id end
    local users = lookup_users(platform_id, ids)
    for _, view in ipairs(items) do
        local u = users[view.author_id]
        if u then
            view.author_handle = u.username or ""
            view.author_display = display_name(u)
        end
    end

    local summary
    if #items > 0 then
        if explicit then
            -- Everything new was asked for, addressed or not.
            summary = tostring(#items) .. " post(s) new in " .. channel_label(channels[1])
        else
            summary = tostring(#items) .. " post(s) addressed to @" .. self.username
                .. " across " .. tostring(#channels) .. " channel(s) polled"
        end
    elseif #baselined > 0 then
        summary = "nothing surfaced — this was the first poll on " .. tostring(#baselined)
            .. " channel(s), which records where their history ends"
    else
        summary = "nothing new across " .. tostring(#channels) .. " channel(s) polled"
    end
    if #unreadable > 0 then
        summary = summary .. "; " .. tostring(#unreadable) .. " channel(s) could not be read"
    end

    -- A JSON digest, like mastodon's poll — under `posts`, not `mentions`:
    -- the kernel's post-poll pass vaults the attachments of a `mentions`
    -- digest, and Mattermost's files are not fetchable without this
    -- adapter's token (file_list says why).
    local digest = {
        summary = summary,
        self = { id = self.id, username = self.username },
        posts = items
    }
    if #baselined > 0 then digest.baselined = baselined end
    if truncated then digest.truncated = true end
    -- The channels this sweep could not read, each {channel, channel_id,
    -- error, http_status}: the caller reports them; the rest of the digest
    -- stands.
    if #unreadable > 0 then digest.errors = unreadable end
    return { success = true, output = digest }
end

-- ---------------------------------------------------------------------------
-- read
-- ---------------------------------------------------------------------------

local function do_read(args)
    local platform_id, perr = platform_of(args, "read")
    if not platform_id then return perr end

    local limit = math.floor(tonumber(args.limit) or 30)
    if limit < 1 then limit = 1 end
    if limit > 200 then limit = 200 end   -- web/params.go: per_page caps at 200

    local resp, where
    if args.thread_of ~= nil and args.thread_of ~= "" then
        if not is_id(args.thread_of) then
            return { success = false, error = "read: thread_of must be a post id" }
        end
        where = { id = "", name = "the thread of post " .. args.thread_of }
        resp = api(platform_id, "GET", { "posts", args.thread_of, "thread" })
    else
        local ch, err = resolve_channel(platform_id, args.channel_id, args.team_name)
        if not ch then return err end
        where = { id = ch.id, name = channel_label(ch) }
        resp = api(platform_id, "GET", { "channels", ch.id, "posts" },
            { query = { { "page", "0" }, { "per_page", tostring(limit) } } })
    end
    if resp.status ~= 200 then return fail_for("read", resp) end
    local data = json_decode_safe(resp.body)
    if type(data) ~= "table" then
        return { success = false, error = "read: unexpected answer from " .. where.name }
    end

    local entries, ids = {}, {}
    local author_ids = {}
    for _, entry in ipairs(posts_oldest_first(data)) do
        local post = entry.post
        -- A system post carries no text — it is a join or leave notice.
        if (post.type or "") == "" and (tonumber(post.delete_at) or 0) <= 0 then
            entries[#entries + 1] = entry
            if post.user_id and not author_ids[post.user_id] then
                author_ids[post.user_id] = true
                ids[#ids + 1] = post.user_id
            end
        end
    end
    local users = lookup_users(platform_id, ids)
    local posts = {}
    for i, entry in ipairs(entries) do
        posts[i] = post_view(entry.post, entry.id, users)
    end

    return {
        success = true,
        output = {
            summary = tostring(#posts) .. " post(s) from " .. where.name,
            channel = { id = where.id, name = where.name },
            posts = posts
        }
    }
end

-- ---------------------------------------------------------------------------
-- Sending
-- ---------------------------------------------------------------------------

local function required_content(args, action)
    local content = args.content
    if type(content) ~= "string" or content == "" then
        return nil, { success = false, error = action .. ": content is required" }
    end
    return content
end

--- Split text into chunks of at most `limit` bytes at natural boundaries
--- (paragraph > line > space), preserving code-fence pairing across chunks.
--- Port of discord.lua split_for_limit (#30): the yielded text is the
--- contract with the reader; NO truncation of message content.
local function split_for_limit(text, limit)
    limit = limit or 500
    if limit < 16 then limit = 16 end
    if #text <= limit then return { text } end

    local budget = limit - 8  -- reserve ``` close+reopen headroom
    local chunks, pos, fence_open = {}, 1, false

    local function count_fences(s)
        local n, i = 0, 1
        while true do
            local f = s:find("```", i, true)
            if not f then break end
            n = n + 1
            i = f + 3
        end
        return n
    end

    while pos <= #text do
        local cap = fence_open and (budget - 4) or budget
        local endp = pos + cap - 1
        if endp > #text then endp = #text end

        local brk
        if endp >= #text then
            brk = #text + 1
        else
            -- +2 so a boundary straddling the window edge is found
            local window = text:sub(pos, endp + 2)
            local m = window:match(".*\n\n") or window:match(".*\n") or window:match(".* ")
            if m and #m > 0 then
                brk = pos + #m
            else
                brk = endp + 1
            end
            if brk > endp + 3 then brk = endp + 1 end
        end
        if brk <= pos then brk = pos + 1 end

        local body = text:sub(pos, brk - 1)
        local fences = count_fences(body)
        local open_after = (fences % 2 == 1) ~= fence_open
        local is_last = brk > #text

        -- Opener-straddle guard: if the body ends with a fence opener line,
        -- pull the break back so the fence starts whole in the next chunk; if
        -- the opener sits at the body start, extend to the full cap instead.
        local function opener_tail(s)
            local f = s:match("```([^`]*)$")
            if f == nil then return false end
            return f == "" or (f:sub(-1) == "\n" and f:sub(1, -2):find("\n") == nil)
        end

        if open_after and not is_last and opener_tail(body) then
            local ms, me = body:find("```[^`]*$")
            if ms then
                if ms > 1 then
                    local before = body:sub(1, ms - 1)
                    local nl = before:match(".*\n")
                    local cutpos = nl and #nl or 0
                    if cutpos > 0 then
                        brk = pos + cutpos
                        body = text:sub(pos, brk - 1)
                    else
                        brk = endp + 1
                        body = text:sub(pos, brk - 1)
                    end
                else
                    brk = endp + 1
                    body = text:sub(pos, brk - 1)
                end
                fences = count_fences(body)
                open_after = (fences % 2 == 1) ~= fence_open
            end
        end
        pos = brk

        local chunk = fence_open and ("```\n" .. body) or body
        is_last = pos > #text
        if open_after and not is_last then
            chunk = chunk .. "\n```"
            fence_open = true
        else
            fence_open = open_after
        end
        chunks[#chunks + 1] = chunk
    end
    return chunks
end

--- split_for_limit measures in bytes and, at a hard break, cuts at a byte:
--- a run longer than the budget with no space or line in it can leave a
--- multi-byte character split across two chunks. Mattermost counts a post
--- in characters, so its own check would pass that, and a store that
--- enforces UTF-8 (PostgreSQL does) refuses the row. This moves the cut:
--- the head of a split character goes to the chunk after it. Only bytes
--- move, so the chunks still concatenate to the text, and no chunk grows
--- by more than three (the margin send_chunks leaves is larger than that).
local function rune_safe(chunks)
    local OPENER, CLOSER = "```\n", "\n```"
    local function lead_len(b)
        if b >= 0xF0 then return 4 end
        if b >= 0xE0 then return 3 end
        if b >= 0xC0 then return 2 end
        return 1
    end
    for i = 1, #chunks - 1 do
        local chunk = chunks[i]
        local closer = ""
        if chunk:sub(-4) == CLOSER then
            closer, chunk = CLOSER, chunk:sub(1, -5)
        end
        local n = #chunk
        local tail = 0
        while tail < 3 do
            local b = string.byte(chunk, n - tail)
            if not b or b < 0x80 or b >= 0xC0 then break end
            tail = tail + 1
        end
        -- `tail` continuation bytes, then the byte before them: the head of
        -- a split character when that byte is a lead declaring MORE than
        -- tail + 1. With tail = 0 that is a chunk ending on a bare lead
        -- byte — the usual shape of a hard cut through 3-byte characters.
        local lead_at = n - tail
        local lead = string.byte(chunk, lead_at)
        if lead and lead_len(lead) > tail + 1 then
            local moved = chunk:sub(lead_at)
            local rest = chunks[i + 1]
            if rest:sub(1, 4) == OPENER then
                chunks[i + 1] = OPENER .. moved .. rest:sub(5)
            else
                chunks[i + 1] = moved .. rest
            end
            chunks[i] = chunk:sub(1, lead_at - 1) .. closer
        end
    end
    return chunks
end

--- Post `content` to a channel, split at natural boundaries when it is over
--- the server's limit; every part after the first is a reply in the first
--- one's thread. `root_id` posts into an existing thread.
--- Answers a receipt { post_id, thread_root, parts, limit, source }, or nil
--- and a failure — the failure is the second value, as it is everywhere
--- else in this file.
local function send_chunks(platform_id, channel_id, content, root_id, file_ids, action)
    local limit, source = post_size_limit(platform_id)
    local chunks = rune_safe(split_for_limit(content, limit - 16))
    local first = nil
    local thread_root = nil
    if type(root_id) == "string" and root_id ~= "" then thread_root = root_id end
    for idx, chunk in ipairs(chunks) do
        local body = { channel_id = channel_id, message = chunk }
        if idx == 1 then
            if thread_root then body.root_id = thread_root end
            if file_ids then body.file_ids = file_ids end
        else
            body.root_id = first
        end
        local resp = api(platform_id, "POST", { "posts" }, { json = body })
        if resp.status ~= 201 then
            local failure = fail_for(action, resp)
            if server_error_id(resp) == "model.post.is_valid.message_length.app_error" then
                -- The server's limit is below the one this send was split for
                -- (it moved, or a read fell back to the default): drop the
                -- cached value, so that a retry reads it again.
                config.set(cfg_key(platform_id, "max_post_size"), "")
                failure.error = failure.error .. " — the server's post limit is below the "
                    .. tostring(limit) .. " characters this send was split for; the cached limit"
                    .. " was dropped, so a retry reads it again"
            end
            if idx > 1 then
                failure.error = failure.error .. " — " .. tostring(idx - 1) .. " of " .. tostring(#chunks)
                    .. " part(s) were already delivered, the first as post " .. tostring(first)
            end
            failure.post_id = first
            return nil, failure
        end
        if idx == 1 then
            local data = json_decode_safe(resp.body)
            if type(data) == "table" then first = data.id end
            if not first then
                return nil, { success = false,
                    error = action .. ": the server took the post (201) but its answer carries no id — nothing further was sent" }
            end
        end
    end
    if #chunks > 1 then
        log.info("[mattermost] " .. action .. " auto-split into " .. tostring(#chunks) .. " posts (a thread)")
    end
    return { post_id = first, thread_root = thread_root, parts = #chunks, limit = limit, source = source }
end

--- The result of a send. `data.post_id` is the shape the kernel's bridge
--- reads after post and reply (ChannelsTool.cpp) — forward-compatible only:
--- the callback it feeds has no caller on dev today.
local function sent(action, ch, receipt)
    local summary
    if action == "reply" then
        summary = "Replied as post " .. receipt.post_id .. " in the thread of " .. receipt.thread_root
    else
        summary = "Posted " .. receipt.post_id .. " to " .. channel_label(ch)
    end
    if receipt.parts > 1 then
        summary = summary .. " — " .. tostring(receipt.parts) .. " parts, the rest in its thread"
    end
    return {
        success = true,
        post_id = receipt.post_id,
        channel_id = ch.id,
        output = {
            data = {
                post_id = receipt.post_id,
                channel_id = ch.id,
                root_id = receipt.thread_root or "",
                parts = receipt.parts
            },
            summary = summary,
            limit = { chars = receipt.limit, source = receipt.source }
        }
    }
end

local function do_post(args)
    local platform_id, perr = platform_of(args, "post")
    if not platform_id then return perr end
    local content, cerr = required_content(args, "post")
    if not content then return cerr end
    local ch, err = resolve_channel(platform_id, args.channel_id, args.team_name)
    if not ch then return err end
    if args.root_id ~= nil and args.root_id ~= "" and not is_id(args.root_id) then
        return { success = false, error = "post: root_id must be a post id" }
    end

    local receipt, failure = send_chunks(
        platform_id, ch.id, content, args.root_id, nil, "post")
    if not receipt then return failure end
    return sent("post", ch, receipt)
end

local function do_reply(args)
    local platform_id, perr = platform_of(args, "reply")
    if not platform_id then return perr end
    local content, cerr = required_content(args, "reply")
    if not content then return cerr end
    local post_id = args.post_id
    if not is_id(post_id) then
        return { success = false,
            error = "reply: post_id is required — the id of the post being replied to" }
    end

    -- A reply always lands in a thread, and that is the thread of the post
    -- being answered: its root when it has one, the post itself when it IS
    -- the root. (ChannelsTool.cpp fills a missing root_id for a reply the
    -- same way: the arrival's thread root, else the arrival's own id. It
    -- fills no channel.) With post_id, root_id and channel_id all given
    -- there is nothing to look up; otherwise the post itself says.
    local channel_id, root_id = args.channel_id, args.root_id
    if type(root_id) ~= "string" then root_id = "" end
    local have_channel = (channel_id ~= nil and channel_id ~= "")
    if not (root_id ~= "" and have_channel) then
        local resp = api(platform_id, "GET", { "posts", post_id })
        if resp.status ~= 200 then return fail_for("reply", resp) end
        local data = json_decode_safe(resp.body)
        if type(data) ~= "table" or not is_id(data.channel_id) then
            return { success = false, error = "reply: could not read post " .. post_id }
        end
        if not have_channel then channel_id = data.channel_id end
        root_id = post_id
        if type(data.root_id) == "string" and is_id(data.root_id) then root_id = data.root_id end
    end
    if not is_id(root_id) then
        return { success = false, error = "reply: root_id must be the id of the post's thread root" }
    end

    local ch = { id = channel_id }
    if not is_id(channel_id) then
        local resolved
        resolved, err = resolve_channel(platform_id, channel_id, args.team_name)
        if not resolved then return err end
        ch = resolved
    end

    local receipt, failure = send_chunks(
        platform_id, ch.id, content, root_id, nil, "reply")
    if not receipt then return failure end
    return sent("reply", ch, receipt)
end

local function do_delete_post(args)
    local platform_id, perr = platform_of(args, "delete_post")
    if not platform_id then return perr end
    local post_id = args.post_id
    if not is_id(post_id) then
        return { success = false, error = "delete_post: post_id is required — the id of the post to delete" }
    end
    local resp = api(platform_id, "DELETE", { "posts", post_id })
    if resp.status ~= 200 then return fail_for("delete_post", resp) end
    return {
        success = true,
        output = {
            data = { post_id = post_id, deleted = true },
            summary = "Deleted post " .. post_id
        }
    }
end

-- ---------------------------------------------------------------------------
-- Reactions
-- ---------------------------------------------------------------------------

--- An emoji name: letters, digits, "_", "-" and "+". ":thumbsup:" is
--- accepted and the colons dropped; anything else is not a name.
local function emoji_name(v)
    if type(v) ~= "string" then return nil end
    local name = v:match("^%s*:?([^%s:]+):?%s*$")
    if not name then return nil end
    name = name:lower()
    if not name:match("^[%w_%-%+]+$") then return nil end
    return name
end

local function reaction_args(args, action)
    local emoji = emoji_name(args.emoji)
    if not emoji then
        return nil, nil, { success = false,
            error = action .. ": emoji is required — a name such as thumbsup or :thumbsup:" }
    end
    if not is_id(args.post_id) then
        return nil, nil, { success = false,
            error = action .. ": post_id is required — the id of the post to react to" }
    end
    return args.post_id, emoji
end

--- saveReaction takes the session's own user id and no other (403), and
--- "me" is not a valid id on that route (400): the real id, always.
--- It answers 200 — also when the reaction already existed.
local function do_react(args)
    local platform_id, perr = platform_of(args, "react")
    if not platform_id then return perr end
    local post_id, emoji, aerr = reaction_args(args, "react")
    if not post_id then return aerr end
    local self, err = resolve_self(platform_id)
    if not self then return err end

    local resp = api(platform_id, "POST", { "reactions" },
        { json = { user_id = self.id, post_id = post_id, emoji_name = emoji } })
    if resp.status ~= 200 and resp.status ~= 201 then return fail_for("react", resp) end
    return {
        success = true,
        output = {
            data = { post_id = post_id, emoji = emoji },
            summary = "Reacted with :" .. emoji .. ": on post " .. post_id
        }
    }
end

--- DELETE /users/{user_id}/posts/{post_id}/reactions/{emoji_name} — one's
--- own reaction only, and the route wants the real user id.
local function do_unreact(args)
    local platform_id, perr = platform_of(args, "unreact")
    if not platform_id then return perr end
    local post_id, emoji, aerr = reaction_args(args, "unreact")
    if not post_id then return aerr end
    local self, err = resolve_self(platform_id)
    if not self then return err end

    local resp = api(platform_id, "DELETE", { "users", self.id, "posts", post_id, "reactions", emoji })
    if resp.status ~= 200 then return fail_for("unreact", resp) end
    return {
        success = true,
        output = {
            data = { post_id = post_id, emoji = emoji },
            summary = "Removed the reaction :" .. emoji .. ": from post " .. post_id
        }
    }
end

-- ---------------------------------------------------------------------------
-- send_media
-- ---------------------------------------------------------------------------

--- The kernel resolves files[] into _media_files descriptors (path, size,
--- filename, mime) and strips anything the model put under that name. The
--- bytes are then uploaded in ONE multipart request — the form field
--- channel_id, the parts named `files`, exactly as api4/file.go's
--- uploadFileStream reads them — and the returned file ids go on the post.
local function do_send_media(args)
    local platform_id, perr = platform_of(args, "send_media")
    if not platform_id then return perr end
    local ch, err = resolve_channel(platform_id, args.channel_id, args.team_name)
    if not ch then return err end
    local media = args._media_files
    if type(media) ~= "table" or #media == 0 then
        return { success = false,
            error = "send_media: no resolved attachments — pass files[] (the kernel resolves them to _media_files)" }
    end

    local files = {}
    for i, f in ipairs(media) do
        if type(f) ~= "table" or type(f.path) ~= "string" or f.path == "" then
            return { success = false,
                error = "send_media: file " .. tostring(i) .. " carries no path — the kernel resolver must provide _media_files[].path" }
        end
        files[#files + 1] = {
            path = f.path,
            field = "files",
            filename = f.filename or ("attachment" .. tostring(i)),
            mime = f.mime or "application/octet-stream"
        }
    end

    -- The upload seam is its own primitive (file bytes never enter Lua), so
    -- it gets the token and the backoff by hand, as api() would.
    local left = backoff_left(platform_id)
    if left > 0 then
        return fail_for("send_media", { status = 0, backoff = left,
            body = "rate limited earlier, backing off for " .. tostring(left) .. "s more" })
    end
    local base
    base, err = get_server_url(platform_id)
    if not base then return fail_for("send_media", { status = 0, error = err }) end
    local token
    token, err = get_token(platform_id)
    if not token then return fail_for("send_media", { status = 0, error = err }) end

    local ok, up = pcall(animus.http_upload, base .. "/api/v4/files", {
        headers = { ["Authorization"] = "Bearer " .. token },
        fields = { channel_id = ch.id },
        files = files,
        timeout = 120
    })
    if not ok then
        return { success = false, error = "send_media failed (upload raised): " .. tostring(up) }
    end
    if type(up) ~= "table" or up.status ~= 201 then
        if type(up) == "table" and (up.status == 429 or up.status == 503) then
            note_rate_limit(platform_id, up)
        end
        -- An operational failure from the seam is { status = 0, error = ... }.
        local why = (type(up) == "table" and (up.error or up.body)) or "the upload returned no response"
        return { success = false,
            error = "send_media failed (upload, HTTP "
                .. tostring(type(up) == "table" and up.status or 0) .. "): " .. truncate(trimmed(tostring(why)), 400) }
    end

    -- FileUploadResponse: { file_infos = [FileInfo...], client_ids = [...] }
    local data = json_decode_safe(up.body)
    local infos = (type(data) == "table" and type(data.file_infos) == "table") and data.file_infos or nil
    if not infos or #infos ~= #files then
        return { success = false,
            error = "send_media: the upload answered without one file_infos entry per file — nothing was posted" }
    end
    local file_ids = {}
    for i, info in ipairs(infos) do
        if type(info) ~= "table" or not is_id(info.id) then
            return { success = false,
                error = "send_media: file_infos[" .. tostring(i) .. "] carries no id — nothing was posted" }
        end
        file_ids[i] = info.id
    end

    local text = args.text or args.content or ""
    if type(text) ~= "string" then text = "" end
    local receipt, failure = send_chunks(
        platform_id, ch.id, text, args.root_id, file_ids, "send_media")
    if not receipt then return failure end
    local result = sent("post", ch, receipt)
    result.output.summary = "Posted " .. tostring(#file_ids) .. " file(s) as post " .. receipt.post_id
        .. " to " .. channel_label(ch)
    return result
end

-- ---------------------------------------------------------------------------
-- Membership
-- ---------------------------------------------------------------------------

--- addChannelMember is idempotent: a user who is already in the channel is
--- skipped and the call still answers 201. A direct or group channel
--- answers 400, a private one needs an invitation — both come back as they
--- are, with the server's error id.
local function do_join(args)
    local platform_id, perr = platform_of(args, "join")
    if not platform_id then return perr end
    local ref, team_name = args.channel_id, args.team_name
    if ref == nil or ref == "" then
        return { success = false,
            error = "join: channel_id is required — a channel id, or a channel name" }
    end
    local self, err = resolve_self(platform_id)
    if not self then return err end

    local ch, cerr
    if team_name ~= nil and team_name ~= "" and not is_id(ref) then
        -- A channel this account is not in yet cannot be among its own.
        ch, cerr = channel_by_team_name(platform_id, team_name, ref)
    else
        ch, cerr = resolve_channel(platform_id, ref, team_name)
    end
    if not ch then return cerr end

    local resp = api(platform_id, "POST", { "channels", ch.id, "members" },
        { json = { user_id = self.id } })
    if resp.status ~= 201 then return fail_for("join", resp) end
    return {
        success = true,
        output = {
            data = { channel_id = ch.id, joined = true },
            summary = "Joined " .. channel_label(ch)
        }
    }
end

--- removeChannelMember answers 200 with a status body.
local function do_leave(args)
    local platform_id, perr = platform_of(args, "leave")
    if not platform_id then return perr end
    local ch, err = resolve_channel(platform_id, args.channel_id, args.team_name)
    if not ch then return err end
    local self, serr = resolve_self(platform_id)
    if not self then return serr end

    local resp = api(platform_id, "DELETE", { "channels", ch.id, "members", self.id })
    if resp.status ~= 200 then return fail_for("leave", resp) end
    return {
        success = true,
        output = {
            data = { channel_id = ch.id, joined = false },
            summary = "Left " .. channel_label(ch)
        }
    }
end

-- ---------------------------------------------------------------------------
-- list_channels and verify
-- ---------------------------------------------------------------------------

local function do_list_channels(args)
    local platform_id, perr = platform_of(args, "list_channels")
    if not platform_id then return perr end
    local self, err = resolve_self(platform_id)
    if not self then return err end
    local list, lerr = member_channels(platform_id, self)
    if not list then return lerr end

    local team_count, seen = 0, {}
    for _, ch in ipairs(list) do
        if ch.team_id ~= "" and not seen[ch.team_id] then
            seen[ch.team_id] = true
            team_count = team_count + 1
        end
    end
    return {
        success = true,
        output = {
            data = { channels = list },
            summary = tostring(#list) .. " channel(s) across " .. tostring(team_count) .. " team(s)"
        }
    }
end

--- Who the server says this token is, right now. The e-mail address the
--- User record carries is deliberately not in the output.
local function do_verify(args)
    local platform_id, perr = platform_of(args, "verify")
    if not platform_id then return perr end
    local self, err = resolve_self(platform_id)
    if not self then return err end

    local resp = api(platform_id, "GET", { "users", "me" })
    if resp.status ~= 200 then return fail_for("verify", resp) end
    local user = json_decode_safe(resp.body)
    if type(user) ~= "table" then
        return { success = false, error = "verify: unexpected answer from GET /api/v4/users/me" }
    end

    local teams = {}
    local tresp = api(platform_id, "GET", { "users", self.id, "teams" })
    if tresp.status == 200 then
        local data = json_decode_safe(tresp.body)
        if type(data) == "table" then
            for _, t in ipairs(data) do
                if type(t) == "table" and t.id then
                    teams[#teams + 1] = { id = t.id, name = t.name or "" }
                end
            end
        end
    end

    local limit, source = post_size_limit(platform_id)
    local is_bot = (user.is_bot == true)
    return {
        success = true,
        output = {
            data = {
                id = self.id,
                username = self.username,
                roles = tostring(user.roles or ""),
                is_bot = is_bot,
                teams = teams,
                post_size_limit = limit,
                post_size_limit_source = source
            },
            summary = "Authenticated as @" .. self.username .. " ("
                .. (is_bot and "a bot account" or "a user") .. ") in " .. tostring(#teams)
                .. " team(s); the post limit is " .. tostring(limit) .. " characters (" .. source .. ")"
        }
    }
end

-- ---------------------------------------------------------------------------
-- Registration
-- ---------------------------------------------------------------------------

local PLATFORM_NOTE = "channel ID, or the name of a channel this account is a member of"

animus.register_channel({
    id = "mattermost",
    name = "Mattermost",
    capabilities = {"read", "write", "react"},
    actions = {
        "verify", "list_channels", "read", "poll",
        "post", "reply", "delete_post", "react", "unreact", "send_media",
        "join", "leave"
    },
    schema = {
        verify = {
            -- No required params. Every action takes platform_id: "mattermost:<name>"
        },
        list_channels = {
            -- No required params
        },
        read = {
            { name = "channel_id", type = "string", required = false, description = PLATFORM_NOTE .. " (required unless thread_of is given)" },
            { name = "thread_of", type = "string", required = false, description = "Post ID: read that post's thread instead of the channel's latest posts" },
            { name = "team_name", type = "string", required = false, description = "Narrows a channel name to one team" },
            { name = "limit", type = "integer", required = false, description = "Posts to fetch, 1-200 (default 30), oldest first" }
        },
        poll = {
            { name = "channel_id", type = "string", required = false, description = "Given: everything new in that channel. Omitted: every channel this account is a member of is checked, and only what is addressed to it comes back — mentions, replies in threads it started, and direct or group messages. The first poll on a channel records a baseline and returns nothing" },
            { name = "team_name", type = "string", required = false, description = "Narrows a channel name to one team" }
        },
        post = {
            { name = "channel_id", type = "string", required = true, description = PLATFORM_NOTE },
            { name = "content", type = "string", required = true, description = "Message text. Mattermost renders Markdown, so it is sent as typed; over the server's post limit it is split into a thread" },
            { name = "root_id", type = "string", required = false, description = "Post ID: post into that thread instead of the channel" },
            { name = "team_name", type = "string", required = false, description = "Narrows a channel name to one team" }
        },
        reply = {
            { name = "post_id", type = "string", required = true, description = "ID of the post being replied to — the reply goes in its thread" },
            { name = "content", type = "string", required = true, description = "Reply text, Markdown as typed; split into the thread if over the post limit" },
            { name = "root_id", type = "string", required = false, description = "ID of the post's thread root — the post itself when the post starts a thread. Given together with channel_id, the post is not looked up" },
            { name = "channel_id", type = "string", required = false, description = "Channel ID. Skips a lookup for the post" }
        },
        delete_post = {
            { name = "post_id", type = "string", required = true, description = "ID of the post to delete (this account's own posts)" }
        },
        react = {
            { name = "post_id", type = "string", required = true, description = "ID of the post to react to" },
            { name = "emoji", type = "string", required = true, description = "Emoji name, e.g. thumbsup or :thumbsup:" }
        },
        unreact = {
            { name = "post_id", type = "string", required = true, description = "ID of the post" },
            { name = "emoji", type = "string", required = true, description = "Emoji name, e.g. thumbsup or :thumbsup:" }
        },
        send_media = {
            { name = "channel_id", type = "string", required = true, description = PLATFORM_NOTE },
            { name = "files", type = "array", required = true, description = "Attachments [{ref|path|data, filename?, mime?}] — ref = vault media://sha256; path must live under dataDir; data = base64. The kernel resolves the sources and uploads the bytes" },
            { name = "text", type = "string", required = false, description = "Message text to go with the files (optional — a post with files and no text is allowed)" },
            { name = "root_id", type = "string", required = false, description = "Post ID: post into that thread instead of the channel" },
            { name = "team_name", type = "string", required = false, description = "Narrows a channel name to one team" }
        },
        join = {
            { name = "channel_id", type = "string", required = true, description = "Channel ID, or a channel name" },
            { name = "team_name", type = "string", required = false, description = "With a channel name: also finds a channel this account is not a member of yet" }
        },
        leave = {
            { name = "channel_id", type = "string", required = true, description = PLATFORM_NOTE },
            { name = "team_name", type = "string", required = false, description = "Narrows a channel name to one team" }
        }
    },
    handler = function(args)
        local action = args.action
        if not action or action == "" then
            return { success = false, error = "action is required" }
        end

        if action == "verify" then return do_verify(args)
        elseif action == "list_channels" then return do_list_channels(args)
        elseif action == "read" then return do_read(args)
        elseif action == "poll" then return do_poll(args)
        elseif action == "post" then return do_post(args)
        elseif action == "reply" then return do_reply(args)
        elseif action == "delete_post" then return do_delete_post(args)
        elseif action == "react" then return do_react(args)
        elseif action == "unreact" then return do_unreact(args)
        elseif action == "send_media" then return do_send_media(args)
        elseif action == "join" then return do_join(args)
        elseif action == "leave" then return do_leave(args)
        else return { success = false, error = "unknown action: " .. tostring(action) }
        end
    end
})
