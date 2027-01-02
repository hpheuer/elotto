"""POST /start parameters: start_params.c as it is, against an independent Python parser.
Run by run.py: check(ck, clang, dir)."""
import ctypes as C, math, os, random, re, subprocess
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..')
WRAP = '''#include "start_params.c"
__declspec(dllexport) int sp(const char *q, double *o, char *err, int cap) {
  StartReq r; if (!start_params_parse(q, &r, err, cap)) return 0;
  double v[] = { r.mode, r.runs_cap, r.passes, r.mpasses, r.run_ms, r.srun_ms, r.gap_ms, r.sgap_ms, r.cal_ms, r.fake_pool,
    r.lam, r.k_mau, r.k_ser, r.k_disp, r.k_byt, r.k_sync, r.k_z, r.fix, r.from_form, r.segments, r.ssegments };
  memcpy(o, v, sizeof v); return 1; }
'''
# the only ESP-IDF names the project headers need
STUB = {'esp_err.h': '#pragma once\ntypedef int esp_err_t;\n', 'esp_http_server.h': '#pragma once\ntypedef struct httpd_req httpd_req_t;\n'}

def build(clang, d, wrap=WRAP, name='params'):
    for f, t in {**STUB, name + '.c': wrap}.items():
        with open(os.path.join(d, f), 'w', encoding='utf-8') as h: h.write(t)
    inc = [d, ROOT + '/main'] + [ROOT + f'/components/elotto_{c}/include' for c in ('camera', 'link', 'gcp', 'ota')]
    subprocess.run([clang, '-std=gnu17', '-O1', '-Wno-deprecated-declarations', '-Wno-unused-function', '-shared', name + '.c', '-o', name + '.dll']
                   + ['-I' + os.path.abspath(i) for i in inc], cwd=d, check=True)
    f = C.CDLL(os.path.join(d, name + '.dll')).sp
    def call(q):
        o = (C.c_double * 21)(); e = C.create_string_buffer(256)
        return (list(o), '') if f(q.encode('latin1'), o, e, 256) else (None, e.value.decode())
    return call

# ── the reference: ranges written out from the start-params skill ──
# strtol/strtod skip leading blanks ('+' is one), strtod also reads hex
NUM = re.compile(r'\s*[+-]?\d+\Z'); FLT = re.compile(r'\s*[+-]?(\d+\.?\d*|\.\d+)([eE][+-]?\d+)?\Z'); HEX = re.compile(r'\s*0x[0-9a-fA-F]+\Z')
KEYS = ('lam', 'kmau', 'kser', 'kdisp', 'kbyt', 'ksync', 'kz')
def dec(v):
    out, i = '', 0
    while i < len(v):
        m = re.match(r'%([0-9a-fA-F]{2})', v[i:]); c = chr(int(m[1], 16)) if m else ' ' if v[i] == '+' else v[i]
        if c == '\0': raise ValueError
        out += c; i += 3 if m else 1
    return out
def integer(v, lo, hi, zero=False):
    if not NUM.match(v) or not (lo <= int(v) <= hi or zero and int(v) == 0): raise ValueError
    return int(v)
def real(v, lo, hi):
    if not (FLT.match(v) or HEX.match(v)): raise ValueError
    x = float(int(v, 16)) if HEX.match(v) else float(v)
    if not lo <= x <= hi: raise ValueError
    return x
def ref(q):
    p = {}
    try:
        for part in q.split('&'):
            if not part: continue
            k, _, v = part.partition('=')
            if k not in ('mode', 'run', 'srun', 'gap', 'gappct', 'fix', 'maxruns', 'passes', 'mpasses', 'confirm', 'cal', 'unlimited', 'fakepool', *KEYS) or len(v) > 31: raise ValueError
            if k in p: continue
            v = dec(v)
            if k in ('mode', 'confirm', 'fakepool', 'unlimited'):
                if v not in (('1',) if k == 'unlimited' else ('0', '1')): raise ValueError
                p[k] = int(v)
            elif k in ('run', 'srun'): p[k] = int(real(v, .2, 90) * 1000 + .5)
            elif k == 'gap': p[k] = int(real(v, 0, 2) * 1000 + .5)
            elif k in KEYS: p[k] = real(v, 0, 1)
            else: p[k] = integer(v, *{'gappct': (0, 100), 'fix': (0, 6), 'maxruns': (1, 1000, True), 'passes': (1, 255, True), 'mpasses': (1, 255, True), 'cal': (0, 120000)}[k])
        g = p.get; mode = g('mode', 0); cap = g('maxruns', 100); ps = g('passes', 20); mps = g('mpasses', 1); fix = g('fix', 0)
        if not any(g(k, 1) > 0 for k in KEYS[1:]): raise ValueError
        if ps == 0 and cap or mps == 0 and cap == 0 or fix and (cap == 0 or not (3 <= fix <= 6 if mode else 2 <= fix <= 5)) or 'gap' in p and 'gappct' in p: raise ValueError
        if cap > 0 and mps != 1:
            nm = 6 if mode else 5
            min_two = (nm - fix + 1) if fix < nm else 0
            if not mode and (min_two == 0 or 3 < min_two): min_two = 3
            if min_two == 0 or cap < min_two: raise ValueError
    except ValueError: return None
    run = g('run', 5000); srun = g('srun', run)
    if not any(g(k, 1) > 0 for k in KEYS[1:] if k != 'ksync') and (srun < 500 or cap and run < 500): return None
    gap = [p['gap']] * 2 if 'gap' in p else [min(2000, int(w * (g('gappct', 40) / 100) + .5)) for w in (run, srun)]
    return [mode, cap, ps, mps, run, srun, *gap, g('cal', 10000), g('fakepool', 0), *[g(k, .5 if k == 'lam' else 1) for k in KEYS], fix, g('confirm', 0)]

def queries(R, n):
    V = {'mode': '0 1 2', 'run': '0.2 5 90 1.5 0.19 90.1 nan inf 1e1', 'srun': '0.2 3 91 2.25', 'gap': '0 0.05 2 2.1 -1', 'gappct': '0 5 100 101 5.5',
         'fix': '0 1 2 3 5 6 7', 'maxruns': '-1 0 1 2 3 6 7 9 100 1000 1001', 'passes': '0 1 20 255 256', 'mpasses': '-1 0 1 5 255 256', 'confirm': '0 1 01', 'cal': '0 6000 120000 120001',
         'unlimited': '1 0 x', 'fakepool': '0 1', **{k: '0 1 0.8 1.01 -0.1 80' for k in KEYS}, 'went': '1', 'kdn': '0.5', 'loops': '', 'nix': '3', '': 'x'}
    bad = ['', ' 1', '1 ', '%31', '1%00', '%2', '9' * 31, '9' * 32, '+1', '0x10', '1%2E5', 'NaN', '.5', '1.']
    for run in ('0.2', '0.499', '0.5', '3'):      # Sync alone needs a window that has it
        for rest in ('', '&srun=0.2', '&srun=0.5', '&maxruns=0', '&maxruns=0&srun=1', '&kz=1'):
            yield 'kmau=0&kser=0&kdisp=0&kbyt=0&run=' + run + rest + ('' if 'kz' in rest else '&kz=0')
    for _ in range(n):
        ks = R.sample(sorted(V), R.choice((0, 1, 1, 2, 3, 4, 6)))
        parts = []
        for k in ks:
            if not k and R.random() < .8: continue
            vs = V[k].split() or ['1']
            parts.append(k + ('' if R.random() < .02 else '=' + (R.choice(bad) if R.random() < .06 else R.choice(vs))))
        if parts and R.random() < .1: parts.append(R.choice(parts))
        yield R.choice(('&', '&', '&', '&&')).join(parts)

def check(ck, clang, d):
    sp = build(clang, d); R = random.Random(11); bad = []; ok = n = 0
    for q in queries(R, 60000):
        o, e = sp(q); want = ref(q); n += 1; ok += o is not None
        if (o is None) != (want is None) or (o is None) != bool(e) or o and any(abs(a - b) > 1e-9 for a, b in zip(o, want)): bad.append((q, o, want, e))
    ck('start parameters against the reference', not bad and ok > 5000, f'{n} queries, {ok} accepted, {len(bad)} differ {bad[:2]}')
