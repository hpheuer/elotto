"""Host tests of the statistics, the block centring and the pool sizes and the /start parameters in main/: python tools/hosttest/run.py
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
for f in 'sample_sigma robust_sigma sync_rstar window_sync q_null'.split(): getattr(L,f).restype=d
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
# 1 the key R from first principles: every value against the others alone, null moments by enumeration of E[..]
SIDE=(0,-1,0,1,1)
def loo(v,j):
    o=[x for i,x in enumerate(v) if i!=j]; m=math.fsum(o)/len(o); s=math.sqrt(math.fsum((x-m)**2 for x in o)/(len(o)-1))
    t=(v[j]-m)/(s*math.sqrt(1+1/len(o))); f=len(o)-1
    return math.copysign(math.sqrt(f*math.log1p(t*t/f))*(8*f+1)/(8*f+3),t)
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
def refR(cols,sy,w,n):
    lam=w[1]; cw=(w[0],w[2],w[3],w[4],w[5]); U=[[{} for _ in range(5)] for _ in range(n)]
    for c in range(5):
        for i in range(10):
            js=[j for j in range(n) if fin(cols[0][j][i]) and fin(cols[c][j][i])]
            if len(js)<4: continue
            v=[cols[c][j][i] for j in js]
            for a,j in enumerate(js): U[j][c][i]=loo(v,a)
    js=[j for j in range(n) if fin(sy[j]) and any(fin(x) for x in cols[0][j])]; ys={j:loo([sy[q] for q in js],a) for a,j in enumerate(js)} if len(js)>3 else {}
    out=[]
    for j in range(n):
        r=w2=0
        for c in range(5):
            u=[max(0,x*SIDE[c]) if SIDE[c] else x for x in U[j][c].values()]
            if not u or not cw[c]>0: continue
            m,s=[L.q_null(len(u),C.c_float(lam),int(SIDE[c]!=0),q) for q in (0,1)]
            r+=cw[c]*((1-lam)*sum(x*x for x in u)+lam*sum(u)**2-m)/s; w2+=cw[c]**2
        if w[6]>0 and j in ys and any(fin(x) for x in cols[0][j]): r+=w[6]*ys[j]; w2+=w[6]**2
        out.append(r/math.sqrt(w2) if w2 else nan)
    return out
# 4 sigma estimators
def samp(v): m=math.fsum(v)/len(v); return math.sqrt(math.fsum((x-m)**2 for x in v)/(len(v)-1))
def med(v): v=sorted(v);k=len(v);return (v[(k-1)//2]+v[k//2])/2
def rob(v):
    if len(v)>=5:
        m=med(v); s=1.4826*med([abs(x-m) for x in v])*len(v)/(len(v)-.8)
        if s>0: return s
    return samp(v)
def arr(v): return (d*len(v))(*v)
b=0
for _ in range(5000):
    v=[R.gauss(1,2) for _ in range(R.randint(2,60))]; b=max(b,abs(L.sample_sigma(len(v),d(sum(v)),d(sum(x*x for x in v)))-samp(v)),abs(L.robust_sigma(arr(v),len(v),d(sum(v)),d(sum(x*x for x in v)))-rob(v)))
ck('sample/robust sigma',b<1e-9,f'max err {b:.1e}')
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
# 6 whole block
def brute(cols,sy,w,n):
    cen=[];o=[[nan]*8 for _ in range(n)]
    for c in range(5):
        st=[]
        for i in range(10):
            v=[cols[c][j][i] for j in range(n) if fin(cols[0][j][i]) and fin(cols[c][j][i])]; mm=sum(v)/len(v) if v else 0
            st.append((len(v),mm,math.sqrt(sum((x-mm)**2 for x in v)/len(v)) if v else 0))
        cen.append(st)
    for j in range(n):
        have=[i for i in range(10) if fin(cols[0][j][i])]
        if not have: continue
        u=[(cols[0][j][i]-cen[0][i][1])/(cen[0][i][2]*math.sqrt(cen[0][i][0]/(cen[0][i][0]-1))) for i in have if cen[0][i][0]>=3]
        o[j][0]=sum(u)/math.sqrt(len(u)); q=0;df=0
        for c in range(5):
            u=[(cols[c][j][i]-cen[c][i][1])/cen[c][i][2] for i in have if fin(cols[c][j][i]) and cen[c][i][0]>=3]
            if len(u)>1: mu=sum(u)/len(u); q+=sum((x-mu)**2 for x in u); df+=len(u)-1
            if c:
                u=[cols[c][j][i]-cen[c][i][1] for i in have if fin(cols[c][j][i]) and cen[c][i][0]>=2]
                if u: o[j][1+c]=sum(u)/math.sqrt(len(u))
        if df: o[j][1]=math.sqrt(q/df)
        o[j][6]=sy[j]
    for c in (2,3,4,5,6):
        v=[r[c] for r in o if fin(r[c])]; s=samp(v); mm=sum(v)/len(v) if c==6 else 0
        for r in o: r[c]=(r[c]-mm)/s if fin(r[c]) else nan
    for r,k in zip(o,refR(cols,sy,w,n)): r[7]=k
    return o
def run(cols,sy,n):
    f=(C.c_float*(50*n))(*[x for c in cols for r in c for x in r]); o=(d*(8*n))(); L.block(f,(C.c_float*n)(*sy),n,o); return [list(o[8*j:8*j+8]) for j in range(n)]
F=lambda x:C.c_float(x).value
mx=[0]*8; inv=[0]*8
for rep in range(24):
    n=R.choice((12,20,50,100,252)); w=[R.random() for _ in range(7)]; W(*w)
    off=[[R.uniform(-60,60) for _ in range(10)] for _ in range(5)]; scl=[[R.uniform(.6,2) for _ in range(10)] for _ in range(5)]
    z0=[[[R.gauss(0,1) for _ in range(10)] for _ in range(n)] for _ in range(5)]; miss=[[R.random()<.08 for _ in range(10)] for _ in range(n)]
    cols=[[[nan if miss[j][i] else F(off[c][i]+scl[c][i]*z0[c][j][i]) for i in range(10)] for j in range(n)] for c in range(5)]
    sy=[F(R.gauss(0,1)) for _ in range(n)]; g=run(cols,sy,n); r=brute(cols,sy,w,n)
    for a,b in zip(g,r):
        for c in range(8):
            if fin(a[c])!=fin(b[c]):
                if not(c==0 and not fin(b[c]) and a[c]==0): mx[c]=9
            elif fin(a[c]): mx[c]=max(mx[c],abs(a[c]-b[c]))
    # a constant per-node offset must not change anything
    c2=[[[F(x+(i-4)*32) for i,x in enumerate(row)] for row in c] for c in cols]; g2=run(c2,sy,n)
    for a,b in zip(g,g2):
        for c in range(8):
            if fin(a[c]): inv[c]=max(inv[c],abs(a[c]-b[c]))
nm='z_ctr dn mau ser disp byt sync key'.split(); tol=[1e-5,1e-5,1e-5,6e-4,1e-5,6e-4,5.1e-3,3e-3]
ck('center_block columns and R vs brute force',all(a<t for a,t in zip(mx,tol)),str({k:float(f'{v:.1e}') for k,v in zip(nm,mx)}))
ck('block: node offsets drop out',all(a<2.1*t+1e-5 for a,t in zip(inv,tol)),str({k:float(f'{v:.1e}') for k,v in zip(nm,inv)}))
# 6a R under chance and with a planted effect; an extreme item does not mask itself; k nodes missing stay fair
W(1,.5,1,1,1,1,1)
def noise(n,p=0): return [[[nan if p and R.random()<p else F(R.gauss(0,1)) for _ in range(10)] for _ in range(n)] for _ in range(5)]
ks=[]
for _ in range(60): ks+=[r[7] for r in run(noise(252),[F(R.gauss(0,1)) for _ in range(252)],252)]
m=sum(ks)/len(ks); s=samp(ks); ck('R of noise: mean 0, sigma 1, no ties',abs(m)<.03 and abs(s-1)<.04 and len(set(ks))>len(ks)*.999,f'mean {m:+.3f} sd {s:.3f} distinct {len(set(ks))}/{len(ks)}')
def planted(p,c=0):
    q=noise(100)
    for i in range(10): q[c][7][i]=F(p[i])
    for a in range(5):
        if a!=c:
            for i in range(10): q[a][7][i]=F(0)
    return run(q,[0. if j==7 else F(R.gauss(0,1)) for j in range(100)],100)[7][7]
av=lambda p,c=0: sum(planted(p,c) for _ in range(20))/20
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
