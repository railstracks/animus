export const channels = {
    title: 'Kanały',
    empty: 'Nie skonfigurowano żadnych kanałów. Dodaj jeden, aby rozpocząć.',
    createSuccess: 'Kanał „{name}” został pomyślnie utworzony.',
    updateSuccess: 'Kanał „{name}” został pomyślnie zaktualizowany.',
    deleteSuccess: 'Kanał „{name}” został usunięty.',
    columns: {
      name: 'Imię',
      type: 'Wpisz',
      identity: 'Tożsamość',
      endpoint: 'Punkt końcowy',
      enabled: 'Włączone',
      connected: 'Połączono',
      lastEvent: 'Ostatnie wydarzenie',
      actions: 'Działania'
    },
    state: {
      connected: 'Połączono',
      disconnected: 'Rozłączony'
    },
    actions: {
      refresh: 'Odśwież',
      add: 'Dodaj kanał',
      cancel: 'Anuluj',
      create: 'Utwórz',
      save: 'Zapisz',
      confirmDelete: 'Usunąć kanał „{name}”? Tego nie można cofnąć.'
    },
    form: {
      createTitle: 'Dodaj kanał',
      editTitle: 'Edytuj „{name}”',
      name: 'Nazwa kanału',
      type: 'Typ kanału',
      agent: 'Agent',
      minResponseInterval: 'Minimalny odstęp odpowiedzi (sekundy)',
      allowInterjection: 'Zezwalaj na wtrącenia',
      irc: {
        host: 'Serwer IRC',
        port: 'Portu',
        serverPassword: 'Hasło serwera',
        nick: 'Pseudonim',
        username: 'Nazwa użytkownika',
        realname: 'Prawdziwe imię',
        channels: 'Kanały',
        channelsHint: 'Jeden na linię. Format: #kanał [klucz]',
        agent: 'Agent',
        respondToChannel: 'Odpowiadaj na wiadomości na kanale',
        respondToDm: 'Odpowiadaj na wiadomości bezpośrednie',
        respondToNotices: 'Odpowiadaj na powiadomienia',
        allowedDmUsers: 'Dozwoleni użytkownicy DM',
        reconnect: 'Automatyczne ponowne połączenie'
      },
      telegram: {
        botToken: 'Token bota',
        tokenHint: 'Pozostaw puste, aby zachować istniejący token'
      },
      vk: {
        accessToken: 'Token dostępu do społeczności',
        groupId: 'Identyfikator grupy'
      },
      bluesky: {
        handle: 'Uchwyt',
        appPassword: 'Hasło aplikacji',
        pds: 'Adres URL PSS',
        enablePosts: 'Włącz posty',
        enableDm: 'Włącz DM',
        autoReply: 'Auto-Reply',
        replyToAll: 'Reply to All Users',
        replyToUsers: 'Reply to Users (allowlist)'
      },
      mastodon: {
        accessToken: 'Token dostępu',
        accessTokenHint: 'Pozostaw puste, aby zachować bieżący token',
        instanceUrl: 'Adres URL instancji',
        pollInterval: 'Interwał odpytywania (sekundy)'
      },
      mattermost: {
        accessToken: 'Token dostępu',
        accessTokenHint: 'Pozostaw puste, aby zachować bieżący token',
        serverUrl: 'Adres URL serwera',
        pollInterval: 'Interwał odpytywania (sekundy)',
        respondToDm: 'Odpowiadaj na wiadomości bezpośrednie',
        respondToMentions: 'Odpowiadaj na wzmianki',
        respondToChannels: 'Odpowiadaj na każdą wiadomość w śledzonych kanałach',
        respondToChannelsHint: 'Nazwy kanałów lub identyfikatory, jeden na linię. Preferuj identyfikatory: wpis, który nie pasuje dokładnie do jednego kanału, sprawia, że to konto odpowiada wolniej, także na wiadomości bezpośrednie. Zostaw puste, aby odpowiadać tylko na wiadomości bezpośrednie i wzmianki.'
      },
      email: {
        apiKey: 'Klucz API AgentMail',
        apiKeyHint: 'Pozostaw puste, aby zachować bieżący klucz',
        inboxId: 'Identyfikator skrzynki odbiorczej',
        pollingWait: 'Interwał sondowania (sekundy)'
      },
      twitter: {
        tier: 'Poziom interfejsu API',
        clientId: 'Identyfikator klienta OAuth',
        clientSecret: 'Sekret klienta OAuth',
        accessToken: 'Token dostępu',
        tokenHint: 'Pozostaw puste, aby zachować istniejący token',
        refreshToken: 'Odśwież token',
        authorize: 'Autoryzuj za pomocą Twittera',
        oauthStarted: 'Otworzyło się okno autoryzacji. Zakończ proces w przeglądarce.'
      },
      discord: {
        botToken: 'Token bota',
        tokenHint: 'Pozostaw puste, aby zachować istniejący token',
        applicationId: 'Identyfikator aplikacji (dla poleceń z ukośnikiem)',
        monitoredChannels: 'Śledzone kanały',
        monitoredChannelsHint: 'ID kanałów do śledzenia kontekstu (po jednym w linii). Wiadomości są logowane bez wywoływania odpowiedzi.',
        respondToDm: 'Odpowiadaj na DM',
        respondToMentions: 'Odpowiadaj na wzmianki',
        monitorAllChannels: 'Śledź wszystkie kanały',
        respondToChannels: 'Odpowiadaj na każdą wiadomość w śledzonych kanałach',
        dmWhitelistEnabled: 'Ogranicz DM do dozwolonych użytkowników',
        allowedDmUsers: 'Dozwoleni użytkownicy DM',
        allowedDmUsersHint: 'Nazwy użytkowników Discord (po jednej na linię). Tylko ci użytkownicy mogą wysyłać DM do bota.'
      },
      slack: {
        botToken: 'Token bota (xoxb-)',
        tokenHint: 'Pozostaw puste, aby zachować istniejący token',
        appToken: 'Token aplikacji (xapp-)',
        appTokenHint: 'Dla trybu gniazda (faza 2). Opcjonalnie dla fazy 1.',
        monitoredChannels: 'Monitorowane kanały (nadpisanie)',
        monitoredChannelsHint: 'Bot automatycznie monitoruje wszystkie kanały, których jest członkiem. Dodaj tutaj tylko identyfikatory, aby ograniczyć zakres.',
        respondToMentions: "Odpowiadaj na {'@'}wzmianki",
        respondToAll: 'Odpowiadaj na wszystkie wiadomości (ignoruje filtr wzmianek)',
        threadedReplies: 'Odpowiedzi na wątki w kanałach (każda wiadomość rozpoczyna wątek)'
      },
      nextcloud: {
        serverUrl: 'Adres URL serwera',
        username: 'Nazwa użytkownika',
        appPassword: 'Hasło aplikacji',
        watchTokens: 'Obserwowane tokeny (opcjonalnie)',
        watchTokensHint: 'Tokeny rozmów do obserwacji. Puste — wszystkie.',
        respondInDm: 'Odpowiadaj na wiadomości bezpośrednie',
        respondInGroupOnMention: 'Odpowiadaj na wzmianki w grupach',
        mentionTrigger: 'Wyzwalacz wzmianki'
      }
    }
  } as const;
