export const channels = {
    title: '채널',
    empty: '구성된 채널이 없습니다. 시작하려면 하나를 추가하세요.',
    createSuccess: '채널 "{name}"이(가) 성공적으로 생성되었습니다.',
    updateSuccess: '채널 \'{name}\'이(가) 성공적으로 업데이트되었습니다.',
    deleteSuccess: '\'{name}\' 채널이 삭제되었습니다.',
    columns: {
      name: '이름',
      type: '유형',
      identity: '아이덴티티',
      endpoint: '엔드포인트',
      enabled: '활성화됨',
      connected: '연결됨',
      lastEvent: '마지막 이벤트',
      actions: '작업'
    },
    state: {
      connected: '연결됨',
      disconnected: '연결이 끊김'
    },
    actions: {
      refresh: '새로고침',
      add: '채널 추가',
      cancel: '취소',
      create: '만들기',
      save: '저장',
      confirmDelete: '\'{name}\' 채널을 삭제하시겠습니까? 이 작업은 취소할 수 없습니다.'
    },
    form: {
      createTitle: '채널 추가',
      editTitle: '"{name}" 편집',
      name: '채널 이름',
      type: '채널 유형',
      agent: '대리인',
      minResponseInterval: '최소 응답 간격 (초)',
      allowInterjection: '삽입 허용',
      irc: {
        host: 'IRC 서버',
        port: '항구',
        serverPassword: '서버 비밀번호',
        nick: '닉네임',
        username: '사용자 이름',
        realname: '실명',
        channels: '채널',
        channelsHint: '한 줄에 하나씩. 형식: #channel [키]',
        agent: '대리인',
        respondToChannel: '채널 메시지에 응답',
        respondToDm: '다이렉트 메시지에 응답하기',
        respondToNotices: '통지에 응답',
        allowedDmUsers: '허용된 DM 사용자',
        reconnect: '자동 재연결'
      },
      telegram: {
        botToken: '봇 토큰',
        tokenHint: '기존 토큰을 유지하려면 비워 두세요.'
      },
      vk: {
        accessToken: '커뮤니티 액세스 토큰',
        groupId: '그룹 ID'
      },
      bluesky: {
        handle: '손잡이',
        appPassword: '앱 비밀번호',
        pds: 'PDS URL',
        enablePosts: '게시물 활성화',
        enableDm: 'DM 활성화',
        autoReply: 'Auto-Reply',
        replyToAll: 'Reply to All Users',
        replyToUsers: 'Reply to Users (allowlist)'
      },
      mastodon: {
        accessToken: '접근 토큰',
        accessTokenHint: '현재 토큰을 보존하려면 비워 두십시오',
        instanceUrl: '인스턴스 URL',
        pollInterval: '폴링 간격 (초)'
      },
      mattermost: {
        accessToken: '접근 토큰',
        accessTokenHint: '현재 토큰을 보존하려면 비워 두십시오',
        serverUrl: '서버 URL',
        pollInterval: '폴링 간격 (초)',
        respondToDm: '다이렉트 메시지에 응답하기',
        respondToMentions: '멘션에 응답',
        respondToChannels: '추적 채널의 모든 메시지에 응답',
        respondToChannelsHint: '채널 이름 또는 ID, 한 줄에 하나씩. ID를 권장합니다: 정확히 한 채널과 일치하지 않는 항목이 있으면 직접 메시지를 포함해 이 계정의 응답이 느려집니다. 직접 메시지와 멘션에만 응답하려면 비워 두십시오.'
      },
      email: {
        apiKey: 'AgentMail API 키',
        apiKeyHint: '현재 키를 유지하려면 비워 두세요.',
        inboxId: '받은 편지함 ID',
        pollingWait: '폴링 간격(초)'
      },
      twitter: {
        tier: 'API 계층',
        clientId: 'OAuth 클라이언트 ID',
        clientSecret: 'OAuth 클라이언트 비밀번호',
        accessToken: '액세스 토큰',
        tokenHint: '기존 토큰을 유지하려면 비워 두세요.',
        refreshToken: '새로고침 토큰',
        authorize: '트위터로 승인하기',
        oauthStarted: '승인창이 열렸습니다. 브라우저에서 흐름을 완료하세요.'
      },
      discord: {
        botToken: '봇 토큰',
        tokenHint: '기존 토큰을 유지하려면 비워 두세요.',
        applicationId: '애플리케이션 ID(슬래시 명령용)',
        monitoredChannels: '추적 채널',
        monitoredChannelsHint: '컨텍스트를 위해 추적할 채널 ID (한 줄에 하나). 응답을 트리거하지 않고 메시지가 기록됩니다.',
        respondToDm: 'DM에 응답하기',
        respondToMentions: '멘션에 응답',
        monitorAllChannels: '모든 채널 추적',
        respondToChannels: '추적 채널의 모든 메시지에 응답',
        dmWhitelistEnabled: '허용된 사용자로 DM 제한',
        allowedDmUsers: '허용된 DM 사용자',
        allowedDmUsersHint: 'Discord 사용자 이름 (한 줄에 하나). 이 사용자만 봇에게 DM을 보낼 수 있습니다.'
      },
      slack: {
        botToken: '봇 토큰(xoxb-)',
        tokenHint: '기존 토큰을 유지하려면 비워 두세요.',
        appToken: '앱 토큰(xapp-)',
        appTokenHint: '소켓 모드(2단계)의 경우. 1단계에서는 선택 사항입니다.',
        monitoredChannels: '모니터링되는 채널(재정의)',
        monitoredChannelsHint: 'Bot은 자신이 속한 모든 채널을 자동으로 모니터링합니다. 범위를 제한하려면 여기에 ID만 추가하세요.',
        respondToMentions: "{'@'}멘션에 응답",
        respondToAll: '모든 메시지에 응답(멘션 필터 무시)',
        threadedReplies: '스레드는 채널에서 응답합니다(각 메시지는 스레드를 시작합니다).'
      },
      nextcloud: {
        serverUrl: '서버 URL',
        username: '사용자 이름',
        appPassword: '앱 비밀번호',
        watchTokens: '감시 토큰 (선택)',
        watchTokensHint: '감시할 대화 토큰. 비우면 모두.',
        respondInDm: '직접 메시지에 응답',
        respondInGroupOnMention: '그룹에서 멘션에 응답',
        mentionTrigger: '멘션 트리거 문자열'
      }
    }
  } as const;
