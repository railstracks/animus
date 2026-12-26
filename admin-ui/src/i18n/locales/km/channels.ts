export const channels = {
    title: 'ឆានែល',
    empty: 'មិនមានបណ្តាញដែលបានកំណត់រចនាសម្ព័ន្ធទេ។ បន្ថែមមួយដើម្បីចាប់ផ្តើម។',
    createSuccess: 'ប៉ុស្តិ៍ "{name}" បានបង្កើតដោយជោគជ័យ។',
    updateSuccess: 'ប៉ុស្តិ៍ "{name}" បានធ្វើបច្ចុប្បន្នភាពដោយជោគជ័យ។',
    deleteSuccess: 'ឆានែល "{name}" ត្រូវបានលុប។',
    columns: {
      name: 'ឈ្មោះ',
      type: 'ប្រភេទ',
      identity: 'អត្តសញ្ញាណ',
      endpoint: 'ចំណុចបញ្ចប់',
      enabled: 'បានបើក',
      connected: 'បានភ្ជាប់',
      lastEvent: 'ព្រឹត្តិការណ៍ចុងក្រោយ',
      actions: 'សកម្មភាព'
    },
    state: {
      connected: 'បានភ្ជាប់',
      disconnected: 'បានផ្ដាច់'
    },
    actions: {
      refresh: 'ធ្វើឱ្យស្រស់',
      add: 'បន្ថែមឆានែល',
      cancel: 'បោះបង់',
      create: 'បង្កើត',
      save: 'រក្សាទុក',
      confirmDelete: 'លុបឆានែល "{name}"? នេះមិនអាចត្រឡប់វិញបានទេ។'
    },
    form: {
      createTitle: 'បន្ថែមឆានែល',
      editTitle: 'កែសម្រួល "{name}"',
      name: 'ឈ្មោះឆានែល',
      type: 'ប្រភេទឆានែល',
      agent: 'ភ្នាក់ងារ',
      minResponseInterval: 'ចន្លោះពេលឆ្លើយតបអប្បបរមា (វិនាទី)',
      allowInterjection: 'អនុញ្ញាតឱ្យចូលទៅជួយ',
      irc: {
        host: 'ម៉ាស៊ីនមេ IRC',
        port: 'ច្រក',
        serverPassword: 'ពាក្យសម្ងាត់ម៉ាស៊ីនមេ',
        nick: 'ឈ្មោះហៅក្រៅ',
        username: 'ឈ្មោះអ្នកប្រើប្រាស់',
        realname: 'ឈ្មោះពិត',
        channels: 'ឆានែល',
        channelsHint: 'មួយក្នុងមួយជួរ។ ទម្រង់៖ #channel [គន្លឹះ]',
        agent: 'ភ្នាក់ងារ',
        respondToChannel: 'ឆ្លើយតបទៅនឹងសាររបស់ប៉ុស្តិ៍',
        respondToDm: 'ឆ្លើយតបទៅនឹងសារផ្ទាល់',
        respondToNotices: 'ឆ្លើយតបទៅនឹងការជូនដំណឹង',
        allowedDmUsers: 'អ្នកប្រើប្រាស់ DM ត្រូវបានអនុញ្ញាត',
        reconnect: 'ភ្ជាប់ឡើងវិញដោយស្វ័យប្រវត្តិ'
      },
      telegram: {
        botToken: 'Bot Token',
        tokenHint: 'ទុក​ទទេ​ដើម្បី​រក្សា​សញ្ញា​សម្ងាត់​ដែល​មាន​ស្រាប់'
      },
      vk: {
        accessToken: 'និមិត្តសញ្ញាចូលប្រើសហគមន៍',
        groupId: 'លេខសម្គាល់ក្រុម'
      },
      bluesky: {
        handle: 'ដៃ',
        appPassword: 'ពាក្យសម្ងាត់កម្មវិធី',
        pds: 'PDS URL',
        enablePosts: 'បើក​ប្រកាស',
        enableDm: 'បើក​សារផ្ទាល់',
        autoReply: 'Auto-Reply',
        replyToAll: 'Reply to All Users',
        replyToUsers: 'Reply to Users (allowlist)'
      },
      mastodon: {
        accessToken: 'ថូខឹនចូលដំណើរការ',
        accessTokenHint: 'ទុកឲ្យទំនេរដើម្បីរក្សាថូខឹនបច្ចុប្បន្ន',
        instanceUrl: 'URL របស់ instance',
        pollInterval: 'ចន្លោះពេល poll (វិនាទី)'
      },
      mattermost: {
        accessToken: 'ថូខឹនចូលដំណើរការ',
        accessTokenHint: 'ទុកឲ្យទំនេរដើម្បីរក្សាថូខឹនបច្ចុប្បន្ន',
        serverUrl: 'URL របស់ម៉ាស៊ីនមេ',
        pollInterval: 'ចន្លោះពេល poll (វិនាទី)',
        respondToDm: 'ឆ្លើយតបទៅនឹងសារផ្ទាល់',
        respondToMentions: 'ឆ្លើយតបទៅនឹងការលើកឡើង',
        respondToChannels: 'ឆ្លើយតបរាល់សារក្នុងឆានែលដែលតាមដាន',
        respondToChannelsHint: 'ឈ្មោះឆានែល ឬ លេខសម្គាល់ មួយក្នុងមួយបន្ទាត់។ គួរប្រើលេខសម្គាល់: ធាតុដែលមិនត្រូវជាមួយឆានែលមួយពិតប្រាកដ ធ្វើឱ្យគណនីនេះឆ្លើយតបយឺតជាងមុន រួមទាំងសារផ្ទាល់ផងដែរ។ ទុកទទេ ដើម្បីឆ្លើយតបតែសារផ្ទាល់ និងការលើកឡើងប៉ុណ្ណោះ។'
      },
      email: {
        apiKey: 'AgentMail API Key',
        apiKeyHint: 'ទុក​ទទេ​ដើម្បី​រក្សា​សោ​បច្ចុប្បន្ន',
        inboxId: 'លេខសម្គាល់ប្រអប់សំបុត្រ',
        pollingWait: 'ចន្លោះពេលបោះឆ្នោត (វិនាទី)'
      },
      twitter: {
        tier: 'កម្រិត API',
        clientId: 'លេខសម្គាល់អតិថិជន OAuth',
        clientSecret: 'អាថ៌កំបាំងអតិថិជន OAuth',
        accessToken: 'ចូលប្រើនិមិត្តសញ្ញា',
        tokenHint: 'ទុក​ទទេ​ដើម្បី​រក្សា​សញ្ញា​សម្ងាត់​ដែល​មាន​ស្រាប់',
        refreshToken: 'ផ្ទុកថូខឹនឡើងវិញ',
        authorize: 'ផ្តល់សិទ្ធិជាមួយ Twitter',
        oauthStarted: 'បង្អួចអនុញ្ញាតបានបើក។ បំពេញលំហូរនៅក្នុងកម្មវិធីរុករករបស់អ្នក។'
      },
      discord: {
        botToken: 'Bot Token',
        tokenHint: 'ទុក​ទទេ​ដើម្បី​រក្សា​សញ្ញា​សម្ងាត់​ដែល​មាន​ស្រាប់',
        applicationId: 'លេខសម្គាល់កម្មវិធី (សម្រាប់ពាក្យបញ្ជាកាត់)',
        monitoredChannels: 'ឆានែលដែលតាមដាន',
        monitoredChannelsHint: 'លេខសម្គាល់ឆានែលសម្រាប់តាមដានប្រធានបទ (មួយក្នុងមួយបន្ទាត់)។ សារត្រូវបានកត់ត្រាដោយមិនបញ្ចូលប្រតិកម្មឆ្លើយតប។',
        respondToDm: 'ឆ្លើយតបទៅ DMs',
        respondToMentions: 'ឆ្លើយតបទៅនឹងការលើកឡើង',
        monitorAllChannels: 'តាមដានឆានែលទាំងអស់',
        respondToChannels: 'ឆ្លើយតបរាល់សារក្នុងឆានែលដែលតាមដាន',
        dmWhitelistEnabled: 'កំណត់ DM ទៅអ្នកប្រើប្រាស់ដែលបានអនុញ្ញាត',
        allowedDmUsers: 'អ្នកប្រើប្រាស់ DM ដែលបានអនុញ្ញាត',
        allowedDmUsersHint: 'ឈ្មោះអ្នកប្រើ Discord (ម្នាក់ក្នុងមួយបន្ទាត់)។ មានតែអ្នកប្រើទាំងនេះទេដែលអាចផ្ញើ DM ទៅ bot ។'
      },
      slack: {
        botToken: 'Bot Token (xoxb-)',
        tokenHint: 'ទុក​ទទេ​ដើម្បី​រក្សា​សញ្ញា​សម្ងាត់​ដែល​មាន​ស្រាប់',
        appToken: 'និមិត្តសញ្ញាកម្មវិធី (xapp-)',
        appTokenHint: 'សម្រាប់របៀបរន្ធ (ដំណាក់កាលទី 2) ។ ជាជម្រើសសម្រាប់ដំណាក់កាលទី 1 ។',
        monitoredChannels: 'ប៉ុស្តិ៍ដែលបានត្រួតពិនិត្យ (បដិសេធ)',
        monitoredChannelsHint: 'Bot ត្រួតពិនិត្យដោយស្វ័យប្រវត្តិគ្រប់ប៉ុស្តិ៍ទាំងអស់ដែលវាជាសមាជិក។ មានតែបន្ថែមលេខសម្គាល់នៅទីនេះដើម្បីដាក់កម្រិតវិសាលភាព។',
        respondToMentions: "ឆ្លើយតបទៅនឹង {'@'} ការលើកឡើង",
        respondToAll: 'ឆ្លើយតបទៅនឹងសារទាំងអស់ (មិនអើពើនឹងការលើកឡើងតម្រង)',
        threadedReplies: 'ការ​ឆ្លើយ​តប​ខ្សែ​ស្រឡាយ​នៅ​ក្នុង​ឆានែល (សារ​នីមួយៗ​ចាប់​ផ្ដើម​ខ្សែ​ស្រឡាយ)'
      },
      nextcloud: {
        serverUrl: 'URL របស់ម៉ាស៊ីនមេ',
        username: 'ឈ្មោះអ្នកប្រើ',
        appPassword: 'ពាក្យសម្ងាត់កម្មវិធី',
        watchTokens: 'ថូខឹនតាមដាន (ស្រេចចិត្ត)',
        watchTokensHint: 'ថូខឹនសន្ទនាដែលត្រូវតាមដាន។ ទុកទទេសម្រាប់ទាំងអស់។',
        respondInDm: 'ឆ្លើយតបសារផ្ទាល់',
        respondInGroupOnMention: 'ឆ្លើយតបការរំលឹកក្នុងក្រុម',
        mentionTrigger: 'ខ្សែអក្សរបញ្ឆោតការរំលឹក'
      }
    }
  } as const;
