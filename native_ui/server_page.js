/* Completes the server page of Game Base's Discord tab, injected into
 * NPXS40003 (rnps-control-center). Sony's client leaves voice channels out,
 * all of them in big servers, so add the missing ones from the payload. The
 * first entry opens the server's text channels, see chat.js. */
(function () {
  if (globalThis.__dngServerPage) return;
  globalThis.__dngServerPage = 1;

  const API = 'http://127.0.0.1:8099/api/chat/voice_channels?guild=';
  const TEXT_ENTRY = 'dng-text-channels';
  const {findExport, hookWhenLoaded, onRequire} = globalThis.__dngLoader;

  function entry(channelId, name) {
    return {channelId, name, voiceChatMemberList: []};
  }

  /* Follows the order of ours. Sony's entries win because they know who is in
   * the call, and those we don't know stay at the end. */
  function merge(sony, ours) {
    const known = {};
    sony.forEach((c) => (c.channelInfoList || []).forEach((i) => {
      known[i.channelId] = i;
    }));
    const listed = {};
    const merged = ours.categories.map((c) => ({
      categoryId: c.id,
      name: c.name,
      channelInfoList: c.channels.map((v) => {
        listed[v.id] = true;
        return known[v.id] || entry(v.id, v.name);
      }),
    }));
    const rest = sony.map((c) => Object.assign({}, c, {
      channelInfoList: (c.channelInfoList || []).filter((i) => !listed[i.channelId]),
    })).filter((c) => c.channelInfoList.length);
    const text = ours.has_text
      ? [{categoryId: TEXT_ENTRY, name: 'Chat', channelInfoList: [entry(TEXT_ENTRY, 'Text channels')]}]
      : [];
    return text.concat(merged, rest);
  }

  function hookAccessor(req) {
    const owner = findExport(req, (e) => e.DiscordAccessor && e.DiscordAccessor.getGuildChannelList);
    if (!owner) return false;
    const accessor = owner.DiscordAccessor;
    const original = accessor.getGuildChannelList;
    accessor.getGuildChannelList = (request, options) => original.call(accessor, request, options).then((result) => (
      fetch(API + options.guildId, {headers: {'X-DNG-Action': 'chat'}})
        .then((r) => r.json())
        .then((ours) => (ours.ok
          ? Object.assign({}, result, {channelList: merge((result && result.channelList) || [], ours)})
          : result))
        .catch(() => result)
    ));
    return true;
  }

  /* Sony's rows only have a speaker and a lock icon. */
  function withChatIcon(R, element) {
    if (!R.isValidElement(element)) return element;
    const {iconId, children} = element.props;
    if (iconId === 'sound_speaking') return R.cloneElement(element, {iconId: 'messages'});
    if (!children) return element;
    const swap = (child) => withChatIcon(R, child);
    return R.cloneElement(element, {children: Array.isArray(children) ? children.map(swap) : swap(children)});
  }

  /* The row component has no name to find it by, so wait until our entry is
   * drawn and replace whatever draws it. */
  function hookRow(req) {
    const R = findExport(req, (e) => typeof e.useState === 'function' && typeof e.cloneElement === 'function');
    const J = findExport(req, (e) => typeof e.jsx === 'function' && typeof e.jsxs === 'function');
    if (!R || !J) return false;
    const isOurs = (props) => !!(props && props.channelInfo && props.channelInfo.channelId === TEXT_ENTRY);
    const jsx = J.jsx;
    J.jsx = (type, props, key) => {
      if (!isOurs(props) || typeof type !== 'function') return jsx(type, props, key);
      J.jsx = jsx;
      const owner = findExport(req, (e) => e.default === type);
      if (!owner) return jsx(type, props, key);
      owner.default = (p) => (isOurs(p) ? withChatIcon(R, type(p)) : type(p));
      return jsx(owner.default, props, key);
    };
    return true;
  }

  onRequire((req) => {
    hookWhenLoaded(() => hookAccessor(req));
    hookWhenLoaded(() => hookRow(req));
  });
})();
