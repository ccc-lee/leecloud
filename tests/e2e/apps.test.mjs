// examples/、apps/、sites/ 的每個應用都在同一個 leecloud 上跑，逐一用它們的 API 確認功能
// （AI 供應商用本機的假伺服器，不連外）
import { test, before, after } from 'node:test';
import assert from 'node:assert/strict';
import http from 'node:http';
import { mkdtempSync, writeFileSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { ROOT, start, freePort, json, sleep } from './helpers.mjs';

let rc, ai, tmp;
const P = {};
const NAMES = ['portal', 'showcase', 'chat', 'myshop', 'friendbook', 'markpedia', 'map', 'music', 'builder', 'boardgame', 'roleplayer', 'edge', 'admin'];
const HTML = '<!doctype html><title>calc</title><h1>AI 做的網頁</h1>';
const asked = [];

const url = (name, path = '/') => `http://127.0.0.1:${P[name]}${path}`;
const post = (body, method = 'POST') => ({ method, headers: { 'content-type': 'application/json' }, body: JSON.stringify(body) });
/// 記得 cookie 的 fetch
function session() {
  let cookie = '';
  return async (u, init = {}) => {
    const r = await fetch(u, { ...init, headers: { 'content-type': 'application/json', ...init.headers, cookie }, redirect: 'manual' });
    for (const c of r.headers.getSetCookie()) cookie = c.split(';')[0];
    return r;
  };
}
/// 經由閘道（用 Host 找應用）
function edge(host, path = '/') {
  return new Promise((res, rej) => {
    http.get({ host: '127.0.0.1', port: P.edge, path, headers: { host: `${host}.localhost:${P.edge}` } }, async (r) => {
      let text = '';
      for await (const c of r) text += c;
      res({ status: r.statusCode, text });
    }).on('error', rej);
  });
}
/// 開一條 WebSocket，回傳收訊息的函式
async function socket(u) {
  const ws = new WebSocket(u);
  const got = [];
  const waiting = [];
  ws.addEventListener('message', (e) => { got.push(e.data); for (const w of waiting.splice(0)) w(); });
  await new Promise((res, rej) => { ws.addEventListener('open', res); ws.addEventListener('error', () => rej(new Error('連不上 ' + u))); });
  return {
    ws,
    async until(pred, ms = 8000) {
      const end = Date.now() + ms;
      for (;;) {
        const i = got.findIndex((m) => pred(m));
        if (i >= 0) return got.splice(i, 1)[0];
        if (Date.now() > end) throw new Error('等不到訊息，收到：' + JSON.stringify(got));
        await Promise.race([new Promise((r) => waiting.push(r)), sleep(200)]);
      }
    },
  };
}

before(async () => {
  for (const n of NAMES) P[n] = await freePort();
  // OpenAI 相容的假供應商：分段回一個網頁（app-builder）或一句話（roleplayer）
  ai = http.createServer(async (req, res) => {
    let body = '';
    for await (const c of req) body += c;
    const q = JSON.parse(body);
    asked.push({ url: req.url, auth: req.headers.authorization, model: q.model });
    const parts = q.model === 'builder' ? ['做好了。\n<APP>\n', HTML, '\n</APP>'] : ['你好，', '年輕人。'];
    res.writeHead(200, { 'content-type': 'text/event-stream' });
    for (const p of parts) {
      res.write(`data: ${JSON.stringify({ choices: [{ delta: { content: p } }] })}\n\n`);
      await sleep(20);
    }
    res.end('data: [DONE]\n\n');
  });
  await new Promise((r) => ai.listen(0, '127.0.0.1', r));
  P.ai = ai.address().port;
  tmp = mkdtempSync(join(tmpdir(), 'leecloud-apps-'));
  writeFileSync(join(tmp, 'builder.env'), `AUTH_SECRET=test-secret\nAPPS_URL=http://{name}.localhost:${P.edge}\n`);
  writeFileSync(join(tmp, 'role.env'), `AI_API_KEY=test\nAI_BASE_URL=http://127.0.0.1:${P.ai}/v1\nAI_MODEL=role\n`);
  const app = (path, port, extra = '') => `[[app]]\npath = "${ROOT}/${path}"\n${port ? `port = ${P[port]}\n` : ''}${extra}\n`;
  const schema = 'd1_init = { DB = "schema.sql" }';
  rc = await start({
    toml: `[edge]\nport = ${P.edge}\n[admin]\nport = ${P.admin}\n[dynamic]\ngrant = ["app-builder"]\n`
      + app('examples/portal', 'portal') + app('examples/showcase', 'showcase') + app('examples/hello')
      + app('sites/ccc') + app('sites/webportal')
      + app('apps/myshop', 'myshop', `env_file = "${ROOT}/apps/myshop/.dev.vars.example"\n${schema}`)
      + app('apps/friendbook', 'friendbook', `env_file = "${ROOT}/apps/friendbook/.dev.vars.example"\n${schema}`)
      + app('examples/chat', 'chat', 'instances = 2')
      + app('apps/markpedia', 'markpedia', schema) + app('apps/map', 'map', schema) + app('apps/music', 'music', schema)
      + app('apps/app-builder', 'builder', `env_file = "${tmp}/builder.env"\n${schema}`)
      + app('apps/boardgame', 'boardgame') + app('apps/roleplayer', 'roleplayer', `env_file = "${tmp}/role.env"`),
    ready: ['showcase', 'chat', 'myshop', 'friendbook', 'markpedia', 'map', 'music', 'builder', 'roleplayer'].map((n) => url(n, '/api/none')),
  });
});
after(async () => { await rc?.stop(); ai?.close(); if (tmp) rmSync(tmp, { recursive: true, force: true }); });

test('每個應用的首頁都打得開（自己的埠或閘道的網域）', async () => {
  for (const n of ['portal', 'showcase', 'chat', 'myshop', 'friendbook', 'markpedia', 'map', 'music', 'builder', 'boardgame', 'roleplayer']) {
    const r = await fetch(url(n));
    const text = await r.text();
    assert.equal(r.status, 200, n);
    assert.match(text, /<title>/, n);
    // 首頁用到的本機檔案（js、css、圖片）也都要在
    for (const [, src] of text.matchAll(/(?:src|href)="(\/?[^":?#]+\.(?:js|css|svg|png|ico))"/g)) {
      const f = await fetch(new URL(src, url(n)));
      assert.equal(f.status, 200, `${n} 的 ${src}`);
      await f.arrayBuffer();
    }
  }
  for (const n of ['hello', 'ccc', 'webportal']) assert.equal((await edge(n)).status, 200, n);
});

test('showcase：每種綁定', async () => {
  const get = async (p) => (await json(url('showcase', p))).body;
  assert.ok((await get('/api/vars')).greeting);
  assert.equal((await get('/api/d1')).hits, 1);
  assert.equal((await get('/api/d1')).hits, 2);
  const kv = await get('/api/kv');
  assert.equal(kv.visits, 1);
  assert.equal(kv.list.keys[0].metadata.by, 'showcase');
  const put = await json(url('showcase', '/api/r2?key=a.txt'), { method: 'PUT', headers: { 'content-type': 'text/plain' }, body: '你好 R2' });
  assert.equal(put.body.size, 9);
  const file = await fetch(url('showcase', '/api/r2?key=a.txt'));
  assert.equal(await file.text(), '你好 R2');
  assert.equal(file.headers.get('content-type'), 'text/plain');
  assert.equal((await get('/api/r2-multipart')).size, 5 * 1024 * 1024 + 4);
  assert.equal((await get('/api/do')).n, 1);
  assert.deepEqual((await get('/api/do')), { n: 2, viaFetch: { n: 2, url: 'https://do/count' } });
  assert.deepEqual((await get('/api/vectors')).matches.map((m) => m.id), ['cat', 'dog']);
  assert.equal((await get('/api/queue')).queued, true);
  for (let i = 0; i < 60 && (await get('/api/queue')).done < 1; i++) await sleep(200);
  assert.ok((await get('/api/queue')).done >= 1, '佇列消費者有跑');
  let limited = 0;
  for (let i = 0; i < 30; i++) if ((await fetch(url('showcase', '/api/limit'))).status === 429) limited++;
  assert.ok(limited > 0, '速率限制有作用');
  assert.equal((await fetch(url('showcase', '/api/hello'))).status, 200);
  assert.match(await (await fetch(url('showcase', '/api/page'))).text(), /第 1 次造訪/);
});

test('chat：聊天室廣播、歷史紀錄與回聲', async () => {
  const room = (name) => socket(`ws://127.0.0.1:${P.chat}/ws?room=r1&name=${name}`);
  const a = await room('a');
  await a.until((m) => JSON.parse(m).type === 'history');
  const b = await room('b');
  await a.until((m) => JSON.parse(m).online === 2);
  b.ws.send('哈囉');
  assert.equal(JSON.parse(await a.until((m) => JSON.parse(m).type === 'message')).text, '哈囉');
  b.ws.close();
  await a.until((m) => JSON.parse(m).type === 'leave');
  a.ws.close();
  const c = await room('c');
  assert.deepEqual(JSON.parse(await c.until((m) => JSON.parse(m).type === 'history')).messages.map((m) => m.text), ['哈囉']);
  c.ws.close();
  const e = await socket(`ws://127.0.0.1:${P.chat}/echo`);
  e.ws.send('x');
  assert.equal(await e.until(() => true), 'echo: x');
  e.ws.close();
});

test('myshop：註冊、開店、下單、日報表', async () => {
  const s = session();
  assert.equal((await fetch(url('myshop', '/api/products'))).status, 401);
  assert.equal((await s(url('myshop', '/api/signup'), { method: 'POST', body: JSON.stringify({ email: 'a@b.tw', password: 'secret1', name: '小明' }) })).status, 200);
  const js = await (await s(url('myshop', '/api/me'))).json();
  assert.ok(js.user);
  assert.equal((await s(url('myshop', '/api/shop'), { method: 'POST', body: JSON.stringify({ name: '小店', template: 'cafe' }) })).status, 200);
  const { products } = await (await s(url('myshop', '/api/products'))).json();
  const order = await (await s(url('myshop', '/api/orders'), { method: 'POST', body: JSON.stringify({ day: '2026-01-02', items: [{ id: products[0].id, qty: 2 }] }) })).json();
  assert.equal(order.total, products[0].price * 2);
  const rep = await (await s(url('myshop', '/api/report?day=2026-01-02'))).json();
  assert.equal(rep.count, 1);
  assert.equal(rep.byProduct[0].name, products[0].name);
  assert.equal((await fetch(url('myshop', '/api/login'), post({ email: 'a@b.tw', password: 'wrong!' }))).status, 400);
});

test('friendbook：上傳圖片（KV）、貼文、按讚、留言、追蹤', async () => {
  const [a, b] = [session(), session()];
  const su = (s, n) => s(url('friendbook', '/api/signup'), { method: 'POST', body: JSON.stringify({ email: `${n}@b.tw`, password: 'secret1', name: n }) });
  assert.equal((await su(a, 'amy')).status, 200);
  assert.equal((await su(b, 'bob')).status, 200);
  const png = Buffer.from('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==', 'base64');
  const cut = 'xxBOUNDARYxx';
  const form = Buffer.concat([Buffer.from(`--${cut}\r\ncontent-disposition: form-data; name="image"; filename="a.png"\r\ncontent-type: image/png\r\n\r\n`), png, Buffer.from(`\r\n--${cut}--\r\n`)]);
  const up = await (await a(url('friendbook', '/api/upload'), { method: 'POST', headers: { 'content-type': `multipart/form-data; boundary=${cut}` }, body: form })).json();
  assert.match(up.url, /^\/img\/p\d+-.*\.png$/);
  const img = await fetch(url('friendbook', up.url));
  assert.equal(img.headers.get('content-type'), 'image/png');
  assert.deepEqual(Buffer.from(await img.arrayBuffer()), png);
  const p = await (await a(url('friendbook', '/api/posts'), { method: 'POST', body: JSON.stringify({ text: '第一篇 #測試', image: up.url }) })).json();
  assert.deepEqual(p.tags, ['測試']);
  assert.equal((await b(url('friendbook', `/api/posts/${p.id}/like`), { method: 'POST', body: '{}' })).status, 200);
  assert.equal((await b(url('friendbook', `/api/posts/${p.id}/comments`), { method: 'POST', body: JSON.stringify({ text: '讚' }) })).status, 200);
  const one = await (await b(url('friendbook', `/api/posts/${p.id}`))).json();
  assert.equal(one.comments[0].text, '讚');
  assert.equal(one.comments[0].mine, true);
  const me = await (await a(url('friendbook', '/api/me'))).json();
  assert.equal((await b(url('friendbook', `/api/follow/${me.user.id}`), { method: 'POST', body: '{}' })).status, 200);
  assert.equal((await (await b(url('friendbook', '/api/feed'))).json()).posts.length, 1);
  assert.equal((await fetch(url('friendbook', '/api/hot'))).status, 200);
});

test('markpedia：灌入條目、搜尋、新增、修改、刪除', async () => {
  let n = 0;
  for (let i = 0; i < 10; i++) {
    const { body } = await json(url('markpedia', '/api/entries'));
    if (body.entries.length === n) break;
    n = body.entries.length;
  }
  assert.ok(n > 40, `灌了 ${n} 條`);
  const e = { slug: 'lee-lang', lang: 'zh', title: 'Lee 語言', body: '# Lee\n內容' };
  assert.equal((await json(url('markpedia', '/api/entries'), post(e))).status, 201);
  assert.equal((await json(url('markpedia', '/api/entries'), post(e))).status, 409);
  assert.equal((await json(url('markpedia', '/api/entries?lang=zh&q=' + encodeURIComponent('Lee 語言')))).body.entries[0].slug, 'lee-lang');
  assert.equal((await json(url('markpedia', '/api/entry/lee-lang'), post({ ...e, body: '新內容' }, 'PUT'))).body.body, '新內容');
  assert.equal((await json(url('markpedia', '/api/entry/lee-lang'))).body.entry.body, '新內容');
  assert.equal((await json(url('markpedia', '/api/entry/lee-lang'), { method: 'DELETE' })).body.deleted, 1);
  assert.equal((await json(url('markpedia', '/api/entry/lee-lang'))).status, 404);
  assert.ok((await json(url('markpedia', '/api/random'))).body.slug);
});

test('map 與 music：D1 的新增、統計、upsert', async () => {
  const before = (await json(url('map', '/api/stats'))).body.total;
  const m = await json(url('map', '/api/markers'), post({ lat: 24.4, lng: 118.3, title: '金門' }));
  assert.equal(m.status, 201);
  assert.equal((await json(url('map', '/api/stats'))).body.total, before + 1);
  assert.equal((await json(url('map', '/api/markers'))).body.markers[0].title, '金門');
  assert.equal((await json(url('map', `/api/markers/${m.body.id}`), { method: 'DELETE' })).body.deleted, 1);
  for (const [score, best] of [[60, 60], [90, 90], [70, 90]]) {
    assert.equal((await json(url('music', '/api/progress'), post({ drill: 'c-major', score }))).body.best, best);
  }
  assert.deepEqual((await json(url('music', '/api/summary'))).body, { drills: 1, plays: 3 });
});

test('boardgame：建立房間、加入、下棋、排行榜、聊天', async () => {
  assert.equal((await json(url('boardgame', '/api/health'))).body.status, 'ok');
  const [a, b] = [await socket(`ws://127.0.0.1:${P.boardgame}/ws?name=A`), await socket(`ws://127.0.0.1:${P.boardgame}/ws?name=B`)];
  const send = (s, type, payload) => s.ws.send(JSON.stringify({ type, payload }));
  const wait = async (s, type) => JSON.parse(await s.until((m) => JSON.parse(m).type === type)).payload;
  await wait(a, 'init');
  await wait(b, 'init');
  send(a, 'room:create', { gameType: 'gomoku', mode: 'pvp', hostName: 'A' });
  const { room } = await wait(a, 'room:joined');
  send(b, 'room:join', { roomId: room.id, guestName: 'B' });
  assert.equal((await wait(b, 'room:joined')).role, 'p2');
  assert.equal((await wait(a, 'room:state')).status, 'playing');
  send(a, 'room:move', { roomId: room.id, boardState: [1], nextTurn: 'p2', moveCount: 1, winner: 'p1' });
  assert.equal((await wait(b, 'room:state')).guestName, 'B');
  assert.ok((await wait(b, 'leaderboard:update')).some((x) => JSON.stringify(x).includes('"A"')));
  send(b, 'chat:send', { roomId: room.id, sender: 'B', text: 'gg' });
  assert.equal((await wait(a, 'chat:message')).text, 'gg');
  a.ws.close();
  b.ws.close();
});

test('roleplayer：串流聊天與輸入檢查', async () => {
  assert.equal((await json(url('roleplayer', '/api/health'))).body.serverAi, true);
  const r = await fetch(url('roleplayer', '/api/chat'), post({ character: { name: '蘇格拉底' }, messages: [{ role: 'user', content: '你好' }] }));
  assert.equal(r.headers.get('content-type'), 'text/plain; charset=utf-8');
  assert.equal(await r.text(), '你好，年輕人。');
  assert.equal((await json(url('roleplayer', '/api/chat'), post({ messages: [] }))).status, 400);
  assert.equal((await json(url('roleplayer', '/api/tts'), post({ text: '' }))).status, 400);
  assert.equal(asked.find((x) => x.model === 'role').auth, 'Bearer test');
});

test('app-builder：AI 產生網頁、部署成獨立的應用、刪除', async () => {
  const s = session();
  assert.equal((await s(url('builder', '/api/register'), { method: 'POST', body: JSON.stringify({ email: 'a@b.tw', password: 'secret1' }) })).status, 200);
  const set = await s(url('builder', '/api/settings'), { method: 'PUT', body: JSON.stringify({ provider: 'custom', baseUrl: `http://127.0.0.1:${P.ai}/v1`, model: 'builder', apiKey: 'k-1234' }) });
  assert.equal((await set.json()).settings.keyTail, '1234');
  const { id } = await (await s(url('builder', '/api/projects'), { method: 'POST', body: JSON.stringify({ name: '計算機' }) })).json();
  const events = (await (await s(url('builder', `/api/projects/${id}/chat`), { method: 'POST', body: JSON.stringify({ content: '做一個計算機' }) })).text())
    .split('\n\n').filter(Boolean).map((l) => JSON.parse(l.slice(6)));
  const done = events.at(-1);
  assert.equal(done.t, 'done', JSON.stringify(events));
  assert.equal(done.version, 1);
  assert.equal(done.deployError, null);
  assert.equal((await edge(`gen-${id}`)).text, HTML);
  const zip = await s(url('builder', `/api/projects/${id}/download`));
  assert.equal(zip.status, 200);
  assert.equal((await s(url('builder', `/api/projects/${id}`), { method: 'DELETE' })).status, 200);
  assert.equal((await edge(`gen-${id}`)).status, 404);
});
