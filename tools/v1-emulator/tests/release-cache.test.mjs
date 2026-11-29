/**
 * The shared API cache keeps the download numbers honest for visitors the
 * unauthenticated GitHub API has rate-limited: free 304 revalidation, and a
 * dated cached copy when the API is unreachable entirely.
 */
import test from 'node:test';
import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import vm from 'node:vm';

const source = await readFile(new URL('../../../assets/release-cache.js', import.meta.url), 'utf8');
const URL_UNDER_TEST = 'https://api.github.com/repos/mr-f0xx/sonix-player-tempotec-v1/releases/latest';

function memoryStorage(initial = {}) {
  const map = new Map(Object.entries(initial));
  return {
    getItem: key => (map.has(key) ? map.get(key) : null),
    setItem: (key, value) => { map.set(key, String(value)); },
    removeItem: key => { map.delete(key); },
  };
}

// The cache lives inside a vm context: its objects carry a foreign prototype
// and deepStrictEqual refuses to compare them with test-realm literals.
const plain = value => JSON.parse(JSON.stringify(value));

function setup(fetch, storage) {
  const window = storage ? { localStorage: storage } : {};
  vm.runInNewContext(source, { window, fetch, Date, Number, JSON });
  return window.sonixReleaseCache;
}

test('caches the body with its ETag and serves it dated when the API dies', async () => {
  const storage = memoryStorage();
  let calls = 0;
  const cache = setup(async () => {
    calls++;
    if (calls > 1) throw new Error('rate limited');
    return { ok: true, status: 200, headers: { get: () => 'W/"abc"' }, json: async () => ({ tag_name: '1.7.8' }) };
  }, storage);

  const fresh = await cache.load(URL_UNDER_TEST);
  assert.deepEqual(plain(fresh), { data: { tag_name: '1.7.8' }, fetchedAt: fresh.fetchedAt, live: true });

  const stale = await cache.load(URL_UNDER_TEST);
  assert.equal(stale.live, false);
  assert.deepEqual(plain(stale.data), { tag_name: '1.7.8' });
  assert.ok(Number.isFinite(Date.parse(stale.fetchedAt)));
});

test('sends If-None-Match and treats 304 as a free live answer', async () => {
  const storage = memoryStorage();
  let sent;
  const cache = setup(async (url, init) => {
    sent = init.headers;
    return { ok: false, status: 304 };
  }, storage);
  storage.setItem('sonix-release-cache:v1:' + URL_UNDER_TEST, JSON.stringify({
    etag: 'W/"abc"',
    fetchedAt: '2026-11-29T07:00:00Z',
    data: { download_count: 21 },
  }));

  const result = await cache.load(URL_UNDER_TEST);
  assert.equal(sent['If-None-Match'], 'W/"abc"');
  assert.equal(result.live, true, 'a 304 proves the cached numbers are current');
  assert.deepEqual(plain(result.data), { download_count: 21 });
});

test('rejects only when there is nothing to show at all', async () => {
  const cache = setup(async () => { throw new Error('offline'); }, memoryStorage());
  await assert.rejects(cache.load(URL_UNDER_TEST));
});

test('ignores a corrupt cache entry', async () => {
  const storage = memoryStorage({ ['sonix-release-cache:v1:' + URL_UNDER_TEST]: 'not json' });
  const cache = setup(async () => ({ ok: true, status: 200, headers: { get: () => '' }, json: async () => ({ ok: 1 }) }), storage);
  const result = await cache.load(URL_UNDER_TEST);
  assert.equal(result.live, true);
  assert.deepEqual(result.data, { ok: 1 });
});

test('onData paints the cached copy first, then the live answer', async () => {
  const storage = memoryStorage();
  const cache = setup(async () => ({ ok: true, status: 200, headers: { get: () => 'W/"1"' }, json: async () => ({ n: 1 }) }), storage);
  await cache.load(URL_UNDER_TEST); // seed the cache

  const seen = [];
  await cache.load(URL_UNDER_TEST, shot => seen.push({ n: shot.data.n, live: shot.live }));
  assert.deepEqual(seen, [{ n: 1, live: false }, { n: 1, live: true }]);
});

test('a 304 without a cached body is a failure, not an empty answer', async () => {
  const cache = setup(async () => ({ ok: false, status: 304 }), memoryStorage());
  await assert.rejects(cache.load(URL_UNDER_TEST));
});
