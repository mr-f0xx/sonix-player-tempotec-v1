/**
 * Shared GitHub API access for the landing page: localStorage caching plus
 * ETag revalidation, so the release strip and the download-count badge stay
 * accurate even for visitors api.github.com has rate-limited.
 *
 * Why this exists: the unauthenticated API budget is 60 requests per IP per
 * hour, and every page load used to spend some of it blindly. Once the budget
 * ran out (shared office NAT, a few refreshes, an ISP-wide limit) the live
 * refresh failed and all a visitor saw was the deploy-time snapshot — which
 * sits at "0" right after every release, because replacing a release asset
 * resets GitHub's counter and the deploy captures that moment.
 *
 * Two rules make the budget almost a non-issue:
 *
 *  1. Every response is cached in localStorage with its ETag. Revalidation
 *     sends If-None-Match and a 304 reply is FREE (GitHub does not count
 *     conditional hits against the rate limit) — and a 304 also proves the
 *     cached numbers are still exactly current, so it renders as live.
 *  2. When the API is unreachable or over quota, the last cached copy is
 *     served instead, dated ("as of …") so it is honest about its age. Only
 *     a visitor with no cache at all and no API access falls through to the
 *     same-origin deploy snapshot.
 *
 * The cache key is the request URL, so callers must NOT add cache-busting
 * query strings to API URLs — the buster would change the key every load.
 */
(() => {
  const PREFIX = 'sonix-release-cache:v1:';

  function store() {
    // localStorage access itself throws in some privacy modes.
    try { return window.localStorage || null; } catch (_) { return null; }
  }

  function read(url) {
    const cache = store();
    if (!cache) return null;
    try {
      const raw = cache.getItem(PREFIX + url);
      if (!raw) return null;
      const entry = JSON.parse(raw);
      if (!entry || typeof entry.etag !== 'string' || typeof entry.fetchedAt !== 'string' ||
          !Number.isFinite(Date.parse(entry.fetchedAt)) || entry.data === undefined) return null;
      return entry;
    } catch (_) { return null; }
  }

  function write(url, etag, fetchedAt, data) {
    const cache = store();
    if (!cache) return;
    try { cache.setItem(PREFIX + url, JSON.stringify({ etag, fetchedAt, data })); } catch (_) {}
  }

  // Resolves with { data, fetchedAt, live }: `live` is true when the API
  // confirmed the data is current (200 or 304), false when the cached copy
  // is standing in for a failed request. `onData` (optional) is additionally
  // called with the cached copy first, so a page can paint before the network
  // answers and simply repaint when live data lands. Rejects only when there
  // is no data to show at all.
  async function load(url, onData) {
    const cached = read(url);
    if (cached && onData) onData({ data: cached.data, fetchedAt: cached.fetchedAt, live: false });

    const headers = { Accept: 'application/vnd.github+json' };
    if (cached && cached.etag) headers['If-None-Match'] = cached.etag;

    let response;
    try {
      response = await fetch(url, { headers, cache: 'no-store' });
    } catch (_) {
      response = null;
    }

    try {
      if (response && response.status === 304 && cached) {
        // Unchanged since our ETag: the cached numbers are current right now.
        const now = new Date().toISOString();
        write(url, cached.etag, now, cached.data);
        const fresh = { data: cached.data, fetchedAt: now, live: true };
        if (onData) onData(fresh);
        return fresh;
      }
      if (response && response.ok) {
        const data = await response.json();
        let etag = '';
        try { etag = (response.headers && response.headers.get('etag')) || ''; } catch (_) {}
        const now = new Date().toISOString();
        write(url, etag, now, data);
        const fresh = { data, fetchedAt: now, live: true };
        if (onData) onData(fresh);
        return fresh;
      }
    } catch (_) {
      // A 200 with an unreadable body is no better than a failed request.
    }

    if (cached) return { data: cached.data, fetchedAt: cached.fetchedAt, live: false };
    throw new Error('Release data unavailable');
  }

  window.sonixReleaseCache = { load };
})();
