export const channels = {
    title: 'चैनल',
    empty: 'कोई चैनल कॉन्फ़िगर नहीं किया गया. आरंभ करने के लिए एक जोड़ें.',
    createSuccess: 'चैनल "{name}" सफलतापूर्वक बनाया गया।',
    updateSuccess: 'चैनल "{name}" सफलतापूर्वक अपडेट किया गया।',
    deleteSuccess: 'चैनल "{name}" हटा दिया गया.',
    columns: {
      name: 'नाम',
      type: 'प्रकार',
      identity: 'पहचान',
      endpoint: 'समापन बिंदु',
      enabled: 'सक्षम',
      connected: 'जुड़ा हुआ',
      lastEvent: 'अंतिम घटना',
      actions: 'क्रियाएँ'
    },
    state: {
      connected: 'जुड़ा हुआ',
      disconnected: 'विच्छेदित'
    },
    actions: {
      refresh: 'ताज़ा करें',
      add: 'चैनल जोड़ें',
      cancel: 'रद्द करें',
      create: 'बनाएँ',
      save: 'सहेजें',
      confirmDelete: 'चैनल "{name}" हटाएं? इसे असंपादित नहीं किया जा सकता है।'
    },
    form: {
      createTitle: 'चैनल जोड़ें',
      editTitle: '"{name}" संपादित करें',
      name: 'चैनल का नाम',
      type: 'चैनल प्रकार',
      agent: 'एजेंट',
      minResponseInterval: 'न्यूनतम प्रतिक्रिया अंतराल (सेकंड)',
      allowInterjection: 'क्षेपण की अनुमति दें',
      irc: {
        host: 'आईआरसी सर्वर',
        port: 'बंदरगाह',
        serverPassword: 'सर्वर पासवर्ड',
        nick: 'उपनाम',
        username: 'उपयोगकर्ता नाम',
        realname: 'वास्तविक नाम',
        channels: 'चैनल',
        channelsHint: 'प्रति पंक्ति एक. प्रारूप: #चैनल [कुंजी]',
        agent: 'एजेंट',
        respondToChannel: 'चैनल संदेशों का जवाब दें',
        respondToDm: 'सीधे संदेशों का जवाब दें',
        respondToNotices: 'नोटिस का जवाब दें',
        allowedDmUsers: 'डीएम उपयोगकर्ताओं को अनुमति है',
        reconnect: 'स्वतः पुनः कनेक्ट करें'
      },
      telegram: {
        botToken: 'बॉट टोकन',
        tokenHint: 'मौजूदा टोकन रखने के लिए खाली छोड़ दें'
      },
      vk: {
        accessToken: 'सामुदायिक पहुंच टोकन',
        groupId: 'ग्रुप आईडी'
      },
      bluesky: {
        handle: 'संभाल',
        appPassword: 'ऐप पासवर्ड',
        pds: 'पीडीएस यूआरएल',
        enablePosts: 'पोस्ट सक्षम करें',
        enableDm: 'डीएम सक्षम करें',
        autoReply: 'Auto-Reply',
        replyToAll: 'Reply to All Users',
        replyToUsers: 'Reply to Users (allowlist)'
      },
      mastodon: {
        accessToken: 'एक्सेस टोकन',
        accessTokenHint: 'वर्तमान टोकन बनाए रखने के लिए खाली छोड़ें',
        instanceUrl: 'इंस्टेंस URL',
        pollInterval: 'पोल अंतराल (सेकंड)'
      },
      mattermost: {
        accessToken: 'एक्सेस टोकन',
        accessTokenHint: 'वर्तमान टोकन बनाए रखने के लिए खाली छोड़ें',
        serverUrl: 'सर्वर URL',
        pollInterval: 'पोल अंतराल (सेकंड)',
        respondToDm: 'सीधे संदेशों का जवाब दें',
        respondToMentions: 'उल्लेखों पर प्रतिक्रिया दें',
        respondToChannels: 'ट्रैक किए गए चैनलों में किसी भी संदेश का उत्तर दें',
        respondToChannelsHint: 'चैनल के नाम या आईडी, प्रति पंक्ति एक। आईडी को प्राथमिकता दें: ठीक एक चैनल से न मिलने वाली प्रविष्टि इस खाते के उत्तर धीमे कर देती है, सीधे संदेशों सहित। केवल सीधे संदेशों और उल्लेखों का उत्तर देने के लिए खाली छोड़ें।'
      },
      email: {
        apiKey: 'एजेंटमेल एपीआई कुंजी',
        apiKeyHint: 'वर्तमान कुंजी रखने के लिए खाली छोड़ें',
        inboxId: 'इनबॉक्स आईडी',
        pollingWait: 'मतदान अंतराल (सेकंड)'
      },
      twitter: {
        tier: 'एपीआई टियर',
        clientId: 'OAuth क्लाइंट आईडी',
        clientSecret: 'OAuth क्लाइंट रहस्य',
        accessToken: 'प्रवेश टोकन',
        tokenHint: 'मौजूदा टोकन रखने के लिए खाली छोड़ दें',
        refreshToken: 'टोकन ताज़ा करें',
        authorize: 'ट्विटर से अधिकृत करें',
        oauthStarted: 'प्राधिकरण विंडो खोली गई. अपने ब्राउज़र में प्रवाह पूरा करें.'
      },
      discord: {
        botToken: 'बॉट टोकन',
        tokenHint: 'मौजूदा टोकन रखने के लिए खाली छोड़ दें',
        applicationId: 'एप्लिकेशन आईडी (स्लैश कमांड के लिए)',
        monitoredChannels: 'ट्रैक किए गए चैनल',
        monitoredChannelsHint: 'संदर्भ के लिए ट्रैक करने हेतु चैनल ID (प्रति पंक्ति एक)। संदेश लॉग होते हैं बिना प्रतिक्रिया ट्रिगर किए।',
        respondToDm: 'डीएम को जवाब दें',
        respondToMentions: 'उल्लेखों पर प्रतिक्रिया दें',
        monitorAllChannels: 'सभी चैनल ट्रैक करें',
        respondToChannels: 'ट्रैक किए गए चैनलों में किसी भी संदेश का उत्तर दें',
        dmWhitelistEnabled: 'DM को अनुमत उपयोगकर्ताओं तक सीमित करें',
        allowedDmUsers: 'अनुमत DM उपयोगकर्ता',
        allowedDmUsersHint: 'Discord उपयोगकर्ता नाम (प्रति पंक्ति एक)। केवल इन उपयोगकर्ताओं के लिए बॉट को DM भेजने की अनुमति है।'
      },
      slack: {
        botToken: 'बॉट टोकन (xoxb-)',
        tokenHint: 'मौजूदा टोकन रखने के लिए खाली छोड़ दें',
        appToken: 'ऐप टोकन (xapp-)',
        appTokenHint: 'सॉकेट मोड (चरण 2) के लिए। चरण 1 के लिए वैकल्पिक.',
        monitoredChannels: 'मॉनिटर किए गए चैनल (ओवरराइड)',
        monitoredChannelsHint: 'बॉट उन सभी चैनलों की स्वतः निगरानी करता है जिनका वह सदस्य है। दायरा सीमित करने के लिए यहां केवल आईडी जोड़ें।',
        respondToMentions: "{'@'}उल्लेखों का जवाब दें",
        respondToAll: 'सभी संदेशों का उत्तर दें (उल्लेख फ़िल्टर को अनदेखा करें)',
        threadedReplies: 'चैनलों में थ्रेड उत्तर देता है (प्रत्येक संदेश एक थ्रेड प्रारंभ करता है)'
      },
      nextcloud: {
        serverUrl: 'सर्वर URL',
        username: 'उपयोगकर्ता नाम',
        appPassword: 'ऐप पासवर्ड',
        watchTokens: 'निगरानी टोकन (वैकल्पिक)',
        watchTokensHint: 'निगरानी के लिए बातचीत टोकन। सभी के लिए खाली छोड़ें।',
        respondInDm: 'सीधे संदेशों का उत्तर दें',
        respondInGroupOnMention: 'समूहों में मेंशन का उत्तर दें',
        mentionTrigger: 'मेंशन ट्रिगर स्ट्रिंग'
      }
    }
  } as const;
