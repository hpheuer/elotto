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
for f in 'sample_sigma robust_sigma norm_quantile dn_z zstar_combine zstar_of sync_rstar window_sync'.split(): getattr(L,f).restype=d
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
# 1 quantile
e=max(abs(L.norm_quantile(d(p))-N.inv_cdf(p))/max(1e-3,abs(N.inv_cdf(p))) for p in [10**-k for k in range(1,12)]+[1-10**-k for k in range(1,9)]+[R.random() for _ in range(20000)])
ck('norm_quantile vs AS241',e<5e-9,f'max rel err {e:.1e}')
# 2 dn_z, exact chi2 tails in 60 digits
getcontext().prec=60; PI=D('3.14159265358979323846264338327950288419716939937510582097494')
def Q(df,x):
    h=D(x)/2; ex=(-h).exp()
    if df%2==0:
        t=s=D(1)
        for k in range(1,df//2): t*=h/k; s+=t
        return ex*s
    r=h.sqrt(); t=s=r; k=0
    while abs(t)>D(10)**-55: k+=1; t*=-h/k; s+=t/(2*k+1)
    q=1-2*s/PI.sqrt(); t=r/(PI.sqrt()/2)
    for k in range(1,(df+1)//2): q+=ex*t; t*=h/(D(k)+D(1)/2)
    return q
w=0;n=0;at=None
for df in (1,2,3,4,5,8,9,18,27,36,44,45):
    for _ in range(150):
        s=R.uniform(.02,2.6); x=D(df)*D(s)*D(s)
        if x>60+3*df: continue
        q=Q(df,x); p=1-q; ref=9 if p<D('1e-300') else -N.inv_cdf(float(p)) if p<D('.5') else N.inv_cdf(float(q)) if q>0 else -9
        ref=max(-5,min(5,ref)); g=L.dn_z(d(s),df); n+=1
        if abs(g-ref)>w: w=abs(g-ref); at=(df,s,g,ref)
ck('dn_z vs exact chi2',w<1e-6,f'{n} points, max abs err {w:.1e} at {at}')
ck('dn_z doc: df45 0.8 -> +1.9',abs(L.dn_z(d(.8),45)-1.9)<.05,f'{L.dn_z(d(.8),45):.3f}')
ck('dn_z edges',L.dn_z(d(0),45)==5 and L.dn_z(d(9),45)==-5 and math.isnan(L.dn_z(d(nan),45)) and math.isnan(L.dn_z(d(1),0)))
# 3 zstar
def W(*w): L.setw((d*7)(*w))
def z(*v): return L.zstar_combine(*[d(x) for x in v])
def py(w,v):
    s=0
    for c in range(7):
        if not fin(v[c]): continue
        x=v[c]
        if c==2: x=min(0,x)
        if c in(4,5): x=max(0,x)
        s+=(w[c]*x)**2*(math.copysign(1,x) if c in(1,6) else 1)
    return math.sqrt(max(0,s))
W(*[1]*7); n0=nan
ck('zstar doc examples',all(abs(a-b)<1e-9 for a,b in [(z(0,n0,-4,n0,n0,n0,n0),4),(z(.3,n0,-4,n0,n0,n0,n0),math.sqrt(16.09)),(z(0,-3,-4,0,0,0,0),math.sqrt(7)),(z(0,-5,-4,0,0,0,0),0),(z(0,0,3,0,0,0,0),0),(z(0,0,0,0,-3,-3,0),0),(z(0,0,0,-3,0,0,0),3)]))
b=0
for _ in range(50000):
    w=[R.choice((0,R.random(),1)) for _ in range(7)]; v=[nan if R.random()<.1 else R.gauss(0,3) for _ in range(7)]; W(*w); b=max(b,abs(z(*v)-py(w,v)))
ck('zstar_combine vs formula',b<1e-9,f'max err {b:.1e}')
W(1,0,0,0,0,0,0); ck('zstar_of no sigma -> 0',L.zstar_of(d(9),d(0),d(1),45,*[d(0)]*5)==0)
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
    g=L.window_sync((C.c_float*100)(*[x for r in sl for x in r]),C.c_uint16(mk)); r=rs(c,ms) if ms else nan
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
    sz=samp([r[0] for r in o if fin(r[0])])
    for j,r in enumerate(o):
        k=sum(fin(x) for x in cols[0][j])
        if k: r[7]=py(w,[r[0]/sz,L.dn_z(d(r[1]),5*(k-1)) if k>1 else nan]+r[2:7])
    return o
def run(cols,sy,n):
    f=(C.c_float*(50*n))(*[x for c in cols for r in c for x in r]); o=(d*(8*n))(); L.block(f,(C.c_float*n)(*sy),n,o); return [list(o[8*j:8*j+8]) for j in range(n)]
F=lambda x:C.c_float(x).value
mx=[0]*8; inv=[0]*8; ks=0; worst=(0,); q2=0
for rep in range(60):
    n=R.choice((20,100,252,400)); w=[R.random() for _ in range(7)]; W(*w)
    off=[[R.uniform(-60,60) for _ in range(10)] for _ in range(5)]; scl=[[R.uniform(.6,2) for _ in range(10)] for _ in range(5)]
    z0=[[[R.gauss(0,1) for _ in range(10)] for _ in range(n)] for _ in range(5)]; miss=[[R.random()<.08 for _ in range(10)] for _ in range(n)]
    cols=[[[nan if miss[j][i] else F(off[c][i]+scl[c][i]*z0[c][j][i]) for i in range(10)] for j in range(n)] for c in range(5)]
    sy=[F(R.gauss(0,1)) for _ in range(n)]; g=run(cols,sy,n); r=brute(cols,sy,w,n)
    for a,b in zip(g,r):
        for c in range(8):
            if fin(a[c])!=fin(b[c]):
                if not(c in(0,7) and not fin(b[c]) and a[c]==0): mx[c]=9
            elif fin(a[c]): mx[c]=max(mx[c],abs(a[c]-b[c]))
    # the key rebuilt from the STORED (rounded) columns: separates rounding from arithmetic
    sz=samp([a[0] for j,a in enumerate(g) if any(map(fin,cols[0][j]))])
    for j,(a,b) in enumerate(zip(g,r)):
        k=sum(fin(x) for x in cols[0][j])
        if not k: continue
        e=py(w,[a[0]/sz,L.dn_z(d(a[1]),5*(k-1)) if k>1 else nan]+a[2:7])
        ks=max(ks,abs(e*e-a[7]**2)); q2=max(q2,abs(a[7]**2-b[7]**2)); worst=max(worst,(abs(a[7]-b[7]),a[7],b[7]))
    # a constant per-node offset must not change anything
    c2=[[[F(x+(i-4)*32) for i,x in enumerate(row)] for row in c] for c in cols]; g2=run(c2,sy,n)
    for a,b in zip(g,g2):
        for c in range(8):
            if fin(a[c]): inv[c]=max(inv[c],abs(a[c]-b[c]))
nm='z_ctr dn mau ser disp byt sync key'.split(); tol=[1e-5,1e-5,1e-5,6e-4,1e-5,6e-4,5.1e-3]; print('     key: worst |diff|, firmware, exact =',worst,' max |diff of Z*^2| =',round(q2,4))
ck('rank_key from its stored columns',ks<1e-5,f'max err of Z*^2 {ks:.1e}')
ck('rank_key vs brute force',q2<.05,f'max err of Z*^2 {q2:.1e}')
ck('center_block columns vs brute force',all(a<t for a,t in zip(mx,tol)),str({k:float(f'{v:.1e}') for k,v in zip(nm,mx)}))
ck('block: node offsets drop out',all(a<2.1*t+1e-5 for a,t in zip(inv,tol)),str({k:float(f'{v:.1e}') for k,v in zip(nm,inv)}))
# 6b compaction: no row may disappear
W(1,0,0,0,0,0,0); n=1300; v=[F(R.gauss(0,1)) for _ in range(n)]
def compact(cap,used=0):
    h=(C.c_int16*1400)(); f=(C.c_int16*1400)(); a=C.c_int(); b=C.c_int()
    e=L.compact((C.c_float*n)(*v),n,cap,used,h,C.byref(a),f,C.byref(b)); return e,h[:a.value],f[:b.value]
e,h,f=compact(25000); top=sorted(sorted(range(n),key=lambda j:-abs(v[j]))[:1000])
ck('compaction: top 1000 held, the rest in the full table',not e and h==top and sorted(h+f)==list(range(n)))
ck('compaction: ends the session while one more still fits',compact(25000,25000-700+1)[0]==1 and compact(25000,25000-700)[0]==0)
e,h,f=compact(0); ck('compaction: without a full table every row is held',not e and h==list(range(n)) and not f)
# 7 null of Sync, independent cameras
def job(a): o=(d*13)(); L.mc(C.c_uint64(a[0]),a[1],a[2],a[3],o); return list(o)
cfg=[(10,10),(9,10),(5,10),(2,10),(10,3),(3,1),(2,1)]; per=50000; parts=8
with ThreadPoolExecutor(6) as ex:
    res=list(ex.map(job,[(1000*a+b+1,per,k,s) for a,(k,s) in enumerate(cfg) for b in range(parts)]))
print('Sync null: nodes x slots | mean sd skew | P(z<-3) P(z<-2) P(z>2) P(z>3) relative to N(0,1)')
for a,(k,s) in enumerate(cfg):
    o=[sum(x) for x in zip(*res[a*parts:(a+1)*parts])]; n=o[0]; m=o[1]/n; v=o[2]/n-m*m; sk=(o[3]/n-3*m*o[2]/n+2*m**3)/v**1.5
    t=[o[4+i]/n/N.cdf(-abs(x)) for i,x in enumerate((-4,-3,-2,-1,1,2,3,4))]
    print(f'  {k:2}x{s:<2} {m:+.3f} {math.sqrt(v):.3f} {sk:+.3f} | {t[1]:.2f} {t[2]:.2f} {t[5]:.2f} {t[6]:.2f}  nan={o[12]:.0f}')
    if (k,s)==(10,10): ck('Sync null 10x10 is N(0,1)',abs(m)<.01 and abs(v-1)<.02 and abs(sk)<.03 and all(abs(t[i]-1)<.15 for i in(1,2,5,6)))
params.check(ck,_clang,_dir)
print('FAILED' if fail else 'ALL PASSED',fail); sys.exit(fail>0)
