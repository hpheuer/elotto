"""Host tests of the statistics, the ranking and the pool sizes and the /start parameters in main/: python tools/hosttest/run.py
Needs clang (LLVM) with the MSVC build tools; CLANG= overrides its path. The C code is
the firmware's own (extract.py), every reference here is computed independently."""
import ctypes as C, itertools, math, os, random, shutil, subprocess, sys, tempfile
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import extract, params
from statistics import NormalDist
from decimal import Decimal as D, getcontext
from concurrent.futures import ThreadPoolExecutor
_clang=os.environ.get('CLANG') or shutil.which('clang') or r'C:\Program Files\LLVM\bin\clang.exe'
_dir=tempfile.mkdtemp(prefix='elotto_hosttest_'); extract.write(os.path.join(_dir,'lib.c'))
subprocess.run([_clang,'-std=c11','-O2','-Wno-deprecated-declarations','-shared','lib.c','-o','lib.dll'],cwd=_dir,check=True)
L=C.CDLL(os.path.join(_dir,'lib.dll')); d=C.c_double; nan=math.nan; N=NormalDist()
for f in 'sample_sigma sync_rstar window_sync q_null'.split(): getattr(L,f).restype=d
L.disp_u.restype=C.c_float; L.disp_u.argtypes=[C.c_float,C.c_float]
fail=0
def ck(name,ok,info=''):
    global fail; fail+=not ok; print(('ok   ' if ok else 'FAIL ')+name,info,flush=True)
R=random.Random(7); fin=math.isfinite
# 0 soft-down floor, exhaustive over 5 nodes (ok, soft, want), plus eight nodes with five already soft
def floor(w,sc,ok,so,fl):
    n=len(w); B=C.c_bool*n; b=B(*w); L.soft_floor_keep(b,(d*n)(*sc),B(*ok),B(*so),n,fl); return list(b)
def floor_ok(w,sc,ok,so,fl):
    g=floor(w,sc,ok,so,fl); I=range(len(w)); act=lambda q:sum(ok[i] and not so[i] and not q[i] for i in I)
    spared=[i for i in I if w[i] and not g[i]]; left=[sc[i] for i in I if g[i] and ok[i] and not so[i]]
    must=max(act(w),min(fl,sum(ok[i] and not so[i] for i in I)))
    return (not any(g[i] and not w[i] for i in I) and all(ok[i] and not so[i] for i in spared) and act(g)==must
            and len(spared)==must-act(w) and all(sc[i]<=x for i in spared for x in left))
bad=0 if floor_ok([i in(0,5,6,7) for i in range(8)],[1.07]*8,[True]*8,[i<5 for i in range(8)],1) else 1
for q in itertools.product((False,True),repeat=15):
    bad+=sum(not floor_ok(q[:5],sc,q[5:10],q[10:],fl) for fl,sc in ((1,(1.3,1.1,1.5,1.1,1.2)),(2,(1.5,1.4,1.3,1.2,1.1))))
ck('soft_floor_keep',bad==0,f'{bad} violations')
# 0b pool: combinations against itertools, pool sizes against the exhaustive best split
bad=0
for n in range(2,13):
    for k in range(1,min(n,6)+1):
        pool=sorted(R.sample(range(1,51),n)); P=(C.c_uint8*n)(*pool); o=(C.c_uint8*k)()
        for i,ref in enumerate(itertools.combinations(pool,k)): L.nth_combination(P,n,k,i,o); bad+=tuple(o)!=ref
        bad+=L.comb(n,k)!=math.comb(n,k)
ck('nth_combination, comb',bad==0,f'{bad} violations')
bad=0
def sizes(eu,fix,cap):
    a,b=C.c_int(),C.c_int(); L.unlimited_pool_sizes(C.c_bool(eu),5 if eu else 6,fix,cap,C.byref(a),C.byref(b)); return a.value,b.value
for eu in (False,True):
    nm=5 if eu else 6
    for fix in (0,*range(2 if eu else 3,nm+1)):
        for cap in range(1,401):
            p,q=sizes(eu,fix,cap); f=lambda p,q: math.comb(p-fix,nm-fix)*(math.comb(q,2) if eu else 1)
            pm=nm if fix>=nm else (50 if eu else 49) if fix else p+1
            bad+=f(p,q)>cap or not nm<=p or any(f(u,v)<=cap and f(u,v)>f(p,q) for u in range(nm,pm+1) if fix or u<=p for v in (range(2,q+1) if eu else (0,)))
ck('unlimited_pool_sizes fits and is maximal',bad==0 and sizes(False,0,100)==(9,0),f'{bad} violations')
def W(*w): L.setw((d*7)(*w))
# 1 the key R from first principles: one window alone, null moments by enumeration of E[..]
SIDE=(0,-1,0,1,1)
def moments(k,lam,one):
    # E and sd of (1-l)*S2+l*S1^2 through the raw moments of a, summed over all index tuples
    M=[1,1/math.sqrt(2*math.pi),.5,2/math.sqrt(2*math.pi),1.5] if one else [1,0,1,0,3]
    def E(ix):
        p=1.
        for q in set(ix): p*=M[ix.count(q)]
        return p
    c=lambda i,j: (1 if i==j else lam)
    I=range(k); m=sum(c(i,j)*E((i,j)) for i in I for j in I)
    v=sum(c(i,j)*c(a,b)*E((i,j,a,b)) for i in I for j in I for a in I for b in I)
    return m,math.sqrt(v-m*m)
b=max(abs(L.q_null(k,C.c_float(l),o,q)-moments(k,l,o)[q]) for k in (1,2,3,6,10) for l in (0,.25,.5,1) for o in (0,1) for q in (0,1))
ck('null moments of Q, exact',b<1e-5,f'max err {b:.1e}')
g=[(.5*10+.5*x*x-10)/L.q_null(10,C.c_float(.5),0,1) for x in (10,math.sqrt(10),0)]
ck('R doc examples',all(abs(a-b)<.005 for a,b in zip(g,(5.58,0,-.62))),str([round(x,2) for x in g]))
def ref(u,sy,w):
    """dn mau ser disp byt sync key of one window u[5][10]"""
    have=[i for i in range(10) if fin(u[0][i])]; o=[nan]*7; lam=w[1]; cw=(w[0],w[2],w[3],w[4],w[5]); dev=df=r=w2=0
    for c in range(5):
        v=[u[c][i] for i in have if fin(u[c][i])]
        if not v: continue
        k=len(v); mu=math.fsum(v)/k; dev+=math.fsum((x-mu)**2 for x in v); df+=k-1
        if c: o[c]=math.fsum(v)/math.sqrt(k)
        if not cw[c]>0: continue
        a=[max(0,x*SIDE[c]) if SIDE[c] else x for x in v]; m,s=[L.q_null(k,C.c_float(lam),int(SIDE[c]!=0),q) for q in (0,1)]
        r+=cw[c]*((1-lam)*sum(x*x for x in a)+lam*sum(a)**2-m)/s; w2+=cw[c]**2
    if df: o[0]=math.sqrt(dev/df)
    if have and fin(sy):
        o[5]=sy
        if w[6]>0: r+=w[6]*sy; w2+=w[6]**2
    if w2: o[6]=r/math.sqrt(w2)
    return o
# 4 sigma estimators
def samp(v): m=math.fsum(v)/len(v); return math.sqrt(math.fsum((x-m)**2 for x in v)/(len(v)-1))
b=0
for _ in range(5000):
    v=[R.gauss(1,2) for _ in range(R.randint(2,60))]; b=max(b,abs(L.sample_sigma(len(v),d(sum(v)),d(sum(x*x for x in v)))-samp(v)))
ck('sample sigma',b<1e-9,f'max err {b:.1e}')
# 5 sync
m10=(C.c_int*10)(*[9]*10); rs=lambda c,m: L.sync_rstar(d(c),(C.c_int*len(m))(*m),len(m)); sd=math.sqrt(450)
got=[rs(x*sd,[9]*10) for x in (7.84,3,-2.4)]
ck('sync_rstar doc values',all(abs(a-b)<.011 for a,b in zip(got,(4.72,2.40,-3.38))),str([round(x,3) for x in got]))
bad=0; jump=0
for m in ([9]*10,[1],[1]*10,[9],[4,9,2],[8]*9):
    s=math.sqrt(sum(q*(q+1)/2 for q in m)); pr=None
    for i in range(-4000,8001):
        g=rs(i*s/1000,m)
        if not fin(g): bad+=1
        elif pr is not None:
            bad+=g<=pr; jump=max(jump,g-pr) if len(m)>1 else jump
        pr=g
ck('sync_rstar finite + monotone',bad==0,f'{bad} violations, largest step {jump:.4f} per 0.001 sigma')
W(*[1]*7)
b=0
for _ in range(3000):
    sl=[[nan if R.random()<.15 else R.gauss(0,1) for _ in range(10)] for _ in range(10)]; mk=R.randrange(1024); c=0; ms=[]
    for t in range(10):
        v=[C.c_float(sl[i][t]).value for i in range(10) if mk>>i&1 and fin(sl[i][t])]
        if len(v)>1: c+=sum(v[a]*v[e] for a in range(len(v)) for e in range(a)); ms.append(len(v)-1)
    g=L.window_sync((C.c_float*100)(*[x for r in sl for x in r]),C.c_uint16(mk)); r=rs(c,sorted(ms)[1:]) if len(ms)>1 else nan
    b=max(b,0 if math.isnan(g) and math.isnan(r) else abs(g-r))
ck('window_sync vs pair products',b<1e-6,f'max err {b:.1e}')
# 6 one window: every column and R
def run(U,sy):
    n=len(U); f=(C.c_float*(50*n))(*[x for u in U for c in u for x in c]); o=(d*(7*n))(); L.windows(f,(C.c_float*n)(*sy),n,o); return [list(o[7*j:7*j+7]) for j in range(n)]
F=lambda x:C.c_float(x).value
def noise(n,p=0,s=1): return [[[nan if p and R.random()<p else F(R.gauss(0,s)) for _ in range(10)] for _ in range(5)] for _ in range(n)]
gs=lambda n: [F(R.gauss(0,1)) for _ in range(n)]
mx=[0]*7; alone=True
for rep in range(60):
    n=60; w=[R.choice((0,1,R.random())) for _ in range(7)]; w[0]=w[0] or .5; W(*w)
    U=noise(n,.08,R.choice((1,1,6)))
    if rep%4==0: U[0]=[[nan]*10]*5; U[1]=[[x if i==3 else nan for i,x in enumerate(c)] for c in U[1]]
    sy=[nan if R.random()<.05 else x for x in gs(n)]; g=run(U,sy)
    for a,u,y in zip(g,U,sy):
        for c,(p,q) in enumerate(zip(a,ref(u,y,w))): mx[c]=9 if fin(p)!=fin(q) else max(mx[c],abs(p-q)) if fin(p) and abs(q)<30 else mx[c]
    # a measurement does not know the others: alone, or among wild neighbours, it reads the same
    j=R.randrange(n); V=noise(n,0,50); V[j]=U[j]; vs=gs(n); vs[j]=sy[j]
    alone&=all(str(x)==str(y)==str(z) for x,y,z in zip(g[j],run([U[j]],[sy[j]])[0],run(V,vs)[j]))
nm='dn mau ser disp byt sync key'.split(); tol=[1e-4,1e-5,6e-4,1e-5,6e-4,5.1e-3,3e-3]
ck('rank_window columns and R vs brute force',all(a<t for a,t in zip(mx,tol)),str({k:float(f'{v:.1e}') for k,v in zip(nm,mx)}))
ck('rank_window: a measurement is ranked on itself alone',alone)
W(1,.5,1,1,1,1,1); u=noise(1); u[0][1]=[F(500.)]*10; u[0][2]=[F(-500.)]*10; g=run(u,[0.])[0]
ck('R of a broken camera array stays finite',all(fin(x) for x in g) and g[2]==-32,str([round(x,1) for x in g]))
b=max(abs(samp([L.disp_u(math.sqrt(R.gammavariate((p-1)/2,2/(p-1))),p) for _ in range(20000)])-1) for p in (1865,5595,46000))
ck('disp_u of noise has sigma 1',b<.02 and abs(L.disp_u(1.0095,5595)-1.005)<.01 and math.isnan(L.disp_u(nan,5595)),f'max err {b:.3f}')
# 6a R under chance and with a planted effect; k nodes missing stay fair
for p in (0,.3):
    ks=[r[6] for r in run(noise(15000,p),gs(15000))]
    m=sum(ks)/len(ks); s=samp(ks); ck(f'R of noise, {p:.0%} missing: mean 0, sigma 1, no ties',abs(m)<.03 and abs(s-1)<.04 and len(set(ks))>len(ks)*.99,f'mean {m:+.3f} sd {s:.3f} distinct {len(set(ks))}/{len(ks)}')
def av(p,c=0): u=[[F(0)]*10 for _ in range(5)]; u[c]=[F(x) for x in p]; return run([u],[0.])[0][6]
x=math.sqrt(10); o=[av([2]*10),av([2*math.sqrt(2)]*5+[0]*5),av([2*math.sqrt(10/3)]*3+[0]*7),av([2*x]+[0]*9),av([2]*5+[-2]*5)]
ck('R: same strength, more agreeing nodes rank higher',all(a>b for a,b in zip(o,o[1:])),str([round(v,2) for v in o]))
o=[av([s]*10) for s in (0,1,2,4,8,30)]; ck('R: grows with the strength, no bound',all(a<b for a,b in zip(o,o[1:])),str([round(v,2) for v in o]))
ck('R: Mau only -, Disp only +',av([-3]*10,1)>3>0>av([3]*10,1) and av([3]*10,3)>3>0>av([-3]*10,3))
# 6b compaction: no row may disappear
n=1900; v=[F(R.gauss(0,1)) for _ in range(n)]
def compact(cap,used=0):
    h=(C.c_int16*2000)(); f=(C.c_int16*2000)(); a=C.c_int(); b=C.c_int()
    e=L.compact((C.c_float*n)(*v),n,cap,used,h,C.byref(a),f,C.byref(b)); return e,h[:a.value],f[:b.value]
e,h,f=compact(25000); top=sorted(sorted(range(n),key=lambda j:-v[j])[:1000])
ck('compaction: top 1000 held, the rest in the full table',not e and h==top and sorted(h+f)==list(range(n)))
ck('compaction: ends the session while one more still fits',compact(25000,25000-1000-900+1)[0]==1 and compact(25000,25000-1000-900)[0]==0)
e,h,f=compact(0); ck('compaction: without a full table every row is held',not e and h==list(range(n)) and not f)
# 7 null of Sync, independent cameras
def job(a): o=(d*13)(); L.mc(C.c_uint64(a[0]),a[1],a[2],a[3],o); return list(o)
cfg=[(10,10),(9,10),(5,10),(2,10),(10,5),(10,3),(10,2),(3,2),(10,1)]; per=50000; parts=8
with ThreadPoolExecutor(6) as ex:
    res=list(ex.map(job,[(1000*a+b+1,per,k,s) for a,(k,s) in enumerate(cfg) for b in range(parts)]))
print('Sync null: nodes x slots | mean sd skew | P(z<-3) P(z<-2) P(z>2) P(z>3) relative to N(0,1)')
for a,(k,s) in enumerate(cfg):
    o=[sum(x) for x in zip(*res[a*parts:(a+1)*parts])]; n=o[0]
    if s==1: ck('Sync: one slot has no value',n==0); continue
    m=o[1]/n; v=o[2]/n-m*m; sk=(o[3]/n-3*m*o[2]/n+2*m**3)/v**1.5
    t=[o[4+i]/n/N.cdf(-abs(x)) for i,x in enumerate((-4,-3,-2,-1,1,2,3,4))]
    print(f'  {k:2}x{s:<2} {m:+.3f} {math.sqrt(v):.3f} {sk:+.3f} | {t[1]:.2f} {t[2]:.2f} {t[5]:.2f} {t[6]:.2f}  nan={o[12]:.0f}')
    if (k,s) in((10,10),(10,5)): ck(f'Sync null {k}x{s} is N(0,1)',abs(m)<.01 and abs(v-1)<.02 and abs(sk)<.03 and all(abs(t[i]-1)<.15 for i in(1,2,5,6)))
params.check(ck,_clang,_dir)
print('FAILED' if fail else 'ALL PASSED',fail); sys.exit(fail>0)
