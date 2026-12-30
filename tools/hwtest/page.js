// The master's web page in a headless Chrome: node tools/hwtest/page.js http://192.168.178.100 10
// Started by run.py. CHROME= overrides the browser's path. Starts sessions. Needs node 22.2 or later.
const {spawn} = require('child_process'), fs = require('fs'), os = require('os'), path = require('path'), zlib = require('zlib');
const HOST = process.argv[2], NODES = Number(process.argv[3]);
const CHROME = process.env.CHROME || 'C:/Program Files/Google/Chrome/Application/chrome.exe';
const CHANNELS = 'kmau=1&kser=1&kdisp=1&kbyt=1&ksync=1&kz=1&lam=0.5';

const sleep = ms => new Promise(r => setTimeout(r, ms));
const status = async () => (await fetch(HOST + '/status')).json();
const post = p => fetch(HOST + p, {method: 'POST'}).then(r => r.text());
let fails = 0;
function check(name, ok, info = '') {
  if (!ok) fails++;
  console.log(ok ? '     ok  ' : '     FAIL', 'page:', name, info);
}
async function until(f, ms = 30000) {
  const end = Date.now() + ms;
  let v;
  while (Date.now() < end) {
    v = await f();
    if (v) return v;
    await sleep(400);
  }
  return v;
}

const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'elotto_page_')), saved = path.join(dir, 'saved');
fs.mkdirSync(saved);
const chrome = spawn(CHROME, ['--headless=new', '--remote-debugging-port=0', '--user-data-dir=' + dir,
  '--no-first-run', '--window-size=1200,1800', 'about:blank'], {stdio: 'ignore'});
const gone = new Promise(r => chrome.on('exit', r));
let closeBrowser = async () => {};
chrome.on('error', e => { console.log('cannot start Chrome:', e.message); process.exit(1); });

async function connect() {
  const portFile = path.join(dir, 'DevToolsActivePort');
  await until(() => fs.existsSync(portFile) && fs.readFileSync(portFile, 'utf8').includes('\n'));
  const port = fs.readFileSync(portFile, 'utf8').split('\n')[0];
  const tabs = await (await fetch(`http://127.0.0.1:${port}/json`)).json();
  const ws = new WebSocket(tabs.find(t => t.type === 'page').webSocketDebuggerUrl);
  await new Promise(r => ws.onopen = r);
  const waiting = {}, errors = [];
  let id = 0;
  ws.onmessage = m => {
    m = JSON.parse(m.data);
    if (m.id) waiting[m.id](m);
    else if (m.method === 'Runtime.exceptionThrown') errors.push(m.params.exceptionDetails.text);
    else if (m.method === 'Log.entryAdded' && m.params.entry.level === 'error')
      errors.push(m.params.entry.text + ' ' + (m.params.entry.url || ''));
  };
  const send = (method, params = {}) =>
    new Promise(r => { waiting[++id] = r; ws.send(JSON.stringify({id, method, params})); });
  closeBrowser = () => send('Browser.close');
  const run = async expression => {
    const r = await send('Runtime.evaluate', {expression, awaitPromise: true, returnByValue: true});
    if (r.result.exceptionDetails) throw Error(expression);
    return r.result.result.value;
  };
  for (const domain of ['Runtime', 'Log', 'Page']) await send(domain + '.enable');
  await send('Browser.setDownloadBehavior', {behavior: 'allow', downloadPath: saved});
  return {errors, run, open: async p => {
    await send('Page.navigate', {url: HOST + p});
    await until(() => run('document.readyState==="complete"'));
  }};
}

// The names in a stored ZIP, null if a checksum, a folder or the directory is wrong.
function zipNames(file) {
  const b = fs.readFileSync(file), names = [], end = b.length - 22, folder = path.basename(file, '.zip') + '/';
  if (end < 0 || b.readUInt32LE(end) !== 0x06054b50) return null;
  let at = b.readUInt32LE(end + 16);
  for (let i = 0; i < b.readUInt16LE(end + 10); i++) {
    if (b.readUInt32LE(at) !== 0x02014b50) return null;
    const size = b.readUInt32LE(at + 24), len = b.readUInt16LE(at + 28), local = b.readUInt32LE(at + 42);
    const name = b.toString('utf8', at + 46, at + 46 + len), data = local + 30 + len;
    if (!name.startsWith(folder) || zlib.crc32(b.subarray(data, data + size)) !== b.readUInt32LE(at + 16)) return null;
    names.push(name.slice(folder.length));
    at += 46 + len;
  }
  return at === end ? names : null;
}

const click = id => `document.getElementById('${id}').click()`;
const running = async () => (await status()).state === 'running';
async function session(params, items) {
  await post('/start?' + params);
  await until(async () => (await status()).completed >= items, 150000);
  await post('/abort');
  await until(async () => !(await running()));
}

async function test() {
  const tab = await connect();
  const tables = () => tab.run("[...document.querySelectorAll('table')].filter(t=>t.offsetParent)" +
                               ".map(t=>t.tBodies[0]?t.tBodies[0].rows.length:0)");
  // The server appends the remembered form values behind the page.
  const memory = async () => (await (await fetch(HOST + '/')).text()).split('</html>')[1];
  const save = async (name, count) => {
    for (const f of fs.readdirSync(saved)) fs.unlinkSync(path.join(saved, f));
    const files = () => fs.readdirSync(saved).filter(f => !f.endsWith('crdownload'));
    await tab.run(click('btnSave'));
    await until(() => files().length, 25000);
    await sleep(600);                        // a second download would be a fault
    const names = files().length === 1 && zipNames(path.join(saved, files()[0]));
    check(name, names && names.length === count && names.some(f => /sums/.test(f)) === (count === 5),
          files().concat(names || 'not one valid ZIP').join(' '));
  };

  const before = await memory();
  await tab.open('/');
  const stored = [...before.matchAll(/'(num\w+)'\);if\(e\)e\.value='([\d.]+)'/g)].map(m => [m[1], m[2]]);
  check('the form shows the stored values', stored.length > 0 && await tab.run(JSON.stringify(stored) +
    '.every(w=>parseFloat(document.getElementById(w[0]).value)===parseFloat(w[1]))'));
  const hint = await tab.run("document.getElementById('unlimHint').innerText");
  check('round preview', /runs.*round/.test(hint) && !/NaN|undefined/.test(hint));

  await tab.run("document.querySelector('.btn-649').click()");
  check('start 6 of 49', await until(async () => (await running()) && (await status()).mode === '649'));
  check('progress shown', await until(() => tab.run("document.getElementById('progArea').style.display==='block'" +
    "&&document.getElementById('btnPause').style.display!=='none'")));
  for (const [name, want] of [['pause', true], ['continue', false]]) {
    await sleep(2500);                       // the page refreshes the button with its next poll
    await tab.run(click('btnPause'));
    check(name, await until(async () => (await status()).paused === want));
  }
  await tab.run(click('btnAbort'));
  check('abort', await until(async () => (await status()).state === 'aborted'));
  check('the start left the form memory as it was', (await memory()) === before);

  await session('mode=0&run=0.5&srun=0.5&gap=0&maxruns=30&passes=1&cal=0&fakepool=1&' + CHANNELS, 25);
  await tab.open('/');
  check('result tables filled', await until(async () => (await tables()).some(n => n >= 10)), await tables());
  const text = await tab.run('document.body.innerText');
  check('no NaN, undefined or template text', !/\bNaN\b|undefined|\{\{/.test(text));
  // R > 3 with ten cameras, all weights 1, lambda 0.5: 0.77 % by rank_window() on N(0,1) values
  const p3 = await tab.run('chance(3,10,{a:.5,b:1,e:1,g:1,h:1,y:1,z:1},100)');
  check('chance of R > 3', p3 > 0.65 && p3 < 0.9, p3);
  await sleep(1200);                         // the page allows one sort per second
  await tab.run("[...document.querySelectorAll('th[onclick]')].find(t=>t.offsetParent&&" +
                "/sortBy\\('mau'\\)/.test(t.getAttribute('onclick'))).click()");
  await sleep(2500);
  check('sort by Mau', (await tables()).some(n => n >= 10));
  await save('Save without a scoring: a ZIP of three files', 3);

  await session('mode=1&run=0.5&srun=0.2&gap=0&maxruns=10&passes=1&cal=0&' + CHANNELS, 6);
  await tab.open('/');
  await until(async () => (await tables()).some(n => n >= 5));
  await save('Save with a scoring: a ZIP of five files', 5);
  check('no script errors on /', !tab.errors.length, tab.errors.slice(0, 4));

  tab.errors.length = 0;
  await tab.open('/diag');
  check(`/diag shows ${NODES} nodes`, await until(() => tab.run("(r=>r.length===" + NODES +
    "&&![...r].some(x=>x.className==='off'))(document.querySelectorAll('#rows tr'))")));
  check('no script errors on /diag', !tab.errors.length, tab.errors.slice(0, 4));
}

test().catch(e => check('run through', false, e.stack)).finally(async () => {
  // Killing the started process leaves Chrome's others alive on Windows, and an open /diag
  // goes on polling every node. Ask the browser itself, and insist that its profile is free.
  await Promise.race([closeBrowser(), sleep(5000)]);
  await Promise.race([gone, sleep(5000)]);
  chrome.kill();
  const left = () => { try { fs.rmSync(dir, {recursive: true, force: true}); return false; } catch { return true; } };
  check('the browser is closed', await until(() => !left(), 15000), dir);
  process.exit(fails ? 1 : 0);
});
