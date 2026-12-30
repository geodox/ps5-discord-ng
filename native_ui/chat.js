/* Discord text chat inside Game Base, injected into NPXS40036
 * (rnps-action-cards) next to PRELUDE_AC. It wraps the DiscordInfoScreen
 * route, the page of one voice channel or DM, and adds a button to the Voice
 * Chat panel for when a call is on. Everything is found by name so it doesn't
 * depend on a bundle's module numbers. */
(function () {
  if (globalThis.__dngChat) return;
  globalThis.__dngChat = 1;

  const {findExport, hookWhenLoaded, onRequire} = globalThis.__dngLoader;
  const STATUS = 'http://127.0.0.1:8099/api/status';
  const API = 'http://127.0.0.1:8099/api/chat/';
  const HEADERS = {'X-DNG-Action': 'chat'};
  const POLL_MS = 1500;
  const MAX_LENGTH = 2000;
  const PANEL_WIDTH = 600; /* the Voice Chat panel's button row */
  const PANEL_BUTTON = 72;
  const PANEL_MARGIN = 24;
  const TEXT_ENTRY = 'dng-text-channels'; /* added by server_page.js */
  const NEAR_TOP = 3;
  const GIFS_PER_ROW = 4;
  const UPLOAD_POLL_MS = 500;
  const STREAMS_POLL_MS = 3000;
  const WATCH_POLL_MS = 1000;
  const REACTIONS = ['\ud83d\udc4d', '\u2764\ufe0f', '\ud83d\ude02', '\ud83d\ude2e', '\ud83d\ude22', '\ud83d\udd25', '\ud83d\udc40', '\ud83c\udf89'];

  function request(path, options) {
    return fetch(API + path, Object.assign({headers: HEADERS}, options))
      .then((r) => r.json())
      .then((j) => {
        if (!j.ok) throw new Error(j.error);
        return j;
      });
  }

  function post(path, type, body) {
    return request(path, {method: 'POST', body, headers: Object.assign({'Content-Type': type}, HEADERS)});
  }

  function postJson(path, value) {
    return post(path, 'application/json', JSON.stringify(value));
  }

  /* The audio attachment being played, by SoundPlayer below. */
  const sound = {url: '', source: '', state: 'idle', position: 0, duration: 0, problem: '', listeners: []};

  function setSound(change) {
    Object.assign(sound, change);
    sound.listeners.forEach((l) => l());
  }

  function stopSound(problem) {
    setSound({source: '', state: 'idle', problem: problem || ''});
  }

  /* Streams that can be watched, for useStreams below. */
  const live = {streams: [], listeners: new Set(), timer: null};

  function updateStreams() {
    request('streams').then((j) => {
      live.streams = j.streams;
      live.listeners.forEach((l) => l(j.streams));
    }, () => {});
  }

  function playSound(media) {
    setSound({url: media.audio, source: '', state: 'loading', position: 0, duration: 0, problem: ''});
    const current = (action) => (value) => {
      if (sound.url === media.audio && sound.state === 'loading') action(value);
    };
    postJson('audio', {url: media.audio}).then(
      current(() => setSound({source: API + 'audio.webm?t=' + Date.now()})), current((e) => stopSound(errorText(e))));
  }

  function minutes(seconds) {
    const s = Math.floor(seconds);
    return Math.floor(s / 60) + ':' + (s % 60 < 10 ? '0' : '') + s % 60;
  }

  function errorText(e) {
    return (e && e.message) || 'Something went wrong. Try again.';
  }

  function channelRows(guild) {
    const rows = [{kind: 'link', title: 'All servers and messages', view: {name: 'servers'}}];
    let category = '';
    guild.channels.forEach((c) => {
      if (c.category !== category) {
        category = c.category;
        rows.push({kind: 'header', title: category});
      }
      const view = {name: 'chat', id: c.id, title: '# ' + c.name, readOnly: !c.can_send, guildId: guild.id};
      rows.push({kind: 'link', title: view.title, view});
    });
    return rows;
  }

  function serverRows(data) {
    const sections = [
      ['Direct messages', data.dms.map((d) => ({name: 'chat', id: d.id, title: d.name}))],
      ['Servers', data.guilds.map((g) => ({name: 'channels', guildId: g.id, title: g.name}))],
    ];
    return sections.filter((s) => s[1].length).reduce((rows, s) => rows.concat(
      {kind: 'header', title: s[0]}, s[1].map((view) => ({kind: 'link', title: view.title, view}))), []);
  }

  /* Discord IDs grow over time, so a longer or larger one is newer. */
  function isOlder(a, b) {
    return a.length === b.length ? a < b : a.length < b.length;
  }

  /* The payload keeps the newest page current, so it replaces our copy of that
   * page and the older ones stay. */
  function mergeLatest(messages, latest) {
    if (!latest.length) return latest;
    return messages.filter((m) => isOlder(m.id, latest[0].id)).concat(latest);
  }

  /* Swaps the names added from the ping list for Discord's mention tags,
   * longest first so "@Al" can't break "@Alex". */
  function encodePings(body, pings) {
    return Object.keys(pings).sort((a, b) => b.length - a.length)
      .reduce((t, name) => t.split('@' + name).join('<@' + pings[name] + '>'), body);
  }

  function fileSize(bytes) {
    return bytes < 1048576 ? Math.ceil(bytes / 1024) + ' KB' : (bytes / 1048576).toFixed(1) + ' MB';
  }

  function clock(iso) {
    const d = new Date(iso);
    const pad = (n) => (n < 10 ? '0' : '') + n;
    return isNaN(d) ? '' : pad(d.getHours()) + ':' + pad(d.getMinutes());
  }

  /* Returns null when the bundle lacks something the chat needs. */
  function buildChat(req) {
    const R = findExport(req, (e) => typeof e.useState === 'function' && typeof e.useEffect === 'function');
    const J = findExport(req, (e) => typeof e.jsx === 'function' && typeof e.jsxs === 'function');
    const CTA = findExport(req, (e) => e.CTAButton && e.Tooltip);
    const RN = req(0);
    const parts = ['View', 'Text', 'Image', 'Button', 'TextInput', 'ListViewPS', 'FocusLayerPS', 'ActivityIndicator', 'Modal'];
    if (!R || !J || !RN || !parts.every((p) => RN[p])) return null;

    const sizes = RN.FontSizePS || {};
    const S = {
      fill: {flex: 1},
      page: {flex: 1, width: 652, paddingTop: 32},
      title: {marginHorizontal: 32, marginBottom: 16},
      list: {flex: 1, width: 636, alignSelf: 'center'},
      header: {marginLeft: 24, marginTop: 24, marginBottom: 8, opacity: 0.7, fontSize: sizes.SizeXSmall},
      link: {paddingHorizontal: 24, paddingVertical: 20},
      message: {flexDirection: 'row', paddingHorizontal: 24, paddingVertical: 12},
      avatar: {width: 40, height: 40, borderRadius: 20, marginRight: 16, backgroundColor: 'rgba(255,255,255,0.15)'},
      small: {opacity: 0.7, fontSize: sizes.SizeXSmall},
      media: {marginTop: 8, alignSelf: 'flex-start'},
      rounded: {borderRadius: 8},
      overlay: {width: 1920, height: 1080, alignItems: 'center', justifyContent: 'center'},
      dark: {backgroundColor: '#000'},
      fullScreen: {width: 1920, height: 1080},
      hidden: {position: 'absolute', width: 1, height: 1, opacity: 0},
      memberRow: {flexDirection: 'row', width: '100%', height: '100%'},
      memberButton: {width: 104, alignItems: 'center', justifyContent: 'center'},
      viewerNote: {position: 'absolute', bottom: 64, width: 1920, alignItems: 'center'},
      card: {padding: 16, borderRadius: 8, backgroundColor: 'rgba(255,255,255,0.1)'},
      dim: {backgroundColor: 'rgba(0,0,0,0.7)'},
      window: {width: 652, height: 960, borderRadius: 16, backgroundColor: '#1f2126'},
      panel: {width: 720, maxHeight: 800, paddingVertical: 32, borderRadius: 16, backgroundColor: '#1f2126'},
      emojiRow: {flexDirection: 'row', flexWrap: 'wrap', marginHorizontal: 24, marginBottom: 16},
      emoji: {width: 80, height: 80, alignItems: 'center', justifyContent: 'center', borderRadius: 8},
      mine: {backgroundColor: 'rgba(255,255,255,0.2)'},
      customEmoji: {width: 32, height: 32},
      reactions: {flexDirection: 'row', flexWrap: 'wrap', marginTop: 8},
      reaction: {flexDirection: 'row', alignItems: 'center', paddingHorizontal: 12, marginRight: 8, borderRadius: 8},
      center: {flex: 1, alignItems: 'center', justifyContent: 'center', paddingHorizontal: 56},
      button: {width: 416, alignSelf: 'center', marginTop: 24, marginBottom: 32},
      footer: {marginHorizontal: 24, marginVertical: 16},
      tools: {flexDirection: 'row', alignItems: 'center', marginTop: 12},
      input: {width: 604, minHeight: 72},
      tool: {
        minWidth: 72, height: 56, paddingHorizontal: 16, marginRight: 12, borderRadius: 28,
        alignItems: 'center', justifyContent: 'center', backgroundColor: 'rgba(255,255,255,0.1)',
      },
      gifPanel: {width: 1200, height: 900},
      gifList: {width: 1136},
      gifRow: {flexDirection: 'row', paddingVertical: 8},
      gifTile: {width: 264, height: 184, marginRight: 16, alignItems: 'center', justifyContent: 'center'},
      gifSearch: {width: 1136, minHeight: 72, alignSelf: 'center', marginBottom: 16},
    };

    const h = (type, props, key) => (Array.isArray(props.children) ? J.jsxs : J.jsx)(type, props, key);
    const text = (children, style, lines) => h(RN.Text, {children, style, numberOfLines: lines});

    function useLatest(value) {
      const ref = R.useRef(value);
      ref.current = value;
      return ref;
    }

    function useSound() {
      const [, redraw] = R.useState(0);
      R.useEffect(() => {
        const listener = () => redraw((n) => n + 1);
        sound.listeners.push(listener);
        return () => {
          sound.listeners = sound.listeners.filter((l) => l !== listener);
        };
      }, []);
      return sound;
    }

    function List(props) {
      const list = R.useRef(null);
      const source = R.useRef(null);
      if (!source.current) source.current = new RN.ListViewPS.DataSource({rowHasChanged: (a, b) => a !== b});
      const data = R.useMemo(() => {
        source.current = source.current.cloneWithRows(props.rows);
        return source.current;
      }, [props.rows]);
      const focus = R.useRef({index: 0, moved: false});
      const shown = R.useRef(null);
      R.useEffect(() => {
        const rows = props.rows;
        const old = shown.current;
        shown.current = rows;
        if (!props.startAtEnd || !list.current) return;
        const go = (itemIndex, forceSetFocus) => list.current.setFocusIndex({itemIndex, animated: false, forceSetFocus});
        const end = rows.length - 1;
        const added = old ? rows.findIndex((r) => r.id === old[0].id) : 0;
        if (!old) go(end, true);
        else if (focus.current.index >= old.length - 1) go(end, false);
        else if (added > 0) go(focus.current.index + added, false);
      }, [props.rows]);
      const onFocusItemChanged = (event) => {
        const index = event.itemIndex;
        focus.current.index = index;
        if (index > NEAR_TOP) focus.current.moved = true;
        else if (focus.current.moved && props.onNearTop) props.onNearTop();
      };
      return h(RN.ListViewPS, {
        ref: list, name: props.name, style: [S.list, props.style], dataSource: data, renderRow: props.renderRow, onFocusItemChanged,
        rowItemFocusable: false, showSeparator: false, edgeFading: true, bottomMarginUnderBottomItem: 16,
      });
    }

    function Loading() {
      return h(RN.View, {style: S.center, children: h(RN.ActivityIndicator, {layout: 'horizontal'})});
    }

    function Notice(props) {
      return h(RN.View, {style: S.center, children: [
        h(RN.Text, {children: props.message}, 'message'),
        props.onRetry && h(RN.Button, {title: 'Try again', style: S.button, onPress: props.onRetry}, 'retry'),
      ]});
    }

    function Page(props) {
      return h(RN.FocusLayerPS, {
        name: 'dng-chat', style: S.page, focusInBehavior: {type: 'lastFocusedItem'}, onBackKeyDown: props.onBack,
        children: [h(RN.View, {style: S.title, children: text(props.title, null, 1)}, 'title')].concat(props.children),
      });
    }

    /* Covers the whole screen. Without ignoreParentTransform it is placed
     * relative to the card. */
    function Overlay(props) {
      return h(RN.Modal, {
        visible: true, ignoreParentTransform: true, onRequestClose: props.onClose,
        children: h(RN.FocusLayerPS, {
          name: props.name, style: [S.overlay, props.style], onBackKeyDown: props.onClose, children: props.children,
        }),
      });
    }

    function Row(props) {
      return h(RN.View, {
        focusable: true, style: S.link, accessibilityLabel: props.title, onPress: props.onPress,
        children: text(props.title, null, 1),
      });
    }

    /* Sony's Button has padding that pushes short labels off centre. */
    function Tool(props) {
      return h(RN.View, {
        focusable: true, style: S.tool, accessibilityLabel: props.label, onPress: props.onPress, children: text(props.title, null, 1),
      });
    }

    function Channels(props) {
      const [data, setData] = R.useState(null);
      const [error, setError] = R.useState('');
      const load = () => {
        setError('');
        request('channels').then(setData, (e) => setError(errorText(e)));
      };
      R.useEffect(load, []);

      const guild = data && props.view.name === 'channels' && data.guilds.find((g) => g.id === props.view.guildId);
      const rows = R.useMemo(() => (guild ? channelRows(guild) : data ? serverRows(data) : []), [data, guild]);
      const renderRow = (row) => (row.kind === 'header'
        ? text(row.title, S.header, 1)
        : h(Row, {title: row.title, onPress: () => props.open(row.view)}));

      let body = h(List, {name: 'dng-channels', rows, renderRow}, 'list');
      if (error) body = h(Notice, {message: error, onRetry: load}, 'error');
      else if (!data) body = h(Loading, {}, 'loading');
      else if (!rows.length) body = h(Notice, {message: 'No text channels or messages yet.', onRetry: load}, 'empty');
      return h(Page, {title: guild ? guild.name : 'Discord', onBack: props.onBack, children: [body]});
    }

    /* The decode mode is what makes an image animate. Shows the still preview
     * if the GIF can't be loaded. */
    function Gif(props) {
      const [failed, setFailed] = R.useState(false);
      const {gif, thumb} = props.media;
      const source = failed && thumb ? {uri: thumb.url} : {uri: gif, cache: 'reload', animationDecodeMode: 'progressiveDecode'};
      return h(RN.Image, {source, style: props.style, resizeMode: 'contain', onError: () => setFailed(true)});
    }

    function AudioClip(props) {
      const {name, audio} = props.media;
      const {url, state, position, duration, problem} = useSound();
      const mine = url === audio;
      const busy = mine && state !== 'idle';
      const status = {
        idle: 'Press to play',
        loading: 'Loading\u2026',
        playing: minutes(position) + (duration ? ' / ' + minutes(duration) : '') + ', press to stop',
      }[mine ? state : 'idle'];
      return h(RN.View, {
        focusable: true, style: [S.media, S.card], accessibilityLabel: name,
        onPress: () => (busy ? stopSound() : playSound(props.media)),
        children: [
          h(RN.Text, {children: name, numberOfLines: 1}, 'name'),
          h(RN.Text, {children: (mine && problem) || status, style: S.small}, 'status'),
        ],
      });
    }

    /* Plays the payload's converted copy, see stream_audio.h. */
    function SoundPlayer() {
      const {source} = useSound();
      R.useEffect(() => () => stopSound(), []);
      if (!source || !RN.VideoPS) return null;
      return h(RN.VideoPS, {
        style: S.hidden, source: {source, coreResourceType: 'fullHD', autoLoad: true},
        paused: false, rate: 1, volume: 1, muted: false,
        onStartPlaying: () => setSound({state: 'playing'}),
        onProgress: (e) => setSound({state: 'playing', position: e.currentTime || 0, duration: e.duration || sound.duration}),
        onEnd: () => stopSound(),
        onError: (e) => stopSound('Can\'t play this audio. ' + JSON.stringify(e || {}).slice(0, 200)),
      }, source);
    }

    function Media(props) {
      const m = props.media;
      if (m.audio) return h(AudioClip, {media: m});
      const style = m.thumb && [S.rounded, {width: m.thumb.w * 0.8, height: m.thumb.h * 0.8}];
      const preview = m.gif ? h(Gif, {media: m, style}, 'gif') : h(RN.Image, {source: {uri: m.thumb && m.thumb.url}, style}, 'image');
      const canOpen = !!(m.full || m.gif || m.video);
      const labels = {
        video: ['Video, press to play'],
        gif: [m.video && 'GIF, press to play'],
        file: [m.name],
        link: [m.site, m.name, m.about],
      }[m.kind] || [];
      return h(RN.View, {
        focusable: canOpen, style: [S.media, m.kind === 'link' && S.card], accessibilityLabel: m.name,
        onPress: canOpen ? () => props.onOpen(m) : undefined,
        children: labels.filter((l) => l).map((l, i) => (
          h(RN.Text, {children: l, style: l === m.name && m.kind === 'link' ? null : S.small, numberOfLines: 2}, 'label' + i)
        )).concat(m.thumb ? preview : []),
      });
    }

    function VideoPlayer(props) {
      const [paused, setPaused] = R.useState(false);
      const [status, setStatus] = R.useState('Loading\u2026');
      const video = R.useRef(null);
      const ended = R.useRef(false);
      const toggle = () => {
        if (ended.current && video.current) video.current.seek(0);
        setPaused(!paused && !ended.current);
        ended.current = false;
      };
      const fail = (e) => setStatus('Can\'t play this video. ' + JSON.stringify(e || {}).slice(0, 200));
      if (!RN.VideoPS) return h(RN.Text, {children: 'Videos can\'t be played on this firmware.'});
      return h(RN.View, {
        focusable: true, style: S.fullScreen, accessibilityLabel: 'Play or pause', onPress: toggle,
        children: [
          h(RN.VideoPS, {
            ref: video, style: S.fullScreen, source: {source: props.url, coreResourceType: 'fullHD', autoLoad: true},
            resizeMode: 'contain', paused, rate: 1, volume: 1, muted: false, repeat: props.loop,
            onStartPlaying: () => setStatus(''), onError: fail,
            onEnd: () => {
              ended.current = true;
            },
          }, 'video'),
          (paused || status !== '') && h(RN.View, {style: S.viewerNote, children: text(status || 'Paused', null, 3)}, 'note'),
        ],
      });
    }

    function Viewer(props) {
      const m = props.media;
      let body = null;
      if (m.video) body = h(VideoPlayer, {url: m.video, loop: m.kind === 'gif'});
      else body = h(RN.View, {
        focusable: true, accessibilityLabel: 'Close', onPress: props.onClose,
        children: m.gif
          ? h(Gif, {media: m, style: S.fullScreen})
          : h(RN.Image, {source: {uri: m.full.url}, style: {width: m.full.w, height: m.full.h}, resizeMode: 'contain'}),
      });
      return h(Overlay, {name: 'dng-viewer', style: S.dark, onClose: props.onClose, children: body});
    }

    function Emoji(props) {
      const {id, emoji} = props.reaction;
      return id
        ? h(RN.Image, {source: {uri: 'https://cdn.discordapp.com/emojis/' + id + '.png?size=48'}, style: S.customEmoji})
        : text(emoji);
    }

    function Reactions(props) {
      return h(RN.View, {style: S.reactions, children: props.reactions.map((r) => h(RN.View, {
        style: [S.reaction, r.me && S.mine],
        children: [h(Emoji, {reaction: r}, 'emoji'), h(RN.Text, {children: ' ' + r.count, style: S.small}, 'count')],
      }, r.id || r.emoji))});
    }

    /* What you can do with one message. */
    function Menu(props) {
      const {message, readOnly, replying} = props;
      const used = message.reactions;
      const choices = used.concat(REACTIONS.filter((e) => !used.some((r) => r.emoji === e)).map((emoji) => ({emoji, id: ''})));
      const canPing = !readOnly && !message.me;
      return h(Overlay, {name: 'dng-menu', style: S.dim, onClose: props.onClose, children: h(RN.View, {
        style: S.panel,
        children: [
          h(RN.View, {style: S.title, children: text(message.author, S.small, 1)}, 'title'),
          h(RN.View, {style: S.emojiRow, children: choices.map((r) => h(RN.View, {
            focusable: true, style: [S.emoji, r.me && S.mine], accessibilityLabel: r.emoji,
            onPress: () => props.onReact(r), children: h(Emoji, {reaction: r}),
          }, r.id || r.emoji))}, 'emoji'),
          !readOnly && h(Row, {title: replying ? 'Cancel reply' : 'Reply', onPress: props.onReply}, 'reply'),
          canPing && h(Row, {title: 'Ping ' + message.author, onPress: props.onPing}, 'ping'),
        ],
      })});
    }

    function GifPanel(props) {
      const [query, setQuery] = R.useState('');
      const [gifs, setGifs] = R.useState(null);
      const [error, setError] = R.useState('');
      const wanted = R.useRef('');
      const search = (q) => {
        wanted.current = q;
        setGifs(null);
        setError('');
        const current = (action) => (value) => {
          if (wanted.current === q) action(value);
        };
        request('gifs?q=' + encodeURIComponent(q)).then(
          current((j) => setGifs(j.gifs)), current((e) => setError(errorText(e))));
      };
      R.useEffect(() => {
        search('');
        return () => {
          wanted.current = null;
        };
      }, []);
      const rows = R.useMemo(() => {
        const out = [];
        for (let i = 0; gifs && i < gifs.length; i += GIFS_PER_ROW) out.push({gifs: gifs.slice(i, i + GIFS_PER_ROW)});
        return out;
      }, [gifs]);
      const renderRow = (row) => h(RN.View, {style: S.gifRow, children: row.gifs.map((g) => h(RN.View, {
        focusable: true, style: S.gifTile, accessibilityLabel: g.title, onPress: () => props.onPick(g),
        children: h(Gif, {media: g, style: S.gifTile}),
      }, g.gif))});

      let body = h(List, {name: 'dng-gif-list', style: S.gifList, rows, renderRow}, 'list');
      if (error) body = h(Notice, {message: error, onRetry: () => search(wanted.current)}, 'error');
      else if (!gifs) body = h(Loading, {}, 'loading');
      else if (!gifs.length) body = h(Notice, {message: 'No GIFs found. Try another search.'}, 'empty');
      return h(Overlay, {name: 'dng-gifs', style: S.dim, onClose: props.onClose, children: h(RN.View, {
        style: [S.panel, S.gifPanel],
        children: [
          h(RN.TextInput, {
            name: 'dng-gif-search', style: S.gifSearch, value: query, placeholder: 'Search GIFs', returnKeyType: 'search',
            accessibilityLabel: 'Search GIFs', onChangeText: setQuery,
            onSubmitEditing: (e) => search(((e && e.nativeEvent && e.nativeEvent.text) || query).trim()),
          }, 'search'),
          body,
        ],
      })});
    }

    function FilePanel(props) {
      const [data, setData] = R.useState(null);
      const [error, setError] = R.useState('');
      const load = () => {
        setError('');
        request('files').then(setData, (e) => setError(errorText(e)));
      };
      R.useEffect(load, []);
      const rows = R.useMemo(() => {
        const out = [];
        let place = '';
        (data ? data.files : []).forEach((file) => {
          if (file.place !== place) {
            place = file.place;
            out.push({header: place});
          }
          out.push({file});
        });
        return out;
      }, [data]);
      const renderRow = (row) => (row.header
        ? text(row.header, S.header, 1)
        : h(Row, {title: row.file.name + ' \u00b7 ' + fileSize(row.file.size), onPress: () => props.onPick(row.file)}));

      let body = h(List, {name: 'dng-file-list', rows, renderRow}, 'list');
      if (error) body = h(Notice, {message: error, onRetry: load}, 'error');
      else if (!data) body = h(Loading, {}, 'loading');
      else if (!rows.length) {
        const message = 'Nothing to send yet. Take a screenshot, plug in a USB drive, or copy files to ' + data.folder + ' over FTP.';
        body = h(Notice, {message, onRetry: load}, 'empty');
      }
      return h(Overlay, {name: 'dng-files', style: S.dim, onClose: props.onClose, children: h(RN.View, {
        style: [S.panel, {height: 800}],
        children: [h(RN.View, {style: S.title, children: text('Send a file', S.small, 1)}, 'title'), body],
      })});
    }

    function PingList(props) {
      const renderRow = (p) => h(Row, {title: p.author, onPress: () => props.onPick(p)});
      return h(Overlay, {name: 'dng-pings', style: S.dim, onClose: props.onClose, children: h(RN.View, {
        style: [S.panel, {height: 800}],
        children: [
          h(RN.View, {style: S.title, children: text('Ping someone from this chat', S.small, 1)}, 'title'),
          h(List, {name: 'dng-ping-list', rows: props.people, renderRow}, 'list'),
        ],
      })});
    }

    function Message(props) {
      const m = props.message;
      const label = m.author + ' · ' + clock(m.time) + (props.replying ? ' · replying' : '');
      return h(RN.View, {
        style: S.message,
        children: [
          m.avatar
            ? h(RN.Image, {source: {uri: m.avatar}, style: S.avatar}, 'avatar')
            : h(RN.View, {style: S.avatar}, 'avatar'),
          h(RN.View, {style: S.fill, children: [
            h(RN.View, {
              focusable: true, accessibilityLabel: m.author + ', ' + m.text, onPress: props.onPress,
              children: [
                h(RN.Text, {children: label, style: S.small, numberOfLines: 1}, 'author'),
                m.text !== '' && h(RN.Text, {children: m.text}, 'text'),
              ],
            }, 'message'),
          ].concat(
            m.media.map((media, i) => h(Media, {media, onOpen: props.onOpen}, 'media' + i)),
            m.reactions.length ? h(Reactions, {reactions: m.reactions}, 'reactions') : []
          )}, 'body'),
        ],
      });
    }

    function Composer(props) {
      const {draft, setDraft} = props;
      const [status, setStatus] = R.useState('');
      const [panel, setPanel] = R.useState('');
      const [uploading, setUploading] = R.useState(false);
      const mounted = R.useRef(true);
      const busy = R.useRef(false);
      const latest = useLatest(draft);
      const say = (body, onSent) => {
        if (!body || busy.current) return;
        busy.current = true;
        setStatus('Sending\u2026');
        const reply = props.replyTo ? '&message=' + props.replyTo.id : '';
        post('send?channel=' + props.channel + reply, 'text/plain; charset=utf-8', body).then(() => {
          setStatus('');
          onSent();
        }, (e) => setStatus(errorText(e))).then(() => {
          busy.current = false;
        });
      };
      const send = () => say(encodePings(latest.current.value.trim(), latest.current.pings), props.onSent);
      const sendGif = (gif) => {
        setPanel('');
        say(gif.url, props.onSentExtra);
      };
      const watchUpload = (onSent) => request('upload_status').then((u) => {
        if (!mounted.current) return;
        setUploading(u.active);
        if (u.active) {
          setStatus('Sending ' + u.name + ', ' + Math.floor(100 * u.sent / Math.max(1, u.total)) + '%');
          setTimeout(() => watchUpload(onSent), UPLOAD_POLL_MS);
          return;
        }
        setStatus(u.problem);
        if (!u.problem) onSent();
      }).catch((e) => {
        setUploading(false);
        setStatus(errorText(e));
      });
      const sendFile = (file) => {
        setPanel('');
        const reply = props.replyTo ? '&message=' + props.replyTo.id : '';
        const content = encodePings(latest.current.value.trim(), latest.current.pings);
        postJson('upload?channel=' + props.channel + reply, {path: file.path, content})
          .then(() => watchUpload(props.onSent), (e) => setStatus(errorText(e)));
      };
      const cancelUpload = () => request('upload_cancel', {method: 'POST'}).catch((e) => setStatus(errorText(e)));
      R.useEffect(() => () => {
        mounted.current = false;
      }, []);
      const closePanel = () => setPanel('');
      const placeholder = props.replyTo ? 'Reply to ' + props.replyTo.author : 'Message ' + props.title;
      const note = status || props.notice;
      return h(RN.View, {style: S.footer, children: [
        h(RN.TextInput, {
          name: 'dng-chat-input', style: S.input, value: draft.value, placeholder, accessibilityLabel: placeholder,
          maxLength: MAX_LENGTH, returnKeyType: 'send', enableInputUnicodeEmoji: true,
          onChangeText: (value) => {
            latest.current = Object.assign({}, latest.current, {value});
            setDraft(latest.current);
          },
          onSubmitEditing: send,
        }, 'input'),
        h(RN.View, {style: S.tools, children: [
          uploading
            ? h(Tool, {title: 'Cancel', label: 'Cancel upload', onPress: cancelUpload}, 'cancel')
            : h(Tool, {title: 'File', label: 'Send a file', onPress: () => setPanel('files')}, 'file'),
          h(Tool, {title: 'GIF', label: 'Send a GIF', onPress: () => setPanel('gifs')}, 'gif'),
          h(Tool, {title: '@', label: 'Ping someone', onPress: props.onPingList}, 'ping'),
        ]}, 'tools'),
        panel === 'gifs' && h(GifPanel, {onPick: sendGif, onClose: closePanel}, 'gifs'),
        panel === 'files' && h(FilePanel, {onPick: sendFile, onClose: closePanel}, 'files'),
        note !== '' && h(RN.Text, {children: note, style: S.small}, 'status'),
      ]});
    }

    const EMPTY_DRAFT = {value: '', pings: {}};

    function Chat(props) {
      const {id, title, readOnly} = props.view;
      const [messages, setMessages] = R.useState(null);
      const [error, setError] = R.useState('');
      const [notice, setNotice] = R.useState('');
      const [replyTo, setReplyTo] = R.useState(null);
      const [draft, setDraft] = R.useState(EMPTY_DRAFT);
      const [overlay, setOverlay] = R.useState(null);
      const refresh = R.useRef(null);
      const history = R.useRef({busy: false, done: false});
      R.useEffect(() => {
        let alive = true;
        let last = '';
        let busy = false;
        refresh.current = () => {
          if (busy) return;
          busy = true;
          request('messages?channel=' + id).then((j) => {
            const now = JSON.stringify(j.messages);
            if (!alive) return;
            setError('');
            if (now !== last) setMessages((old) => mergeLatest(old || [], j.messages));
            last = now;
          }).catch((e) => {
            if (alive) setError(errorText(e));
          }).then(() => {
            busy = false;
          });
        };
        refresh.current();
        const timer = setInterval(refresh.current, POLL_MS);
        return () => {
          alive = false;
          clearInterval(timer);
        };
      }, [id]);

      const loadOlder = () => {
        const older = history.current;
        if (older.busy || older.done) return;
        older.busy = true;
        setNotice('Loading older messages\u2026');
        request('messages?channel=' + id + '&message=' + messages[0].id).then((j) => {
          older.done = !j.more;
          setNotice('');
          setMessages((now) => j.messages.filter((m) => isOlder(m.id, now[0].id)).concat(now));
        }).catch((e) => setNotice(errorText(e))).then(() => {
          older.busy = false;
        });
      };
      const react = (message, reaction) => {
        const query = ['channel=' + id, 'message=' + message.id, 'emoji=' + encodeURIComponent(reaction.emoji),
          'emoji_id=' + reaction.id, 'on=' + (reaction.me ? 0 : 1)].join('&');
        request('react?' + query, {method: 'POST'}).then(() => setNotice(''), (e) => setNotice(errorText(e)));
      };
      const ping = (person) => setDraft((d) => ({
        value: d.value + (d.value && !d.value.endsWith(' ') ? ' ' : '') + '@' + person.author + ' ',
        pings: Object.assign({}, d.pings, {[person.author]: person.author_id}),
      }));

      const replyId = replyTo && replyTo.id;
      const rows = R.useMemo(() => (messages || []).map((m) => (
        {id: m.id, message: m, replying: m.id === replyId})), [messages, replyId]);
      const people = R.useMemo(() => {
        const seen = {};
        return (messages || []).slice().reverse().filter((m) => {
          const fresh = !m.me && !seen[m.author_id];
          seen[m.author_id] = true;
          return fresh;
        });
      }, [messages]);
      const sent = () => {
        setReplyTo(null);
        refresh.current();
      };
      const close = () => setOverlay(null);
      const closeThen = (action) => (value) => {
        close();
        action(value);
      };
      const renderRow = (row) => h(Message, {
        message: row.message, replying: row.replying,
        onOpen: (media) => setOverlay({media}), onPress: () => setOverlay({menu: row.message}),
      });

      let body = h(List, {name: 'dng-messages', rows, renderRow, startAtEnd: true, onNearTop: loadOlder}, 'list');
      if (!messages) body = error ? h(Notice, {message: error}, 'error') : h(Loading, {}, 'loading');
      else if (!rows.length) body = h(Notice, {message: 'No messages here yet.'}, 'empty');
      const footer = readOnly
        ? h(RN.View, {style: S.footer, children: text(notice || 'You can\'t send messages in this channel.', S.small)}, 'footer')
        : h(Composer, {
          channel: id, title, replyTo, draft, setDraft, notice,
          onPingList: () => (people.length ? setOverlay({pings: true}) : setNotice('Nobody else has written here yet.')),
          onSent: () => {
            setDraft(EMPTY_DRAFT);
            sent();
          },
          onSentExtra: sent,
        }, 'footer');

      let top = null;
      if (overlay && overlay.media) top = h(Viewer, {media: overlay.media, onClose: close}, 'viewer');
      else if (overlay && overlay.pings) top = h(PingList, {people, onPick: closeThen(ping), onClose: close}, 'pings');
      else if (overlay) {
        const message = overlay.menu;
        const replying = message.id === replyId;
        top = h(Menu, {
          message, readOnly, replying, onClose: close, onReact: closeThen((r) => react(message, r)),
          onReply: closeThen(() => setReplyTo(replying ? null : message)), onPing: closeThen(() => ping(message)),
        }, 'menu');
      }
      return h(Page, {title, onBack: props.onBack, children: [body, footer, top, h(SoundPlayer, {}, 'sound')]});
    }

    /* The path of opened views. The last one is on screen. */
    function useViews(first) {
      const [stack, setStack] = R.useState(first ? [first] : []);
      const lastBack = R.useRef(0);
      const open = (next) => setStack((s) => s.concat(next));
      const back = (event) => {
        const now = Date.now();
        /* A modal can report one press of the back button twice. */
        if ((event && event.repeat) || now - lastBack.current < 200) return;
        lastBack.current = now;
        setStack((s) => s.slice(0, -1));
      };
      const view = stack[stack.length - 1];
      const page = view && h(view.name === 'chat' ? Chat : Channels, {view, open, onBack: back},
        view.name + (view.id || view.guildId));
      return {page, open, back};
    }

    function viewFor(guildId, channelId) {
      return guildId ? {name: 'channels', guildId} : {name: 'chat', id: channelId, title: 'Direct message'};
    }

    /* Sony's page with a way into the chat below it. */
    function InfoScreen(props) {
      const {Original} = props;

      const {data} = props.screen;
      const body = (data && data.body) || {};
      const guildId = body.guildInfo ? body.guildInfo.guildId : body.guildId;
      const channelId = body.channelInfo ? body.channelInfo.channelId : body.channelId;
      const direct = channelId === TEXT_ENTRY;
      const {page, open} = useViews(direct && viewFor(guildId));
      R.useEffect(() => {
        if (direct && !page) props.screen.close();
      }, [!page]);
      if (page || direct) return page || null;
      return h(RN.View, {style: S.fill, children: [
        h(RN.View, {style: S.fill, children: h(Original, props.screen)}, 'original'),
        h(RN.Button, {
          title: guildId ? 'Text channels' : 'Messages', style: S.button, testID: 'dng-chat-open',
          onPress: () => open(viewFor(guildId, channelId)),
        }, 'open'),
      ]});
    }

    /* Icon button with a caption for the Voice Chat panel. */
    function IconButton(props) {
      const button = R.useRef(null);
      const [target, setTarget] = R.useState(null);
      R.useEffect(() => setTarget(RN.findNodeHandle(button.current)), []);
      return h(CTA.Tooltip, {
        allowFontScaling: true,
        tooltip: {target, text: props.label, mode: 'dark', tooltipPosition: 'bottom', horizontalCollision: 'fit'},
        children: h(CTA.CTAButton, {
          ref: button, icon: props.icon, accessibilityLabel: props.label, testID: props.testID, onPress: props.onPress,
        }),
      });
    }

    /* Someone's stream, full screen. Watching lasts as long as this is shown. */
    function StreamViewer(props) {
      const [watch, setWatch] = R.useState({state: 'asking', problem: ''});
      const [source, setSource] = R.useState('');
      R.useEffect(() => {
        let alive = true;
        let timer = null;
        const update = (w) => {
          if (!alive) return;
          setWatch(w);
          if (w.state === 'live') setSource((s) => s || API + 'live/index.m3u8?t=' + Date.now());
          if (w.state !== 'error') timer = setTimeout(() => request('watch').then(update, fail), WATCH_POLL_MS);
        };
        const fail = (e) => update({state: 'error', problem: errorText(e)});
        postJson('watch', {key: props.stream.key}).then(update, fail);
        return () => {
          alive = false;
          clearTimeout(timer);
          postJson('unwatch', {}).catch(() => {});
        };
      }, []);
      const status = {
        asking: 'Asking Discord for the stream\u2026',
        connecting: 'Connecting\u2026',
        buffering: 'Waiting for the picture\u2026',
        error: watch.problem,
      }[watch.state];
      const fail = (e) => setWatch({state: 'error', problem: 'Can\'t play this stream. ' + JSON.stringify(e || {}).slice(0, 200)});
      return h(Overlay, {name: 'dng-stream', style: S.dark, onClose: props.onClose, children: h(RN.View, {
        focusable: true, style: S.fullScreen, accessibilityLabel: props.stream.name + '\'s stream',
        children: [
          source !== '' && watch.state !== 'error' && h(RN.VideoPS, {
            style: S.fullScreen, source: {source, coreResourceType: 'fullHD', autoLoad: true},
            resizeMode: 'contain', paused: false, rate: 1, volume: 1, muted: false, onError: fail,
          }, 'video'),
          status && h(RN.View, {style: S.viewerNote, children: text(status, null, 3)}, 'note'),
        ],
      })});
    }

    /* Who is live in the call, asked for while something shows it. */
    function useStreams() {
      const [streams, setStreams] = R.useState(live.streams);
      R.useEffect(() => {
        live.listeners.add(setStreams);
        if (live.listeners.size === 1) {
          updateStreams();
          live.timer = setInterval(updateStreams, STREAMS_POLL_MS);
        }
        return () => {
          live.listeners.delete(setStreams);
          if (!live.listeners.size) clearInterval(live.timer);
        };
      }, []);
      return streams;
    }

    /* Someone's row in the call, with a button to watch them while they are
     * live. */
    function MemberTile({Original, tile, tileRef}) {
      const member = tile.discordMember || {};
      const stream = useStreams().find((s) => s.user_id === member.discordUserId);
      const [watching, setWatching] = R.useState(null);
      return h(RN.View, {style: S.memberRow, children: [
        h(RN.View, {style: S.fill, children: h(Original, Object.assign({}, tile, {ref: tileRef}))}, 'tile'),
        stream && h(RN.View, {style: S.memberButton, children: h(IconButton, {
          icon: 'control_play', label: 'Watch ' + (member.discordUserName || stream.name), testID: 'dng-watch', onPress: () => setWatching(stream),
        })}, 'button'),
        watching && h(StreamViewer, {stream: watching, onClose: () => setWatching(null)}, 'viewer'),
      ]});
    }

    /* Button in the Voice Chat panel. Opens the chat of the current call in a
     * window over it. */
    function PanelButton(props) {
      const {page, open, back} = useViews();
      const press = () => fetch(STATUS).then((r) => r.json()).then((s) => (
        s.in_voice ? viewFor(s.guild_id, s.channel_id) : {name: 'servers'}
      )).catch(() => ({name: 'servers'})).then(open);
      return h(RN.View, {style: props.style, children: [
        h(IconButton, {icon: 'messages', label: 'Text chat', testID: 'dng-text-chat', onPress: press}, 'button'),
        page && h(RN.Modal, {visible: true, ignoreParentTransform: true, onRequestClose: back, children: h(RN.View, {
          style: [S.overlay, S.dim], children: h(RN.View, {style: S.window, children: page}),
        })}, 'window'),
      ]});
    }

    /* Sony's margins leave room for five buttons. With more, give all of them
     * the same smaller margin. */
    const fitted = new Map();

    function fit(Component, marginHorizontal) {
      const known = fitted.get(Component);
      if (known && known.marginHorizontal === marginHorizontal) return known.Fitted;
      const Fitted = (props) => h(Component, Object.assign({}, props, {
        style: Object.assign({}, props.style, {marginHorizontal}),
      }));
      fitted.set(Component, {marginHorizontal, Fitted});
      return Fitted;
    }

    function fitButtons(buttons) {
      const margin = Math.floor((PANEL_WIDTH / buttons.length - PANEL_BUTTON) / 2);
      if (margin >= PANEL_MARGIN) return;
      buttons.forEach((b) => {
        b.Component = fit(b.Component, margin);
      });
    }

    return {
      fitButtons,
      wrap: (Original) => Object.assign((screen) => h(InfoScreen, {Original, screen}), {navigationOptions: Original.navigationOptions}),
      PanelButton: CTA ? PanelButton : () => null,
      MemberTile: CTA && RN.VideoPS ? MemberTile : null,
    };
  }

  let chat;

  function getChat(req) {
    if (chat === undefined) chat = buildChat(req);
    return chat;
  }

  function wrapRoute(req, routes) {
    const route = routes && routes.DiscordInfoScreen;
    if (!route || !route.getScreen || route.dng) return;
    const getScreen = route.getScreen;
    let screen = null;
    route.dng = true;
    route.getScreen = () => {
      if (!screen) {
        const original = getScreen();
        const built = getChat(req);
        screen = built ? built.wrap(original) : original;
      }
      return screen;
    };
  }

  /* The card is loaded the first time it opens, so wrap its loader. If it is
   * already loaded, wrap the routes directly. */
  function hookCards(req) {
    const routes = findExport(req, (e) => e.DiscordInfoScreen && e.DiscordInfoScreen.getScreen);
    const cards = findExport(req, (e) => e.ActionCardDiscordInfo && e.ActionCardDiscordInfo.load);
    wrapRoute(req, routes);
    if (!cards) return false;
    const card = cards.ActionCardDiscordInfo;
    const load = card.load;
    card.load = () => {
      const loaded = load();
      wrapRoute(req, loaded.default);
      return loaded;
    };
    return true;
  }

  /* Sony reads the tile through its module each time it draws one, so replacing
   * it there is enough. */
  function hookMembers(req) {
    const tiles = findExport(req, (e) => e.DiscordMemberTile);
    const R = findExport(req, (e) => typeof e.forwardRef === 'function' && typeof e.createElement === 'function');
    if (!tiles || !R) return false;
    const Original = tiles.DiscordMemberTile;
    const owner = findExport(req, (e) => e.default === Original);
    if (!owner) return true;
    owner.default = R.forwardRef((tile, tileRef) => {
      const built = getChat(req);
      return built && built.MemberTile
        ? R.createElement(built.MemberTile, {Original, tile, tileRef})
        : R.createElement(Original, Object.assign({}, tile, {ref: tileRef}));
    });
    return true;
  }

  onRequire((req) => {
    globalThis.__dngTextChat = (props) => {
      const built = getChat(req);
      return built && built.PanelButton(props);
    };
    globalThis.__dngFitButtons = (buttons) => {
      const built = getChat(req);
      if (built) built.fitButtons(buttons);
    };
    hookWhenLoaded(() => hookCards(req));
    hookWhenLoaded(() => hookMembers(req));
  });
})();
