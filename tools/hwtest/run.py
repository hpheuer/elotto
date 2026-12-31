"""Tests a running array over HTTP: python tools/hwtest/run.py --master 192.168.178.100

Groups (--only api,camera,session,long,page; default: all but long)
  api      every JSON endpoint parses, bad /start parameters are refused, foreign pages are refused
  camera   every node: extractor self-test, exposure ladder, /expose, bit scan
  session  abort, pause, the session lock, a Eurojackpot session with scoring and sweep;
           R's order and scale, pass statistics, Top-10, pool and jump board recomputed from the rows
  long     past 1000 items: compaction and the full table (about 12 minutes)
  page     the web page in a headless Chrome (page.js, needs node and Chrome)

--nodes N                      nodes that must answer the discovery, master included (default 10)
--save FILE / --compare FILE   store the api answers of one firmware, compare them with another's
                               (field names; run both right after a reboot of the master)
--source IP                    local address to send from (a VPN may route the LAN away)

WARNING: starts sessions, so the results in the master's RAM are lost. Refuses to run while a
session runs, and asks for --discard when the last session still holds results.
Exit code = number of failed checks. Needs only the Python standard library."""
import argparse, http.client, json, math, os, pickle, statistics, subprocess, sys, time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
FOREIGN = {'Origin': 'http://evil.example'}
COLUMNS = ('key', 'z', 'disp', 'nsd', 'ser', 'mau', 'byt', 'sync')
ALL_CHANNELS = 'lam=0.5&kz=1&kmau=1&kser=1&kdisp=1&kbyt=1&ksync=1'
SHORT = 'mode=1&run=0.5&maxruns=30&passes=1&cal=0&fakepool=1'   # no scoring, a random pool

GETS = ['/status', '/loops', '/loops?ev=1', '/focus', '/calibrate', '/camlog', '/diagjson',
        '/diagjson?all=1', '/otainfo', '/extremes', '/extremes?sort=z&dir=low', '/extremes?n=1000',
        '/extremes?full=1&from=0', '/extremes?score=1', '/extremes?sums=1', '/extremes?jumps=1',
        '/extremes?meas=1', '/extremes?meas=1&from=0']
BAD_GETS = ['/extremes?sort=nix', '/extremes?meas=1&from=x', '/extremes?meas=1&from=0&sort=z', '/extremes?n=0', '/extremes?dir=x', '/nix']
BAD_STARTS = ['loops=3', 'runs=1', 'rank=1', 'calint=5', 'nix=3', '=x', 'mode=2', 'mode=', 'run=0.1',
              'run=nan', 'srun=23', 'gap=11', 'gappct=101', 'gap=1&gappct=5', 'kdn=0.5', 'lam=1.1', 'kz=2', 'kz=0&kmau=0&kser=0&kdisp=0&kbyt=0&ksync=0',
              'kz=0&kmau=0&kser=0&kdisp=0&kbyt=0&run=0.4', 'fix=9',
              'fix=2&mode=1', 'fix=6', 'fix=3&maxruns=0', 'maxruns=-1', 'maxruns=1001', 'passes=0',
              'passes=256', 'confirm=2', 'cal=120001', 'unlimited=0', 'fakepool=x', 'run=' + '1' * 32,
              'run=1%00', 'nix=' + 'a' * 260]

fails = 0
t0 = time.time()


def check(name, ok, info=''):
    global fails
    fails += not ok
    print('%4.0f %s %s %s' % (time.time() - t0, 'ok  ' if ok else 'FAIL', name, info), flush=True)


def request(ip, method, path, headers=None, timeout=90):
    source = (args.source, 0) if args.source else None
    c = http.client.HTTPConnection(ip, timeout=timeout, source_address=source)
    try:
        c.request(method, path, headers=headers or {})
        r = c.getresponse()
        return r.status, r.read().decode('utf-8', 'replace')
    finally:
        c.close()


def strict(text):
    """JSON without NaN and Infinity, which Python would accept and a browser refuses."""
    def refuse(x):
        raise ValueError(x)
    return json.loads(text, parse_constant=refuse)


def get(path, ip=None):
    status, body = request(ip or args.master, 'GET', path)
    assert status == 200, (path, status, body[:120])
    return strict(body)


def post(path, ip=None, headers=None):
    return request(ip or args.master, 'POST', path, headers)


def on_all(f, ips):
    with ThreadPoolExecutor(len(ips)) as ex:
        return dict(zip(ips, ex.map(f, ips)))


# ── sessions ──────────────────────────────────────────────────────────────
def status():
    return get('/status')


def ended(d):
    return d['state'] != 'running'


def start(params):
    s, b = post('/start?' + params)
    assert s == 200, (params, s, b)


def wait(done, limit, step=2):
    """Polling the master costs it measuring time: keep `step` long in long sessions."""
    end = time.time() + limit
    while time.time() < end:
        d = status()
        if done(d):
            return d
        time.sleep(step)
    post('/abort')
    raise SystemExit('TIMEOUT: ' + str({k: d[k] for k in ('state', 'phase', 'round', 'completed', 'fault')}))


def abort():
    post('/abort')
    return wait(ended, 30, .5)


def all_rows():
    rows, at = [], 0
    while True:
        x = get('/extremes?full=1&from=%d' % at)
        rows += x['rows']
        at = x['next']
        if at >= x['span']:
            return rows


def clean(d):
    return (d['nodes_ok'] == len(nodes) and not d['flush_timeouts'] and not d['net_lost']
            and not d['pass_n_void'] and not d['fault'])


def check_results(tag, d):
    """Recomputes what the master published from the rows it measured."""
    rows = all_rows()
    ranked = [r for r in rows if not r.get('excl')]
    ident = {(r['round'], r['run']): r for r in rows}
    check(tag + ': every measured item is there, none twice',
          len(rows) == d['completed'] - d['pass_n_void'] == len(ident), (len(rows), d['completed']))

    # R needs the per-node values, which only the master has (host tests: the
    # arithmetic). Here: every row has one, no tie group, the scale of chance.
    keys = [r['key'] for r in ranked]
    ok = keys and all(k is not None for k in keys) and len(set(keys)) >= len(keys) - 2
    check(tag + ': every item has its own R', ok, (len(keys), len(set(keys))))
    if ok:
        m, s = statistics.fmean(keys), statistics.stdev(keys)
        check(tag + ': R has mean 0 and sigma 1', abs(m) < .1 + 4 / math.sqrt(len(keys)) and .75 < s < 1.35,
              'mean %+.3f sigma %.3f max %.2f' % (m, s, max(keys)))

    has = [r['sync'] is not None for r in ranked]
    check(tag + ': Sync only in windows long enough', all(has) if d['run_s'] >= .5 else not any(has), sum(has))

    z = [r['z'] for r in ranked]
    check(tag + ': pass mean and sigma', abs(statistics.fmean(z) - d['pass_mean']) < 1e-3
          and abs(statistics.stdev(z) - d['pass_sigma']) < 1e-3 and d['pass_n_valid'] == len(z),
          (d['pass_mean'], d['pass_sigma'], len(z)))

    wrong = []
    for col in COLUMNS:
        values = sorted(r[col] for r in ranked if r[col] is not None)
        for direction, want in (('low', values[:10]), ('high', values[::-1][:10])):
            x = get('/extremes?sort=%s&dir=%s' % (col, direction))
            if [r[col] for r in x['extremes']] != want or x['held'] != len(values):
                wrong.append((col, direction))
    check(tag + ': Top-10 in every column, both directions', not wrong, wrong)
    best = [r['key'] for r in get('/extremes?n=1000')['extremes']]
    check(tag + ': Save gets the largest R', best == sorted((r['key'] for r in ranked), reverse=True)[:1000])

    # R takes every camera value as mean 0 and sigma 1 under chance
    off = {n['ip']: n['ref'] for n in d['nodes'] if n['ref_bad']}
    check(tag + ': every camera fits the reference of R', d['nodes'] and not off
          and all(n['ref_n'] for n in d['nodes']), off)

    jumps = get('/extremes?jumps=1')['jumps']
    size = [abs(j['jump']) for j in jumps]
    off = [j for j in jumps if j['spass'] == 0 and j['k'] and
           abs((ident[j['round'], j['index']]['key'] or 0) - (j['key'] or 0)) > 2e-4]
    check(tag + ': jump board sorted, values match the rows', size and size == sorted(size, reverse=True) and not off)
    return rows


def check_pool(rows):
    """The numbers measured in a round are the ones with the largest sum per pass."""
    bad = seen = 0
    for snap in get('/extremes?sums=1')['snaps']:
        mine = [r for r in rows if r['round'] == snap['round']]
        if len(mine) < 10:
            continue
        used = {x for r in mine for x in r['euro' if snap['euro'] else 'nums']}
        val = {x['n']: x['sum'] / math.sqrt(x['k']) for x in snap['rows'] if x['k']}
        seen += 1
        bad += min(val[n] for n in used) < max(v for n, v in val.items() if n not in used) - 1e-3
    check('euro: the pool holds the largest sums', seen >= 2 and not bad, (seen, bad))

    # the scoring's own ranking: every measurement once, and its R add up to the sums
    meas, at = [], 0
    while True:
        x = get('/extremes?meas=1&from=%d' % at)
        meas += x['rows']
        at = x['next']
        if at >= x['held']:
            break
    top = [r['key'] for r in get('/extremes?meas=1&n=100')['rows']]
    check('euro: scoring measurements ranked', meas and x['total'] == x['held'] == len(meas)
          and len({(r['round'], r['pass'], r['euro'], r['num']) for r in meas}) == len(meas)
          and top == sorted((r['key'] for r in meas), reverse=True)[:100], (len(meas), x['total']))
    wrong = []
    for col in COLUMNS:
        values = sorted(r[col] for r in meas if r[col] is not None)
        for direction, want in (('low', values[:10]), ('high', values[::-1][:10])):
            if [r[col] for r in get('/extremes?meas=1&n=10&sort=%s&dir=%s' % (col, direction))['rows']] != want:
                wrong.append((col, direction))
    check('euro: scoring measurements in every column, both directions', not wrong, wrong)
    add = {}
    for r in meas:
        k = (r['round'], r['euro'], r['num'])
        add[k] = add.get(k, 0) + r['key']
    off = [abs(add.get((s['round'], s['euro'], x['n']), 0) - x['sum']) for s in get('/extremes?sums=1')['snaps']
           for x in s['rows'] if x['k']]
    check('euro: the sums are the sums of R', off and max(off) < 2e-3, max(off, default=None))


# ── groups ────────────────────────────────────────────────────────────────
def shape(x, path=''):
    """The set of keys of a JSON answer; the values change with every measurement."""
    if isinstance(x, dict):
        return {path} | {s for k, v in x.items() for s in shape(v, path + '.' + k)}
    if isinstance(x, list):
        return {path + '[]'} | {s for v in x for s in shape(v, path + '[]')}
    return {path}


def group_api():
    answers = {}
    for p in GETS:
        s, b = request(args.master, 'GET', p)
        try:
            answers['GET ' + p] = (s, frozenset(shape(strict(b))))
        except ValueError as e:
            answers['GET ' + p] = (s, repr(e))
    broken = [p for p, (s, a) in answers.items() if s != 200 or isinstance(a, str)]
    check('api: every endpoint answers valid JSON', not broken, broken)

    for p in BAD_GETS:
        answers['GET ' + p] = request(args.master, 'GET', p)
    for p in BAD_STARTS:
        answers['POST /start?' + p] = post('/start?' + p)
    taken = [p for p, a in answers.items() if '/start?' in p and a[0] != 400]
    check('api: %d bad /start requests refused' % len(BAD_STARTS), not taken, taken)
    if not ended(status()):
        abort()

    for p in ('/start?mode=2', '/abort', '/pause?on=1', '/probe', '/pool', '/expose?exp=1600', '/reboot'):
        answers['foreign POST ' + p] = post(p, headers=FOREIGN)
    for p in ('/camtest', '/linearity'):
        answers['foreign GET ' + p] = request(args.master, 'GET', p, FOREIGN)
    let_in = [p for p, a in answers.items() if p.startswith('foreign') and a[0] != 403]
    check('api: foreign pages refused', not let_in, let_in)

    if args.save:
        with open(args.save, 'wb') as f:
            pickle.dump(answers, f)
    if args.compare:
        with open(args.compare, 'rb') as f:
            old = pickle.load(f)
        diff = [p for p in old if old[p] != answers.get(p)]
        check('api: same answers as ' + args.compare, not diff, diff)


def group_camera():
    def one(ip):
        bad = []
        c = get('/camtest', ip)
        if not all(v for k, v in c.items() if k.endswith('equal')) or not c['popcount_ok']:
            bad.append('extractors differ')
        before = get('/linearity?settle=300', ip)
        if not before['ok'] or not all(s['applied'] for s in before['steps']):
            bad.append('linearity')
        s, b = post('/expose?exp=%d' % before['restored_exposure'], ip)
        if s != 200 or not strict(b)['ok']:
            bad.append('expose')
        if not get('/camtest?bitscan=2', ip)['pairs'] > 0:
            bad.append('bitscan')
        bad += ['dump=' + v for v in ('-6', 'x', '99999999')
                if request(ip, 'GET', '/camtest?dump=' + v)[0] != 400]
        bad += ['bitscan=' + v for v in ('', '-5', 'abc', '0', '121')
                if request(ip, 'GET', '/camtest?bitscan=' + v)[0] != 400]
        bad += ['settle=' + v for v in ('-5', 'abc', '300x', '199', '5001')
                if request(ip, 'GET', '/linearity?settle=' + v)[0] != 400]
        bad += ['linearity exp=' + v for v in ('', '32,abc,64', '32,,64', '32,', '0', '65536', '-5', '1,2,3,4,5,6,7,8,9',
                                               ','.join(['00000000032'] * 6))
                if request(ip, 'GET', '/linearity?exp=' + v)[0] != 400]
        two = request(ip, 'GET', '/linearity?exp=32,64&settle=200')
        if two[0] != 200 or [s['exposure'] for s in strict(two[1])['steps']] != [32, 64]:
            bad.append('linearity exp=32,64')
        bad += ['exp=' + v for v in ('abc', '-5', '0', '65536')
                if post('/expose?exp=' + v, ip)[0] != 400]
        return bad
    r = on_all(one, nodes)
    check('camera: self-test, exposure and bit scan on %d nodes' % len(nodes),
          not any(r.values()), {k: v for k, v in r.items() if v})


def group_session():
    start(SHORT)
    d = abort()
    check('session: early abort', d['state'] == 'aborted' and d['completed'] <= 1)

    start(SHORT)
    post('/pause?on=1')
    time.sleep(4)                       # the run in flight still finishes
    held = status()['completed']
    time.sleep(2)
    d = status()
    check('session: pause holds', d['paused'] and d['completed'] == held, held)
    refused = [q for q in ('on=2', 'on=', 'on=00000000', 'x=1') if post('/pause?' + q)[0] != 400]
    check('session: bad /pause requests refused', not refused, refused)
    post('/pause?on=0')
    d = wait(lambda d: d['completed'] >= held + 3 or ended(d), 60, 1)
    check('session: goes on after the pause', not ended(d))
    locked = {p: post(p)[0] for p in ('/start?mode=1', '/probe', '/update', '/reboot')}
    for ip in (nodes[0], nodes[-1]):
        for method, p in (('GET', '/camtest'), ('GET', '/linearity'), ('POST', '/expose?exp=1600'),
                          ('POST', '/reboot')):
            locked[ip + p] = request(ip, method, p)[0]
    check('session: locks commands and cameras', set(locked.values()) == {409}, locked)
    abort()

    start('mode=0&run=0.5&srun=0.2&gap=0&maxruns=40&passes=1&cal=6000&' + ALL_CHANNELS)
    wait(lambda d: d['loops_done'] >= 2 or ended(d), 420)
    d = abort()
    check('euro: two rounds with scoring and sweep', d['loops_done'] >= 2 and clean(d),
          (d['completed'], d['pass_sigma'], d['fault']))
    check_pool(check_results('euro', d))
    sweeps = on_all(lambda ip: get('/calibrate', ip), nodes)
    check('euro: sweep passed on every node', all(c['ran'] and c['ok'] for c in sweeps.values()))
    logs = on_all(lambda ip: get('/camlog', ip), nodes[1:])
    tags = {tuple(w['tag'] for w in l['win'] if w['ses'] == l['ses']) for l in logs.values()}
    check('euro: slaves logged the same windows in the same order', len(tags) == 1 or not logs)

    start(SHORT)
    d = status()
    check('session: a new one shows nothing of the last',
          not d['completed'] and not d['pass_n_valid'] and not d.get('pool_main') and not d['loops_done'])
    abort()


def group_long():
    start('mode=1&run=0.2&gap=0&maxruns=400&passes=1&cal=0&fakepool=1&' + ALL_CHANNELS)
    wait(lambda d: d['compacted'] > 0 and d['round_done'] >= 15 or ended(d), 1200, 6)
    d = abort()
    check('long: compaction', d['compacted'] > 0 and clean(d), (d['completed'], d['compacted'], d['fault']))
    check_results('long', d)


def group_page():
    r = subprocess.run(['node', os.path.join(HERE, 'page.js'), 'http://' + args.master, str(len(nodes))],
                       capture_output=True, text=True, encoding='utf-8', timeout=400)
    print(r.stdout.rstrip())
    check('page: page.js', r.returncode == 0, r.stderr[-400:])


GROUPS = {'api': group_api, 'camera': group_camera, 'session': group_session,
          'long': group_long, 'page': group_page}

if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--master', required=True)
    ap.add_argument('--source')
    ap.add_argument('--nodes', type=int, default=10)
    ap.add_argument('--only', default='api,camera,session,page')
    ap.add_argument('--save')
    ap.add_argument('--compare')
    ap.add_argument('--discard', action='store_true')
    args = ap.parse_args()
    groups = args.only.split(',')
    if set(groups) - set(GROUPS):
        ap.error('unknown group in --only')

    d = status()
    if not ended(d):
        sys.exit('a session is running: not touched')
    if d['completed'] and not args.discard:
        sys.exit('the last session still holds %d results; Save them, then use --discard' % d['completed'])
    print(post('/probe')[1].strip(), d['fw_version'])
    nodes = [args.master] + [n['ip'] for n in status()['nodes'][1:]]    # row 0 is the master
    check('%d of %d nodes answer the discovery' % (len(nodes), args.nodes), len(nodes) == args.nodes)
    if fails:
        sys.exit('stopped: reboot the missing nodes first')
    up = d['uptime_ms']
    for g in groups:
        GROUPS[g]()
    d = status()
    check('no reboot during the test', d['uptime_ms'] > up, d['reset_reason'])
    print('ALL PASSED' if not fails else '%d FAILED' % fails)
    sys.exit(min(fails, 100))
