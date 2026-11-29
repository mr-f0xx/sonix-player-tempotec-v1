(() => {
  const api = 'https://api.github.com/repos/mr-f0xx/sonix-player-tempotec-v1/releases/latest';
  const releases = 'https://github.com/mr-f0xx/sonix-player-tempotec-v1/releases/latest';
  const version = document.querySelector('#release-version');
  const date = document.querySelector('#release-date');
  const notes = document.querySelector('#release-notes');
  const button = document.querySelector('#download-button');
  const releaseLink = document.querySelector('#release-link');
  const themeButton = document.querySelector('#theme-button');
  const changelog = document.querySelector('#release-changelog');
  const releaseDownloads = document.querySelector('#release-downloads');
  const releaseCount = document.querySelector('#release-download-count');
  const releaseCountDate = document.querySelector('#release-count-date');

  // Release notes are untrusted Markdown: extract a readable short preview, never HTML.
  function highlights(body) {
    const lines = (body || '').split(/\r?\n/).map(line => line.trim())
      .filter(line => line && !/^#{1,6}\s/.test(line) && !/^</.test(line));
    return lines.slice(0, 2).map(line => line
      .replace(/^[-*+]\s+/, '').replace(/\[([^\]]+)\]\([^)]*\)/g, '$1')
      .replace(/\s+by @\S+ in https?:\/\/\S+.*$/, '')
      .replace(/[*_`#]/g, '').trim()).filter(Boolean).join(' · ') || window.sonixI18n.t('rel_notes_external');
  }

  // Keep the release notes readable without rendering untrusted GitHub HTML.
  function cleanChangelog(body) {
    return (body || '')
      .replace(/<img\b[^>]*>/gi, '')
      .replace(/!\[[^\]]*\]\([^\n)]*\)/g, '')
      .split(/\r?\n/)
      .filter(line => !/^\s*(?:\*\*|__)?full changelog(?:\*\*|__)?\s*:/i.test(line))
      .map(line => line
        .replace(/\s+by\s+@[-\w]+\s+in\s+(?:https?:\/\/\S+|\[[^\]]+\]\(https?:\/\/[^)]+\))\s*$/i, '')
        .replace(/\[([^\]]+)\]\(https?:\/\/[^)]+\)/g, '$1')
        .replace(/^\s*#{1,6}\s+/, '')
        .replace(/^\s*[-*+]\s+/, '• ')
        .replace(/\*\*([^*]+)\*\*|__([^_]+)__/g, (_, a, b) => a || b)
        .replace(/`([^`]+)`/g, '$1')
        .trimEnd())
      .join('\n')
      .replace(/\n{3,}/g, '\n\n')
      .trim();
  }

  function uptAsset(release) {
    const assets = (release && release.assets) || [];
    return assets.find(item => item.name && item.name.toLowerCase() === 'v1.upt') ||
      assets.find(item => item.name && item.name.toLowerCase().endsWith('.upt'));
  }

  function themeAsset(release) {
    const assets = (release && release.assets) || [];
    return assets.find(item => /icon.*theme|theme.*icon/i.test(item.name || '')) ||
      assets.find(item => (item.name || '').toLowerCase().endsWith('.zip') && !/sonix-web/i.test(item.name));
  }

  let shownRelease = false;
  let lastRelease = null;
  let lastAsOf = null;
  let unavailable = false;

  // asOf is null for live data — confirmed current this very moment, so the
  // count shows no date line. A Date marks any dated stand-in: the deploy
  // snapshot (count_as_of) or the localStorage cache (fetchedAt). Those show
  // "as of …" so the number is never presented as fresher than it is.
  function render(release, asOf = null) {
    if (!release || typeof release !== 'object') return;
    lastRelease = release;
    lastAsOf = asOf;
    unavailable = false;
    const asset = uptAsset(release);
    version.textContent = release.tag_name || 'Latest release';

    const published = new Date(release.published_at);
    date.textContent = release.published_at && !Number.isNaN(published.valueOf())
      ? new Intl.DateTimeFormat(document.documentElement.lang || 'en', { year: 'numeric', month: 'short', day: 'numeric', timeZone: 'UTC' }).format(published)
      : '—';

    notes.textContent = highlights(release.body);
    // Render cleaned notes as text, never as executable markup.
    if (changelog) changelog.textContent = cleanChangelog(release.body) || window.sonixI18n.t('rel_notes_external');
    if (releaseDownloads && releaseCount && releaseCountDate) {
      // A dated source without a usable date is worse than no count at all.
      const dated = asOf !== null;
      const validAsOf = dated && !Number.isNaN(asOf.valueOf());
      const hasCount = asset && Number.isSafeInteger(asset.download_count) && asset.download_count >= 0 && (!dated || validAsOf);
      releaseDownloads.hidden = !hasCount;
      if (hasCount) {
        releaseCount.textContent = new Intl.NumberFormat(document.documentElement.lang || 'en').format(asset.download_count);
        releaseCountDate.hidden = !validAsOf;
        if (validAsOf) releaseCountDate.textContent = window.sonixI18n.t('download_count_as_of') + ' ' + new Intl.DateTimeFormat(document.documentElement.lang || 'en', { year: 'numeric', month: 'short', day: 'numeric', timeZone: 'UTC' }).format(asOf);
      }
    }
    if (release.html_url && release.html_url.startsWith('https://github.com/')) releaseLink.href = release.html_url;
    const themes = themeAsset(release);
    if (themeButton) {
      themeButton.href = themes && themes.browser_download_url && themes.browser_download_url.startsWith('https://github.com/')
        ? themes.browser_download_url
        : './assets/sonix-themes-icons.zip';
    }

    if (asset && asset.browser_download_url && asset.browser_download_url.startsWith('https://github.com/')) {
      button.href = asset.browser_download_url;
      button.querySelector('span').textContent = window.sonixI18n.t('btn_download') + ' ' + asset.name.toUpperCase();
    } else {
      button.href = release.html_url && release.html_url.startsWith('https://github.com/') ? release.html_url : releases;
      button.querySelector('span').textContent = window.sonixI18n.t('view_release').replace(/<[^>]*>/g, '');
      notes.textContent += window.sonixI18n.t('rel_no_asset');
    }
    shownRelease = true;
  }

  function showUnavailable() {
    if (shownRelease) return;
    unavailable = true;
    version.textContent = window.sonixI18n.t('rel_unavailable');
    date.textContent = '—';
    notes.textContent = window.sonixI18n.t('rel_failed');
    if (changelog) changelog.textContent = window.sonixI18n.t('rel_failed');
    button.href = releases;
    button.querySelector('span').textContent = window.sonixI18n.t('view_release').replace(/<[^>]*>/g, '');
  }

  function refreshLanguage() {
    if (lastRelease) render(lastRelease, lastAsOf);
    else if (unavailable) {
      shownRelease = false;
      showUnavailable();
    }
  }

  document.addEventListener('sonix:languagechange', refreshLanguage);
  refreshLanguage();

  // The workflow refreshes this JSON at deploy time and on a timer, so the
  // strip works even when api.github.com is rate-limited or blocked in the
  // visitor's browser.
  const local = fetch('./assets/release.json?t=' + Date.now(), { cache: 'no-store' })
    .then(response => { if (!response.ok) throw new Error('No local release snapshot'); return response.json(); })
    .then(release => render(release, new Date(release.count_as_of)));

  local
    .catch(() => {})
    .finally(() => {
      // No cache-busting query on the API URL: sonixReleaseCache keys its
      // localStorage cache by URL and revalidates with If-None-Match instead,
      // which keeps the visitor inside the unauthenticated rate limit and
      // falls back to the last cached answer when the limit is hit anyway.
      window.sonixReleaseCache.load(api, ({ data, fetchedAt, live }) => {
        // Never replace a working download with a rate-limit/error payload.
        if (shownRelease && !uptAsset(data)) return;
        render(data, live ? null : new Date(fetchedAt));
      })
        .catch(showUnavailable);
    });

  // Simple mobile navigation toggle. The desktop nav stays plain links.
  const navToggle = document.querySelector('#nav-toggle');
  const nav = document.querySelector('#primary-nav');
  if (navToggle && nav) {
    const setOpen = open => {
      nav.classList.toggle('open', open);
      navToggle.setAttribute('aria-expanded', String(open));
      navToggle.querySelector('span').textContent = window.sonixI18n.t(open ? 'nav_close' : 'nav_menu');
    };
    navToggle.addEventListener('click', () => setOpen(!nav.classList.contains('open')));
    nav.addEventListener('click', event => {
      if (event.target.closest('a')) setOpen(false);
    });
  }

  // Crossfade only the two Amber V1 screens. The incoming image is always
  // placed on top and faded in, so the layer swap can never briefly expose a
  // stale or dark frame underneath.
  const frontLayer = document.querySelector('#device-display');
  const backLayer = document.querySelector('#device-display-next');
  if (frontLayer && backLayer && !window.matchMedia('(prefers-reduced-motion: reduce)').matches) {
    const screens = [
      { src: './screenshots/ember/now-playing.png', label: 'Amber · Now playing' },
      { src: './screenshots/ember/main-menu.png', label: 'Amber · Main menu' },
    ];
    const HOLD_MS = 8000;
    const FADE_MS = 1400;

    const warm = new Map();
    screens.forEach(screen => {
      const image = new Image();
      image.src = screen.src;
      warm.set(screen.src, image.decode ? image.decode().catch(() => {}) : Promise.resolve());
    });

    const wait = ms => new Promise(resolve => window.setTimeout(resolve, ms));
    const settle = layer => { void layer.offsetWidth; };

    let front = frontLayer;
    let back = backLayer;
    let index = 0;
    let nextIndex = 1;
    let fading = false;

    front.style.zIndex = '1';
    back.style.zIndex = '2';

    async function prepare(layer, position) {
      const screen = screens[position];
      // Hide instantly before swapping the image, then restore the fade.
      layer.style.transition = 'none';
      layer.style.opacity = '0';
      settle(layer);
      layer.src = screen.src;
      layer.alt = 'Sonix Player ' + screen.label + ' screen shown on the V1 display';
      try {
        if (layer.decode) await layer.decode();
        else await (warm.get(screen.src) || Promise.resolve());
      } catch (_) {}
      settle(layer);
      layer.style.transition = '';
    }

    async function advance() {
      if (fading) return;
      fading = true;

      if (document.hidden) {
        fading = false;
        window.setTimeout(advance, HOLD_MS);
        return;
      }

      // Incoming layer is decoded and already holds the next screen.
      back.style.zIndex = '2';
      front.style.zIndex = '1';
      back.setAttribute('aria-hidden', 'false');
      front.setAttribute('aria-hidden', 'true');
      back.style.opacity = '1';

      [front, back] = [back, front];
      index = nextIndex;
      nextIndex = (index + 1) % screens.length;

      await wait(FADE_MS);

      // Retire the outgoing layer without a visible fade of its own.
      back.style.transition = 'none';
      back.style.opacity = '0';
      settle(back);
      back.style.transition = '';
      back.setAttribute('aria-hidden', 'true');
      await prepare(back, nextIndex);

      fading = false;
      window.setTimeout(advance, HOLD_MS);
    }

    prepare(back, nextIndex).then(() => window.setTimeout(advance, HOLD_MS));
  }
})();
