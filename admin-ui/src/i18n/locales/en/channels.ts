export const channels = {
    title: 'Channels',
    empty: 'No channels configured. Add one to get started.',
    createSuccess: 'Channel "{name}" created successfully.',
    updateSuccess: 'Channel "{name}" updated successfully.',
    deleteSuccess: 'Channel "{name}" deleted.',
    columns: {
      name: 'Name',
      type: 'Type',
      identity: 'Identity',
      endpoint: 'Endpoint',
      enabled: 'Enabled',
      connected: 'Connected',
      lastEvent: 'Last Event',
      actions: 'Actions'
    },
    state: {
      connected: 'Connected',
      disconnected: 'Disconnected'
    },
    actions: {
      refresh: 'Refresh',
      add: 'Add Channel',
      cancel: 'Cancel',
      create: 'Create',
      save: 'Save',
      confirmDelete: 'Delete channel "{name}"? This cannot be undone.'
    },
    form: {
      createTitle: 'Add Channel',
      editTitle: 'Edit "{name}"',
      name: 'Channel Name',
      type: 'Channel Type',
      agent: 'Agent',
      minResponseInterval: 'Minimum Response Interval (seconds)',
      aggregationWindow: 'Aggregation Window (milliseconds)',
      allowInterjection: 'Allow Interjection',
      irc: {
        host: 'IRC Server',
        port: 'Port',
        serverPassword: 'Server Password',
        nick: 'Nickname',
        username: 'Username',
        realname: 'Real Name',
        channels: 'Channels',
        channelsHint: 'One per line. Format: #channel [key]',
        agent: 'Agent',
        respondToChannel: 'Respond to channel messages',
        respondToDm: 'Respond to direct messages',
        respondToNotices: 'Respond to notices',
        allowedDmUsers: 'Allowed DM users',
        reconnect: 'Auto-reconnect',
        allowJoinPart: 'Allow channel join/part',
        allowJoinPartHint: 'Let the agent join and leave IRC channels at its discretion (roaming)'
      },
      telegram: {
        botToken: 'Bot Token',
        tokenHint: 'Leave blank to keep existing token'
      },
      vk: {
        accessToken: 'Community Access Token',
        groupId: 'Group ID'
      },
      bluesky: {
        handle: 'Handle',
        appPassword: 'App Password',
        pds: 'PDS URL',
        enablePosts: 'Enable Posts',
        enableDm: 'Enable DM',
        autoReply: 'Auto-Reply',
        replyToAll: 'Reply to All Users',
        replyToUsers: 'Reply to Users (allowlist)'
      },
      mastodon: {
        accessToken: 'Access Token',
        accessTokenHint: 'Leave empty to keep current token',
        instanceUrl: 'Instance URL',
        pollInterval: 'Poll Interval (seconds)'
      },
      mattermost: {
        accessToken: 'Access Token',
        accessTokenHint: 'Leave empty to keep current token',
        serverUrl: 'Server URL',
        pollInterval: 'Poll Interval (seconds)',
        respondToDm: 'Respond to direct messages',
        respondToMentions: 'Respond to mentions',
        respondToChannels: 'Respond to any message in tracked channels',
        respondToChannelsHint: 'Channel names or IDs, one per line. Prefer IDs: an entry that does not match exactly one channel makes this account answer more slowly, direct messages included. Leave empty to answer only direct messages and mentions.'
      },
      email: {
        apiKey: 'AgentMail API Key',
        apiKeyHint: 'Leave empty to keep current key',
        inboxId: 'Inbox ID',
        pollingWait: 'Poll Interval (seconds)'
      },
      twitter: {
        tier: 'API Tier',
        clientId: 'OAuth Client ID',
        clientSecret: 'OAuth Client Secret',
        accessToken: 'Access Token',
        tokenHint: 'Leave blank to keep existing token',
        refreshToken: 'Refresh Token',
        authorize: 'Authorize with Twitter',
        oauthStarted: 'Authorization window opened. Complete the flow in your browser.'
      },
      discord: {
        botToken: 'Bot Token',
        tokenHint: 'Leave blank to keep existing token',
        applicationId: 'Application ID (for slash commands)',
        monitoredChannels: 'Tracked Channels',
        monitoredChannelsHint: 'Channel IDs to track for context (one per line). Messages are logged without triggering responses.',
        monitorAllChannels: 'Track all channels',
        respondToDm: 'Respond to DMs',
        respondToMentions: 'Respond to mentions',
        respondToChannels: 'Respond to any message in tracked channels',
        dmWhitelistEnabled: 'Restrict DMs to allowed users',
        allowedDmUsers: 'Allowed DM users',
        allowedDmUsersHint: 'Discord usernames (one per line). Only these users can DM the bot.'
      },
      slack: {
        botToken: 'Bot Token (xoxb-)',
        tokenHint: 'Leave blank to keep existing token',
        appToken: 'App Token (xapp-)',
        appTokenHint: 'For Socket Mode (Phase 2). Optional for Phase 1.',
        monitoredChannels: 'Monitored Channels (override)',
        monitoredChannelsHint: 'Bot auto-monitors all channels it\'s a member of. Only add IDs here to restrict scope.',
        respondToMentions: "Respond to {'@'}mentions",
        respondToAll: 'Respond to all messages (ignores mention filter)',
        threadedReplies: 'Thread replies in channels (each message starts a thread)'
      },
      nextcloud: {
        serverUrl: 'Server URL',
        username: 'Username',
        appPassword: 'App Password',
        watchTokens: 'Watch Tokens (optional)',
        watchTokensHint: 'Conversation tokens to monitor. Leave empty for all.',
        respondInDm: 'Respond to direct messages',
        respondInGroupOnMention: 'Respond to mentions in group chats',
        mentionTrigger: 'Mention trigger string'
      }
    }
  } as const;
