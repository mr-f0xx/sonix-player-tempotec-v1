import test from 'node:test';
import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import vm from 'node:vm';

const source = await readFile(new URL('../../../assets/download-count.js', import.meta.url), 'utf8');
const cacheSource = await readFile(new URL('../../../assets/release-cache.js', import.meta.url), 'utf8');

// One memory-backed localStorage, as release-cache.js sees it in a browser.
function memoryStorage(initial = {}) {
  const map = new Map(Object.entries(initial));
  return {
    getItem: key => (map.has(key) ? map.get(key) : null),
    setItem: (key, value) => { map.set(key, String(value)); },
    removeItem: key => { map.delete(key); },
  };
}

// The cache key is the request URL under a versioned prefix — keep in step
// with PREFIX in assets/release-cache.js.
const RELEASES_URL = 'https://api.github.com/repos/mr-f0xx/sonix-player-tempotec-v1/releases?per_page=100&page=1';
const cacheKey = 'sonix-release-cache:v1:' + RELEASES_URL;

async function run(fetch, window = {}) {
  const elements = Object.fromEntries(['download-count', 'download-count-value', 'download-count-snapshot', 'download-count-date'].map(id => ['#' + id, { hidden: true, textContent: '' }]));
  const document = { documentElement: { lang: 'en' }, querySelector: s => elements[s], addEventListener() {} };
  vm.runInNewContext(cacheSource + '\n' + source, { window, document, fetch, Intl, Number, Date });
  await new Promise(resolve => setTimeout(resolve, 30));
  return elements;
}

test('displays a dated snapshot when the GitHub API fails', async () => {
  const elements = await run(async url => url.startsWith('./')
    ? { ok: true, json: async () => ({ count: 2420, asOf: '2026-11-28T08:42:06Z' }) }
    : { ok: false });
  assert.equal(elements['#download-count'].hidden, false);
  assert.equal(elements['#download-count-value'].textContent, '2,420');
  assert.equal(elements['#download-count-snapshot'].hidden, false);
  assert.equal(elements['#download-count-date'].textContent, 'Nov 28, 2026');
});

test('a slow snapshot never overwrites the live total', async () => {
  const elements = await run(async url => {
    if (url.startsWith('./')) {
      await new Promise(resolve => setTimeout(resolve, 10));
      return { ok: true, json: async () => ({ count: 5, asOf: '2026-11-28T08:42:06Z' }) };
    }
    return { ok: true, json: async () => [{ assets: [{ name: 'v1.upt', download_count: 7 }] }] };
  });
  assert.equal(elements['#download-count-value'].textContent, '7');
  assert.equal(elements['#download-count-snapshot'].hidden, true);
});

test('a cached total beats the deploy snapshot when the API is over quota', async () => {
  const window = {
    localStorage: memoryStorage({
      [cacheKey]: JSON.stringify({
        etag: 'W/"x"',
        fetchedAt: '2026-11-29T07:00:00Z',
        data: [{ assets: [{ name: 'v1.upt', download_count: 99 }] }],
      }),
    }),
  };
  const elements = await run(async url => url.startsWith('./')
    ? { ok: true, json: async () => ({ count: 0, asOf: '2026-11-29T05:00:00Z' }) }
    : { ok: false, status: 403 }, window);
  // The cached answer wins over the frozen snapshot, and it is dated.
  assert.equal(elements['#download-count-value'].textContent, '99');
  assert.equal(elements['#download-count-snapshot'].hidden, false);
  assert.equal(elements['#download-count-date'].textContent, 'Nov 29, 2026');
});

test('a 304 revalidation is a live answer and sends If-None-Match', async () => {
  let sentHeaders;
  const window = {
    localStorage: memoryStorage({
      [cacheKey]: JSON.stringify({
        etag: 'W/"x"',
        fetchedAt: '2026-11-29T07:00:00Z',
        data: [{ assets: [{ name: 'v1.upt', download_count: 99 }] }],
      }),
    }),
  };
  const elements = await run(async (url, init) => {
    if (url.startsWith('./')) return { ok: false };
    sentHeaders = init.headers;
    return { ok: false, status: 304 };
  }, window);
  assert.equal(sentHeaders['If-None-Match'], 'W/"x"');
  // Unchanged since the ETag means the cached number is current right now,
  // so no "as of" line — and no second snapshot render.
  assert.equal(elements['#download-count-value'].textContent, '99');
  assert.equal(elements['#download-count-snapshot'].hidden, true);
});
