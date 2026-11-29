(() => {
  const badge = document.querySelector('#download-count');
  const value = document.querySelector('#download-count-value');
  if (!badge || !value) return;

  // Count only currently published firmware assets, not themes, checksums,
  // source archives, or individual people. A replaced asset loses its old count.
  //
  // Every page goes through window.sonixReleaseCache: revalidation is a free
  // 304 against the rate limit, and a failed request falls back to the cached
  // copy instead of losing the badge. A mixed answer (one page live, one from
  // cache) is dated at its oldest observation — never fresher than its facts.
  async function loadCount() {
    const endpoint = 'https://api.github.com/repos/mr-f0xx/sonix-player-tempotec-v1/releases';
    let page = 1;
    let total = 0;
    let firmwareAssets = 0;
    let live = true;
    let fetchedAt;
    while (true) {
      const result = await window.sonixReleaseCache.load(`${endpoint}?per_page=100&page=${page}`);
      const releases = result.data;
      if (!Array.isArray(releases)) throw new Error('Invalid release list');
      if (!result.live) live = false;
      if (!fetchedAt || Date.parse(result.fetchedAt) < Date.parse(fetchedAt)) fetchedAt = result.fetchedAt;
      for (const release of releases) {
        if (release.draft) continue;
        if (!Array.isArray(release.assets)) throw new Error('Invalid release assets');
        for (const asset of release.assets) {
          if (!/\.upt$/i.test(asset.name || '')) continue;
          if (!Number.isSafeInteger(asset.download_count) || asset.download_count < 0) throw new Error('Invalid download count');
          total += asset.download_count;
          firmwareAssets++;
        }
      }
      if (releases.length < 100) break;
      page++;
    }
    if (!firmwareAssets || !Number.isSafeInteger(total)) throw new Error('No firmware assets');
    return { total, live, fetchedAt };
  }

  const snapshotLabel = document.querySelector('#download-count-snapshot');
  const snapshotDate = document.querySelector('#download-count-date');
  let count;
  let asOf;
  // Freshness of what is on screen: 1 = dated deploy snapshot, 2 = dated
  // cache, 3 = confirmed current. A slower, staler source may never paint
  // over a fresher one; a slow deploy snapshot must not overwrite a live
  // (or cached) total that already rendered.
  let shownRank = 0;
  function publish(rank, nextCount, nextAsOf) {
    if (rank < shownRank) return;
    shownRank = rank;
    count = nextCount;
    asOf = nextAsOf;
    render();
  }
  function render() {
    if (count === undefined) return;
    const locale = document.documentElement.lang || 'en';
    value.textContent = new Intl.NumberFormat(locale).format(count);
    snapshotLabel.hidden = !asOf;
    if (asOf) {
      snapshotDate.dateTime = asOf;
      snapshotDate.textContent = new Intl.DateTimeFormat(locale, { year: 'numeric', month: 'short', day: 'numeric', timeZone: 'UTC' }).format(new Date(asOf));
    }
    badge.hidden = false;
  }
  document.addEventListener('sonix:languagechange', render);

  // A dated same-origin snapshot remains the last resort when GitHub is
  // blocked or rate-limited AND nothing was ever cached in this browser.
  // Never overwrite a fresher result with the snapshot.
  fetch('./assets/download-count.json', { cache: 'no-cache' })
    .then(response => { if (!response.ok) throw new Error('Snapshot unavailable'); return response.json(); })
    .then(snapshot => {
      if (!Number.isSafeInteger(snapshot.count) || snapshot.count < 0 ||
          typeof snapshot.asOf !== 'string' || !Number.isFinite(Date.parse(snapshot.asOf))) return;
      publish(1, snapshot.count, snapshot.asOf);
    }).catch(() => {});
  loadCount().then(result => publish(result.live ? 3 : 2, result.total, result.live ? undefined : result.fetchedAt)).catch(() => {});
})();
