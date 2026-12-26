// Workers AI（一般、串流、embedding）與 AI Gateway 的 Universal endpoint（fallback），後端是測試裡的假 OpenAI 伺服器
import { test, before, after } from 'node:test';
import assert from 'node:assert/strict';
import http from 'node:http';
import { ROOT, start, freePort } from './helpers.mjs';

let rc;
let fake;
const P = {};
const seen = [];
let flaky = 0;
let count = 0;

before(async () => {
  fake = http.createServer(async (req, res) => {
    let body = '';
    for await (const c of req) body += c;
    seen.push({ url: req.url, auth: req.headers.authorization, body: body ? JSON.parse(body) : null });
    if (req.url.startsWith('/flaky')) { flaky++; res.writeHead(flaky % 2 ? 503 : 200, { 'content-type': 'application/json' }); return res.end(JSON.stringify({ try: flaky })); }
    if (req.url.startsWith('/count')) { count++; res.writeHead(200, { 'content-type': 'application/json', 'x-up': 'yes' }); return res.end(JSON.stringify({ count, q: req.url, sent: Object.keys(req.headers) })); }
    if (req.url.startsWith('/fail')) { res.writeHead(500); return res.end('boom'); }
    if (req.url.endsWith('/embeddings')) {
      res.writeHead(200, { 'content-type': 'application/json' });
      return res.end(JSON.stringify({ data: [{ embedding: [1, 2, 3] }, { embedding: [4, 5, 6] }] }));
    }
    const b = JSON.parse(body);
    if (b.stream) {
      res.writeHead(200, { 'content-type': 'text/event-stream' });
      for (const t of ['你', '好', '！']) {
        res.write(`data: ${JSON.stringify({ choices: [{ delta: { content: t } }] })}\n\n`);
        await new Promise((r) => setTimeout(r, 30));
      }
      return res.end('data: [DONE]\n\n');
    }
    res.writeHead(200, { 'content-type': 'application/json' });
    res.end(JSON.stringify({ choices: [{ message: { content: `hello from fake (${b.model})` } }], usage: { total_tokens: 3 } }));
  });
  await new Promise((r) => fake.listen(0, '127.0.0.1', r));
  P.fake = fake.address().port;
  [P.app, P.gw] = [await freePort(), await freePort()];
  rc = await start({
    toml: `[ai_gateway]\nport = ${P.gw}\nretries = 1\n[ai_gateway.providers]\nbad = "http://127.0.0.1:${P.fake}/fail"\ngood = "http://127.0.0.1:${P.fake}"\n`
      + `[[app]]\npath = "${ROOT}/tests/fixtures/aiapp"\nport = ${P.app}\n`,
    ready: `http://127.0.0.1:${P.app}/`,
    env: { LEECLOUD_AI_BASE_URL: `http://127.0.0.1:${P.fake}/v1`, LEECLOUD_AI_API_KEY: 'sk-test' },
  });
});
after(async () => { await rc?.stop(); fake?.close(); });

const a = (p) => `http://127.0.0.1:${P.app}${p}`;

test('env.AI.run：文字生成與 embedding', async () => {
  const chat = await (await fetch(a('/chat'))).json();
  assert.deepEqual(chat, { response: 'hello from fake (@cf/meta/llama-3.1-8b-instruct)', usage: { total_tokens: 3 } });
  assert.equal(seen.at(-1).auth, 'Bearer sk-test');
  assert.deepEqual(await (await fetch(a('/embed'))).json(), { shape: [2, 3], data: [[1, 2, 3], [4, 5, 6]] });
});

test('env.AI.run 串流：轉成 Workers AI 的 SSE 格式', async () => {
  const r = await fetch(a('/stream'));
  assert.match(r.headers.get('content-type'), /event-stream/);
  const events = (await r.text()).split('\n\n').filter(Boolean);
  assert.deepEqual(events, ['data: {"response":"你"}', 'data: {"response":"好"}', 'data: {"response":"！"}', 'data: [DONE]']);
});

test('AI Gateway Universal endpoint：第一個失敗就換下一個', async () => {
  const steps = [
    { provider: 'bad', endpoint: 'v1/chat/completions', headers: { authorization: 'Bearer a' }, query: { model: 'm1', messages: [] } },
    { provider: 'good', endpoint: 'v1/chat/completions', headers: { authorization: 'Bearer b' }, query: { model: 'm2', messages: [] } },
  ];
  const r = await fetch(`http://127.0.0.1:${P.gw}/my-gw`, { method: 'POST', body: JSON.stringify(steps) });
  assert.equal(r.status, 200);
  assert.equal(r.headers.get('cf-aig-step'), '1');
  assert.equal((await r.json()).choices[0].message.content, 'hello from fake (m2)');
  assert.equal(seen.at(-1).auth, 'Bearer b', '第二步用自己的標頭');
  const logs = await (await fetch(`http://127.0.0.1:${P.gw}/__logs?limit=2`)).json();
  assert.deepEqual(logs.logs.map((l) => [l.provider, l.status]), [['good', 200], ['bad', 500]]);
  const allBad = await fetch(`http://127.0.0.1:${P.gw}/my-gw`, { method: 'POST', body: JSON.stringify([steps[0]]) });
  assert.equal(allBad.status, 500, '全部失敗時回最後一個錯誤');
});

const gw = (p, init) => fetch(`http://127.0.0.1:${P.gw}${p}`, init);

test('AI Gateway：轉給供應商、重試、串流', async () => {
  const r = await gw('/g/good/flaky?a=1', { method: 'POST', body: '{"model":"m9"}' });
  assert.deepEqual([r.status, await r.json()], [200, { try: 2 }], '503 之後重試');
  const s = await gw('/g/good/v1/chat/completions', { method: 'POST', body: JSON.stringify({ model: 'm', stream: true }) });
  assert.equal(s.headers.get('cf-aig-cache-status'), 'MISS');
  const chunks = [];
  for await (const c of s.body) chunks.push(Buffer.from(c).toString());
  assert.ok(chunks.length >= 3, `一段一段到，不是等全部收完（${chunks.length} 段）`);
  assert.match(chunks.join(''), /\[DONE\]/);
  assert.equal((await gw('/g/nobody/v1/x')).status, 404);
  const [last, first] = (await (await gw('/__logs?limit=2')).json()).logs;
  assert.deepEqual([first.path, first.model, first.status], ['flaky', 'm9', 200]);
  assert.equal(last.resp_bytes, chunks.join('').length + chunks.join('').match(/[^\x00-\x7f]/g).length * 2);
  assert.ok(last.duration_ms > 50, '時間算到串流結束');
});

test('AI Gateway：快取依金鑰分開，可以略過，會過期', async () => {
  const ask = async (h = {}, q = '') => {
    const r = await gw(`/g/good/count${q}`, { method: 'POST', body: '{"model":"m"}', headers: { 'cf-aig-cache-ttl': '1', ...h } });
    return [r.headers.get('cf-aig-cache-status'), await r.json()];
  };
  const [s1, a1] = await ask();
  assert.equal(s1, 'MISS');
  assert.ok(!a1.sent.some((h) => h.startsWith('cf-aig-')), 'gateway 的標頭不會送給供應商');
  assert.deepEqual(await ask(), ['HIT', a1]);
  assert.equal((await ask({ authorization: 'Bearer other' }))[0], 'MISS', '別人的金鑰拿不到');
  assert.equal((await ask({}, '?x=1'))[0], 'MISS');
  assert.equal((await ask({ 'cf-aig-skip-cache': 'true' }))[0], 'MISS');
  await new Promise((r) => setTimeout(r, 2100));
  assert.equal((await ask())[0], 'MISS', '過期了');
});

test('leecloud ai-gateway：單獨執行，限流', async () => {
  const [p1, p2] = [await freePort(), await freePort()];
  const alone = await start({ args: ['ai-gateway', '--port', String(p1), '--state', `${rc.dir}/alone`], ready: `http://127.0.0.1:${p1}/__logs` });
  assert.deepEqual(await (await fetch(`http://127.0.0.1:${p1}/__logs`)).json(), { logs: [] });
  await alone.stop();
  const limited = await start({
    toml: `[ai_gateway]\nport = ${p2}\nrate_limit = { limit = 2, period = 3600 }\n[ai_gateway.providers]\nup = "http://127.0.0.1:${P.fake}"\n`,
    ready: `http://127.0.0.1:${p2}/__logs`,
  });
  try {
    const st = [];
    for (const g of ['a', 'a', 'a', 'b']) st.push((await fetch(`http://127.0.0.1:${p2}/${g}/up/count`, { method: 'POST', body: '{}' })).status);
    assert.deepEqual(st, [200, 200, 429, 200], '每個 gateway 分開算');
  } finally {
    await limited.stop();
  }
});
