/**
 * What the release strip shows for "LATEST FIRMWARE DOWNLOADS" and when:
 *
 *   live answer   -> the number, no date line (current right now)
 *   cached answer -> the number, dated "as of …" (a stand-in, kept honest)
 *   deploy snapshot -> the number, dated (last resort)
 *
 * The bug this pins down: a visitor whose browser cannot reach api.github.com
 * used to see the deploy-time number forever — after the 1.7.8 release that
 * was "0", frozen at the moment the asset was re-uploaded, while GitHub
 * already counted dozens of downloads.
 */
import assert from 'node:assert/strict';
import test from 'node:test';
import { readFile } from 'node:fs/promises';
import vm from 'node:vm';

const appSource = await readFile(new URL('../../../assets/app.js', import.meta.url), 'utf8');
const cacheSource = await readFile(new URL('../../../assets/release-cache.js', import.meta.url), 'utf8');

const API_URL = 'https://api.github.com/repos/mr-f0xx/sonix-player-tempotec-v1/releases/latest';
const CACHE_KEY = 'sonix-release-cache:v1:' + API_URL;

function memoryStorage(initial = {}) {
  const map = new Map(Object.entries(initial));
  return {
    getItem: key => (map.has(key) ? map.get(key) : null),
    setItem: (key, value) => { map.set(key, String(value)); },
    removeItem: key => { map.delete(key); },
  };
}

function release(downloadCount, countAsOf) {
  return {
    tag_name: '1.7.8',
    published_at: '2026-11-29T04:51:57Z',
    html_url: 'https://github.com/mr-f0xx/sonix-player-tempotec-v1/releases/tag/1.7.8',
    body: "* Add Apple Sound Check normalization for M4A and AIFF/AIFF-C by @mr-f0xx in https://github.com/x/y/pull/1\r\n\r\n**Full Changelog**: https://github.com/a/b/compare/1.7.7...1.7.8",
    assets: [
      { name: 'v1.upt', browser_download_url: 'https://github.com/mr-f0xx/sonix-player-tempotec-v1/releases/download/1.7.8/v1.upt', download_count: downloadCount },
      { name: 'Icon.sets.Themes.zip', browser_download_url: 'https://github.com/mr-f0xx/sonix-player-tempotec-v1/releases/download/1.7.8/Icon.sets.Themes.zip', download_count: 1 },
    ],
    ...(countAsOf ? { count_as_of: countAsOf } : {}),
  };
}

async function run(fetch, window = {}) {
  const element = () => ({ textContent: '', hidden: false, href: '', querySelector: () => ({ textContent: '' }) });
  const elements = {
    '#release-version': element(),
    '#release-date': element(),
    '#release-notes': element(),
    '#download-button': element(),
    '#release-link': element(),
    '#theme-button': element(),
    '#release-changelog': element(),
    '#release-downloads': { ...element(), hidden: true },
    '#release-download-count': element(),
    '#release-count-date': { ...element(), hidden: true },
  };
  const document = {
    documentElement: { lang: 'en' },
    querySelector: selector => elements[selector] || null,
    addEventListener() {},
  };
  window.sonixI18n = window.sonixI18n || { t: key => key };
  window.matchMedia = window.matchMedia || (() => ({ matches: true }));
  vm.runInNewContext(cacheSource + '\n' + appSource, { window, document, fetch, Intl, Number, Date });
  await new Promise(resolve => setTimeout(resolve, 30));
  return elements;
}

test('a live answer replaces the dated snapshot and drops the as-of line', async () => {
  const elements = await run(async url => url.startsWith('./')
    ? { ok: true, json: async () => release(0, '2026-11-29T05:30:00Z') }
    : { ok: true, status: 200, headers: { get: () => '' }, json: async () => release(25) });
  assert.equal(elements['#release-version'].textContent, '1.7.8');
  assert.equal(elements['#release-downloads'].hidden, false);
  assert.equal(elements['#release-download-count'].textContent, '25');
  assert.equal(elements['#release-count-date'].hidden, true);
});

test('the cached count stands in, dated, when the API is over quota', async () => {
  const window = {
    localStorage: memoryStorage({
      [CACHE_KEY]: JSON.stringify({
        etag: 'W/"x"',
        fetchedAt: '2026-11-29T07:00:00Z',
        data: release(21),
      }),
    }),
  };
  const elements = await run(async url => url.startsWith('./')
    ? { ok: true, json: async () => release(0, '2026-11-29T05:30:00Z') }
    : { ok: false, status: 403 }, window);
  // The cache beats the frozen snapshot ("0") and admits its age.
  assert.equal(elements['#release-download-count'].textContent, '21');
  assert.equal(elements['#release-count-date'].hidden, false);
  assert.ok(elements['#release-count-date'].textContent.includes('Nov 29, 2026'));
});

test('the deploy snapshot is the dated last resort', async () => {
  const elements = await run(async url => url.startsWith('./')
    ? { ok: true, json: async () => release(30, '2026-11-28T08:42:06Z') }
    : { ok: false, status: 403 });
  assert.equal(elements['#release-download-count'].textContent, '30');
  assert.equal(elements['#release-count-date'].hidden, false);
  assert.ok(elements['#release-count-date'].textContent.includes('Nov 28, 2026'));
});

test('a 304 revalidation is live: current number, no date line', async () => {
  const window = {
    localStorage: memoryStorage({
      [CACHE_KEY]: JSON.stringify({
        etag: 'W/"x"',
        fetchedAt: '2026-11-29T07:00:00Z',
        data: release(21),
      }),
    }),
  };
  const elements = await run(async url => url.startsWith('./')
    ? { ok: true, json: async () => release(0, '2026-11-29T05:30:00Z') }
    : { ok: false, status: 304 }, window);
  assert.equal(elements['#release-download-count'].textContent, '21');
  assert.equal(elements['#release-count-date'].hidden, true);
});
