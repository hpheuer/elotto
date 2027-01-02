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
for f in 'sample_sigma sync_rstar window_sync q_null q_two_rstar q_one_wh'.split(): getattr(L,f).restype=d
L.q_two_rstar.argtypes=[d,C.c_int,C.c_float]
L.q_one_wh.argtypes=[d,C.c_float,C.c_float]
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
# 0 the z of a slave's reply: a number up to the end or a tag, finite, or none
def zp(s): z=d(); return z.value if L.z_parse(s,C.byref(z)) else None
L.z_parse.restype=C.c_bool
g=[zp(s) for s in (b'0.000000',b'-1.234567,wsig=1.01,mn=5',b'12',b'',b',wsig=1',b'nan',b'-nan,wsig=1',b'inf',b'1e999',b'1.2x',b'x')]
ck('z of a reply: numbers pass, everything else is no value',g==[0,-1.234567,12]+[None]*8,g)
# 0b an impossible Mau ends the session, names the node and voids its window
def mau(node,v,have=1): f=C.create_string_buffer(112); return L.mau_step(node,C.c_float(v),have,f),f.value.decode()
g=[mau(4,v)[0] for v in (0,-5.1,999,-999,float('nan'))]+[mau(4,1e6,0)[0]]; ck('Mau: plausible, missing or unused values pass',g==[210]*5+[209],g)
g=[mau(4,1.86e6),mau(4,-1000),mau(0,float('inf'))]; ck('Mau from 1000 on: abort, void window, node named',[x[0] for x in g]==[1000]*3 and '192.168.178.145' in g[0][1] and 'master' in g[2][1],g)
# 0c windows lost to the link: both kinds count, three in a row drop the node, the log line at most once a minute
def link(n,w,dt=1e6): w=w.split(); o=(C.c_int*(5+n))(); L.link_run(n,''.join(w).encode(),(d*len(w))(*[(j+1)*dt for j in range(len(w))]),len(w),o); return list(o)
g=[link(3,'zzz zmz zzz'),link(3,'zmz z-z zzz zmz zmz'),link(3,'zmz z-z zmz zmz'),link(3,'zmz zmz zfz zmz'),link(3,'mmm mmm mmm'),link(2,'mz zz mz zz mz',61e6)]
ck('link: losses per node, drop after three in a row, abort below two nodes',g==[[4,0,1,0,1,0,1,0],[4,1,3,0,1,0,4,0],[3,1,2,0,2,0,3,0],[4,0,3,0,1,0,3,0],[1,0,9,1,4,3,3,3],[3,0,3,0,3,3,0]],g)
g=[L.min_k(*a) for a in ((10,1023,0),(9,511,0),(2,3,0),(1,1,0),(10,7,0),(10,1023,0b1111111110),(10,1023,1023),(10,1023,3))]; ck('window: half of the active nodes, soft-down and dropped ones aside',g==[5,5,1,1,2,1,5,4],g)
# 0a soft-down check: trips in the scoring from 40 windows on, returns after four clean checks, scoring never quarantines
def soft(steps):
    L.soft_reset(10); o=[]
    for loud,n,p,*q in steps:      # q: windows node 3 lost, its mean, a sweep before
        i=(C.c_int*4)(); q=q+[0,0,0][len(q):]
        if q[2]: L.soft_sweep()
        m=L.soft_step((d*10)(*[1.]*3,loud,*[1.]*6),n,p,i,q[0],d(q[1])); o.append((m,*i))
    return o
g=soft([(2,49,0)]+[(1,49,0)]*4); ck('soft-down in the scoring: trip, back after 4 clean passes',[x[0] for x in g]==[8,8,8,8,0] and all(x[1]==0 and x[2]==1 and x[3]==0 for x in g),g)
g=soft([(2,12,0)]*4); ck('soft-down: bonus passes carry over to 40 windows',[(x[0],x[3]) for x in g]==[(0,12),(0,24),(0,36),(8,0)],g)
g=soft([(1.4,49,0),(2,19,1),(2,20,1),(1,20,1),(1,49,0),(2,49,0),(1,49,0),(1,49,0),(1,20,1),(1,49,0)])
ck('soft-down: pass block and scoring share the streak',[x[0] for x in g]==[0,0,8,8,8,8,8,8,8,0] and [x[1] for x in g]==[0,0,1]+[0]*7 and g[-1][2]==1,g)
g=soft([(2,49,0,10)]*2); ck('soft-down: a node short of windows is judged one pass later',[x[0] for x in g]==[0,8],g)
g=soft([(2,49,0,10),(2,12,0)]+[(2,12,0)]*3); ck('soft-down: never judged without its peers',[x[0] for x in g]==[0,0,0,0,8],g)
g=soft([(2,49,0)]*20); ck('soft-down: a camera that stays loud in the scoring is logged and origin-recorded once',g[-1][4]==1 and g[-1][2]==1,g[-1])
g=soft([(2,10,1)]*2+[(1,10,1)]*8); ck('soft-down: short pass blocks carry over to 20 windows, trip and clear after 4 checks',[(x[0],x[1],x[3]) for x in g[:4]]==[(0,0,10),(8,1,0),(8,0,10),(8,0,0)] and g[-1][0]==0,g)
g=soft([(2,25,1)]*20); ck('soft-down: a camera that stays loud in pass blocks is logged and origin-recorded once',g[-1][4]==1 and g[-1][2]==1,g[-1])
a=soft([(1,10,1),(1,10,1,0,4)]); g=soft([(1,10,1),(1,10,1,0,4,1),(1,10,1,0,4)]); ck('soft-down: an offset step at a sweep resets carried pass sums',a[-1][0]==8 and g[-1][0]==0 and g[-1][3]==0,(a,g))
# 0a0 review fixes: (1) completed pass check clears short nodes too (no stale carry into next pass); (2) final_pass judges ready nodes when <= half are ready
L.soft_reset(10); inf=(C.c_int*4)()
m1=L.soft_pass_counts((d*10)(1,1,1,4.0,1,1,1,1,1,1),(C.c_int*10)(21,21,21,19,21,21,21,21,21,21),0,inf)
i1=list(inf)
m2=L.soft_pass_counts((d*10)(1,1,1,1.0,1,1,1,1,1,1),(C.c_int*10)(21,21,21,21,21,21,21,21,21,21),1,inf)
i2=list(inf)
ck('soft-down: completed pass check clears short node so quiet next pass is not falsely quarantined',
   m1==0 and i1[1]==1 and i1[2]==0 and m2==0 and i2[0]==0 and i2[1]==1,(m1,i1,m2,i2))
L.soft_reset(4)
m_mid=L.soft_pass_counts((d*4)(1.0,3.5,1.0,1.0),(C.c_int*4)(21,21,19,19),0,inf); i_mid=list(inf)
L.soft_reset(4)
m_fin=L.soft_pass_counts((d*4)(1.0,3.5,1.0,1.0),(C.c_int*4)(21,21,19,19),1,inf); i_fin=list(inf)
ck('soft-down: <=half ready carries over mid-round, but final_pass judges ready peers instead of dropping',
   m_mid==0 and i_mid[1]==0 and m_fin==2 and i_fin[0]==1 and i_fin[1]==1,(m_mid,i_mid,m_fin,i_fin))
# loop_hist_copy: rejects overwritten ring slots on wraparound and cleared sessions
L.lh_reset()
for b in range(1500): L.lh_push(b+1, C.c_float(1.0 + b*0.001))
ts, sg = C.c_uint32(), C.c_float()
ok_old=L.lh_get(475,C.byref(ts),C.byref(sg))
ok_476=L.lh_get(476,C.byref(ts),C.byref(sg)); t476=ts.value
L.lh_push(1501, C.c_float(2.5))   # overwrites slot 1500%1024 == 476
ok_476_after=L.lh_get(476,C.byref(ts),C.byref(sg))
ok_1500=L.lh_get(1500,C.byref(ts),C.byref(sg)); t1500=ts.value
ck('loop_hist_copy: returns valid slot and rejects overwritten slot on ring wraparound',
   ok_old==0 and ok_476==1 and t476==477 and ok_476_after==0 and ok_1500==1 and t1500==1501,
   (ok_old,ok_476,t476,ok_476_after,ok_1500,t1500))
a=soft([(1,24,0),(1,24,0,0,4)]); g=soft([(1,24,0),(1,24,0,0,4,1),(1,24,0,0,4)]); ck('soft-down: an offset step at a sweep is no trip',a[-1][0]==8 and g[-1][0]==0 and g[-1][3]==0,(a,g))
# 0a1 scoring trip_record_score: top 3 within exact count, missing nodes (NAN), wraparound > 128, separate 6+6 quotas, e2e via soft_judge & sweep
L.sc_trip_reset()
for j in range(12): L.sc_trip_add(47,4,j+1,1,2,d(9.5 if j==0 else 0.1),1)     # older pass 4 (outside count=48)
for p in (5,6,7,8):
    for j in range(12):
        z=0.1
        if (p,j+1)==(7,9): z=-4.2
        elif (p,j+1)==(6,3): z=3.7
        elif (p,j+1)==(8,11): z=-3.1
        L.sc_trip_add(47,p,j+1,1,2,d(z),1)
out15=(C.c_int*15)()
rc=L.sc_trip_rec(47,8,1,2,48,d(0.0),d(1.56),out15)
got=[tuple(out15[5*k:5*k+5]) for k in range(3)]
# Fill the rest of the scoring quota (6 total): 7th scoring trip is refused, pass-block trips still get all 6 slots
sc_rcs=[rc]+[L.sc_trip_rec(47,8,1,2,48,d(0.0),d(1.56),out15) for _ in range(6)]
pass_rcs=[L.sc_trip_pass(b,b+1,2,d(4.0),d(0.0),d(1.6)) for b in range(7)]
ck('trip_record_score: top 3 within exact count, ignores older pass, separate 6+6 quotas',
   got==[(47,7,9,1,-4200),(47,6,3,1,3700),(47,8,11,1,-3100)] and sc_rcs==[113]*6+[0] and pass_rcs==[7,8,9,10,11,12,0],
   (got,sc_rcs,pass_rcs))
# Missing node (have=0 -> NAN): skipped so count=10 reaches back over 4 gaps to catch pass 1 num 5, while ignoring pass 1 num 1 (11th valid back)
L.sc_trip_reset()
L.sc_trip_add(10,1,1,0,2,d(9.9),1)          # 11th valid back -> must be excluded when count=10
L.sc_trip_add(10,1,5,0,2,d(-4.5),1)         # 10th valid back -> must be INCLUDED across 4 gaps
for j in range(4): L.sc_trip_add(10,2,j+1,0,2,d(8.8),0)   # have=0 -> NAN, must be skipped
for j in range(9): L.sc_trip_add(10,2,10+j,0,2,d(3.2 if j==2 else -2.7 if j==7 else 0.1),1)
rc_gap=L.sc_trip_rec(10,2,0,2,10,d(0.0),d(1.6),out15)
got_gap=[tuple(out15[5*k:5*k+5]) for k in range(3)]
ck('trip_record_score: missing node (NAN) skipped so count hits exact valid windows',
   rc_gap==103 and got_gap==[(10,1,5,0,-4500),(10,2,12,0,3200),(10,2,17,0,-2700)],(rc_gap,got_gap))
# Ring wraparound (> 128 windows) and count > SCORE_TRIP_CAP: overwritten early spike is gone, top 3 from surviving 128 returned
L.sc_trip_reset()
for i in range(170):
    z=9.9 if i==10 else (-5.1 if i==50 else (4.4 if i==129 else (-3.8 if i==169 else 0.1)))
    L.sc_trip_add(3,1+i//50,1+i%50,0,2,d(z),1)
rc_wrap=L.sc_trip_rec(6,4,0,2,200,d(0.0),d(1.6),out15)
got_wrap=[tuple(out15[5*k:5*k+5]) for k in range(3)]
ck('trip_record_score: ring wraparound (>128) and count > cap',
   rc_wrap==103 and got_wrap==[(3,2,1,0,-5100),(3,3,30,0,4400),(3,4,20,0,-3800)],(rc_wrap,got_wrap))
# End-to-end: softdown_add_score + archive_store_score -> softdown_check_score -> soft_judge -> real trip_record_score,
# !soft_down guard prevents a 2nd trip_hist entry while staying loud, and sweep() -> softdown_drop_score -> real archive_drop_score clears the ring
L.sc_trip_reset()
h_all=(C.c_uint8*10)(*([1]*10))
for p in (1,2):
    for j in range(50):
        zs=[1.0 if j%2 else -1.0 for _ in range(10)]
        zs[2]=(1.0 if j%2 else -1.0)*1.4
        if j==16: zs[2]=-5.5
        elif j==41: zs[2]=4.8
        elif j==4: zs[2]=-4.1
        L.sc_e2e_win(5,p,j+1,0,(d*10)(*zs),h_all)
    if p==1:
        tn1=L.sc_e2e_check(5,1,0,out15)
        got_e2e=[tuple(out15[5*k:5*k+5]) for k in range(3)]
    else:
        tn2=L.sc_e2e_check(5,2,0,out15)
L.sc_e2e_win(5,3,1,0,(d*10)(*([0.0]*10)),h_all)
len_before=L.sc_ring_len()
L.soft_sweep()
len_after=L.sc_ring_len()
rc_after=L.sc_trip_rec(5,3,0,2,10,d(0.0),d(1.6),out15)
ck('trip_record_score e2e: soft_judge records once (!soft_down guard) and sweep clears ring via softdown_drop_score',
   tn1==1 and tn2==1 and got_e2e==[(5,1,17,0,-5500),(5,1,42,0,4800),(5,1,5,0,-4100)] and len_before>0 and len_after==0 and rc_after==0,
   (tn1,tn2,got_e2e,len_before,len_after,rc_after))
# 0a2 session diagnostics against the definitions: spans of 50, cut by sweeps; matrix, sigma, v_eff, weighted drift
def diag(z,t,sw,seg): n=len(z); o=(d*61)(); L.diag((d*(10*n))(*[x for r in z for x in r]),(d*n)(*t),(C.c_uint8*n)(*sw),(C.c_int*n)(*seg),n,o); return list(o)
def diag_ref(z,t,sw,seg):
    sp=[]
    for j in range(len(z)):
        if j==0 or sw[j] or seg[j]!=seg[j-1] or len(sp[-1])==50: sp.append([])
        sp[-1].append(j)
    def cov(i,k):
        xx=yy=xy=0.; df=0
        for s in sp:
            q=[(z[j][i],z[j][k]) for j in s if fin(z[j][i]) and fin(z[j][k])]
            if len(q)<2: continue
            mx=sum(a for a,_ in q)/len(q); my=sum(b for _,b in q)/len(q); df+=len(q)-1
            xx+=sum((a-mx)**2 for a,_ in q); yy+=sum((b-my)**2 for _,b in q); xy+=sum((a-mx)*(b-my) for a,b in q)
        return xy/math.sqrt(xx*yy),math.sqrt(xx/df)
    sg=[cov(i,i)[1] for i in range(10)]; r=[cov(i,k)[0] for i in range(10) for k in range(i+1,10)]; it=iter(r)
    v=(sum(x*x for x in sg)+2*sum(next(it)*sg[i]*sg[k] for i in range(10) for k in range(i+1,10)))/10
    p=[]
    for s in sp:
        q=[z[j][0] for j in s if fin(z[j][0])]
        if len(q)>1: p.append((t[s[-1]]/3.6e6,sum(q)/len(q)/math.sqrt(seg[s[0]]/1000),len(q)*seg[s[0]]/1000))
    W=sum(w for *_,w in p); X=sum(w*x for x,_,w in p)/W; Y=sum(w*y for _,y,w in p)/W
    sxx=sum(w*(x-X)**2 for x,_,w in p); b=sum(w*(x-X)*(y-Y) for x,y,w in p)/sxx
    se=math.sqrt(sum(w*(y-Y-b*(x-X))**2 for x,y,w in p)/(len(p)-2)/sxx)
    return [len(p),b,b/se,v,p[0][1],p[-1][1],*sg,*r]
n=2030; t=[3000.*j for j in range(n)]; sw=[j in(0,37,38,700,1311) for j in range(n)]
z=[]
for j in range(n):
    c=R.gauss(0,1); u=[R.gauss(0,1) for _ in range(10)]; u[2]=.6*c+.8*u[2]; u[7]=.6*c+.8*u[7]; u[4]*=1.4
    u[0]+=j/500; u[5]+=j/500; z.append([nan if R.random()<.02 else x for x in u])
# a sweep closes the span at the time of the window before it, as the firmware's clock stands there
seg=[1000]*n; o=diag(z,t,sw,seg); w=diag_ref(z,t,sw,seg); iu=[(i,k) for i in range(10) for k in range(i+1,10)]; r=dict(zip(iu,o[16:]))
ck('session diagnostics vs brute force',max(abs(a-b)/max(1,abs(b)) for a,b in zip(o,w))<1e-8,f'{o[0]:.0f} spans')
ck('session diagnostics: shared noise found, common drift is no correlation',abs(r[2,7]-.36)<.07 and abs(r[0,5])<.07 and abs(o[10]-1.4)<.08 and o[2]>10 and abs(o[1]-2.4)<.2,f'r27 {r[2,7]:.3f} r05 {r[0,5]:.3f} drift {o[1]:.2f} z/h t {o[2]:.0f}')
# srun 1/10 of run, every camera with the same constant offset: 25 windows each in turn
seg=[(100,1000)[j//25%2] for j in range(n)]; z=[[R.gauss(0,1)+1.05*math.sqrt(seg[j]/1000) for _ in range(10)] for j in range(n)]
o=diag(z,t,[0]*n,seg); w=diag_ref(z,t,[0]*n,seg)
ck('session diagnostics, two window lengths: vs brute force, offset is neither correlation nor drift',max(abs(a-b)/max(1,abs(b)) for a,b in zip(o,w))<1e-8 and max(map(abs,o[16:]))*math.sqrt(n)<4 and abs(o[2])<3 and all(abs(x-1)<.07 for x in o[6:16]),f'max |r| {max(map(abs,o[16:])):.3f} drift t {o[2]:.1f} offset {o[4]:.2f} {o[5]:.2f}')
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
bad_mt=0
for eu in (False,True):
    nm=5 if eu else 6
    for fix in (0,*range(2 if eu else 3,nm+1)):
        mt=(nm-fix+1) if fix<nm else 0
        if eu and (mt==0 or 3<mt): mt=3
        for cap in range(1,20):
            p,q=sizes(eu,fix,cap); c=math.comb(p-fix,nm-fix)*(math.comb(q,2) if eu else 1)
            bad_mt+=(c>=2)!=(mt>0 and cap>=mt)
ck('mpasses>=2 min_two closed form matches unlimited_pool_sizes',bad_mt==0,f'{bad_mt} violations')
def W(*w): L.setw((d*7)(*w))
# 1 the key R from first principles: one window alone, null moments by enumeration of E[..]
SIDE=(0,-1,1,0,1)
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
g=[L.q_two_rstar(d(q),10,C.c_float(.5)) for q in (55,30,20,10,5,0)]
ck('R doc examples',all(abs(a-b)<.005 for a,b in zip(g,(2.79,1.83,1.29,.43,-.59,-14.56))),str([round(x,2) for x in g]))
def ref(u,sy,w):
    """dn mau ser disp byt sync key of one window u[5][10]"""
    have=[i for i in range(10) if fin(u[0][i])]; o=[nan]*7; lam=w[1]; cw=(w[0],w[2],w[3],w[4],w[5]); dev=df=r=w2=0
    for c in range(5):
        v=[u[c][i] for i in have if fin(u[c][i])]
        if not v: continue
        k=len(v); mu=math.fsum(v)/k; dev+=math.fsum((x-mu)**2 for x in v); df+=k-1
        if c: o[c]=math.fsum(v)/math.sqrt(k)
        if not cw[c]>0: continue
        a=[max(0,x*SIDE[c]) if SIDE[c] else x for x in v]
        Q=(1-lam)*sum(x*x for x in a)+lam*sum(a)**2
        if SIDE[c]==0: r+=cw[c]*L.q_two_rstar(d(Q),k,C.c_float(lam))
        else:
            m,s=[L.q_null(k,C.c_float(lam),1,q) for q in (0,1)]
            r+=cw[c]*L.q_one_wh(d(Q),C.c_float(m),C.c_float(s))
        w2+=cw[c]**2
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
ck('disp_u of noise has sigma 1 (Wilson-Hilferty)',b<.02 and abs(L.disp_u(1.0095,5595)-1.001)<.01 and math.isnan(L.disp_u(nan,5595)) and math.isnan(L.disp_u(-1.0,5595)),f'max err {b:.3f}')
# 6a R under chance and with a planted effect; k nodes missing stay fair, skew near 0
for p in (0,.3):
    ks=[r[6] for r in run(noise(15000,p),gs(15000))]
    m=sum(ks)/len(ks); s=samp(ks)
    sk=sum((x-m)**3 for x in ks)/len(ks)/(s**3)
    ck(f'R of noise, {p:.0%} missing: mean 0, sigma 1, low skew, no ties',abs(m)<.03 and abs(s-1)<.04 and abs(sk)<.15 and len(set(ks))>len(ks)*.99,f'mean {m:+.3f} sd {s:.3f} skew {sk:+.3f} distinct {len(set(ks))}/{len(ks)}')
# verify two-sided saddlepoint + one-sided Gamma WH eliminate skew for k=10, lam=0.5
qs2=[L.q_two_rstar(d(.5*sum(x*x for x in u)+.5*sum(u)**2),10,C.c_float(.5)) for u in [[R.gauss(0,1) for _ in range(10)] for _ in range(10000)]]
m2=sum(qs2)/len(qs2); s2=samp(qs2); sk2=sum((x-m2)**3 for x in qs2)/len(qs2)/(s2**3)
m1=L.q_null(10,C.c_float(.5),1,0); sd1=L.q_null(10,C.c_float(.5),1,1)
qs1=[L.q_one_wh(d(.5*sum(x*x for x in u)+.5*sum(u)**2),C.c_float(m1),C.c_float(sd1)) for u in [[max(0.,R.gauss(0,1)) for _ in range(10)] for _ in range(10000)]]
m1e=sum(qs1)/len(qs1); s1e=samp(qs1); sk1=sum((x-m1e)**3 for x in qs1)/len(qs1)/(s1e**3)
ck('Q normalization removes skew (two-sided r* & one-sided WH)',abs(m2)<.05 and abs(s2-1)<.04 and abs(sk2)<.10 and abs(m1e)<.05 and abs(s1e-1)<.04 and abs(sk1)<.10,f'2s: m={m2:+.3f} s={s2:.3f} sk={sk2:+.3f}; 1s: m={m1e:+.3f} s={s1e:.3f} sk={sk1:+.3f}')
# verify q_two_rstar is strictly monotone & continuous across Q = k1 (centre formula sign check)
bad_q=0; max_dq=0.0
for k in (1,2,3,5,10):
    for lam in (0.0,0.1,0.25,0.5,0.75,1.0):
        pr=None; k1=float(k)
        pts=sorted(set([round(max(1e-6,k1+0.002*i),6) for i in range(-100,101)]+[round(0.05*k1*i,6) for i in range(1,60)]))
        for x in pts:
            g=L.q_two_rstar(d(x),k,C.c_float(lam))
            if not fin(g): bad_q+=1
            elif pr is not None:
                if g<=pr: bad_q+=1
                if abs(x-k1)<0.05: max_dq=max(max_dq,g-pr)
            pr=g
ck('q_two_rstar strictly monotone and continuous at Q=k1',bad_q==0 and max_dq<0.05,f'{bad_q} violations, max step near k1={max_dq:.4f}')
# verify tiny positive weights do not underflow w2 to 0 in rank_window
u_tw=noise(1)
W(1e-25,0.5,1e-25,1e-25,1e-25,1e-25,1e-25); g_tw=run(u_tw,[F(0.7)])[0][6]
W(1.0,0.5,1.0,1.0,1.0,1.0,1.0); g_1w=run(u_tw,[F(0.7)])[0][6]
ck('rank_window tiny positive weights match unit weights',fin(g_tw) and abs(g_tw-g_1w)<1e-6,f'tiny={g_tw} unit={g_1w}')
# verify Ser non-cancelling WH transform formula: +4 at lag 1 and -4 at lag 2 give large +z, not 0
s2_ser = 4.0**2 + (-4.0)**2 + 0.0 + 0.0
z_ser_wh = ((s2_ser/4.0)**(1/3) - (1.0 - 2.0/36.0)) / math.sqrt(2.0/36.0)
ck('Ser quadratic WH does not cancel +4/-4 lags',z_ser_wh>4.0,f'z_ser_wh={z_ser_wh:.2f}')
def av(p,c=0):
    u=[[F(0)]*10 if j==0 else [nan]*10 for j in range(5)]; u[c]=[F(x) for x in p]
    cw=[0.,0.5,0.,0.,0.,0.,0.]; cw[(0,2,3,4,5)[c]]=1.; W(*cw)
    return run([u],[nan])[0][6]
x=math.sqrt(10); o=[av([2]*10),av([2*math.sqrt(2)]*5+[0]*5),av([2*math.sqrt(10/3)]*3+[0]*7),av([2*x]+[0]*9),av([2]*5+[-2]*5)]
ck('R: same strength, more agreeing nodes rank higher',all(a>b for a,b in zip(o,o[1:])),str([round(v,2) for v in o]))
o=[av([s]*10) for s in (0,1,2,4,8,30)]; ck('R: grows with the strength, no bound',all(a<b for a,b in zip(o,o[1:])),str([round(v,2) for v in o]))
ck('R: Mau only -, Ser only +, Disp both sides',av([-3]*10,1)>2>0>av([3]*10,1) and av([3]*10,2)>2>0>av([-3]*10,2) and av([3]*10,3)>2 and av([-3]*10,3)>2)
W(*[1]*7)
# 6b compaction: no row may disappear
n=1900; v=[F(R.gauss(0,1)) for _ in range(n)]
def compact(cap,used=0):
    h=(C.c_int16*2000)(); f=(C.c_int16*2000)(); a=C.c_int(); b=C.c_int()
    e=L.compact((C.c_float*n)(*v),n,cap,used,h,C.byref(a),f,C.byref(b)); return e,h[:a.value],f[:b.value]
e,h,f=compact(25000); top=sorted(sorted(range(n),key=lambda j:-v[j])[:1000])
ck('compaction: top 1000 held, the rest in the full table',not e and h==top and sorted(h+f)==list(range(n)))
ck('compaction: ends the session while one more still fits',compact(25000,25000-1000-900+1)[0]==1 and compact(25000,25000-1000-900)[0]==0)
def compact_q(quar,cap,used=0):
    h=(C.c_int16*2000)(); f=(C.c_int16*2000)(); a=C.c_int(); b=C.c_int()
    e=L.compact_q((C.c_float*n)(*v),(C.c_uint8*n)(*quar),n,cap,used,h,C.byref(a),f,C.byref(b)); return e,h[:a.value],f[:b.value]
q_half=[1 if i<1500 else 0 for i in range(n)]   # 1500 quarantined -> only w=400 held, needs NUM_RUNS-400=1600 free after pushing 1500
ck('compaction: quarantined rows reserve NUM_RUNS-w free slots',compact_q(q_half,25000,25000-1500-1600+1)[0]==1 and compact_q(q_half,25000,25000-1500-1600)[0]==0)
e,h,f=compact(0); ck('compaction: without a full table every row is held',not e and h==list(range(n)) and not f)
# 6c combination sums across Measuring passes: ΣR/√n ranking, void skip, quarantine rollback, mpasses=1 no-op
L.csum_reset(1); L.combo_round_begin(1, 5); L.csum_add(0, 1, d(3.0), d(1.0), 1)
ck('combo sums: mpasses=1 is a no-op (0 PSRAM)', L.combo_sum_count() == 0)
L.csum_reset(3); L.combo_round_begin(1, 4)
L.combo_pass_begin()
for i, (r, z, v) in enumerate([(2.0, 1.0, 1), (4.0, -1.0, 1), (1.0, 0.5, 1), (0.0, 0.0, 0)]):
    L.csum_add(i, i+1, d(r), d(z), v)
L.combo_pass_begin()   # pass 2: will be quarantined & rolled back!
for i in range(4): L.csum_add(i, i+1, d(99.0 if i==3 else -50.0), d(5.0), 1)
L.combo_pass_rollback()
L.combo_pass_begin()   # pass 3: valid
for i, (r, z, v) in enumerate([(3.0, 2.0, 1), (0.0, 0.0, 0), (5.0, 1.5, 1), (1.0, -0.5, 1)]):
    L.csum_add(i, i+1, d(r), d(z), v)
# Expected valid measurements:
# idx 1 (i=0): n=2, sumR=5.0, score=5/sqrt(2)=3.5355, sumZ=3.0, z=3/sqrt(2)=2.1213, maxR=3.0
# idx 2 (i=1): n=1, sumR=4.0, score=4.0,              sumZ=-1.0, z=-1.0,          maxR=4.0
# idx 3 (i=2): n=2, sumR=6.0, score=6/sqrt(2)=4.2426, sumZ=2.0, z=2/sqrt(2)=1.4142, maxR=5.0
# idx 4 (i=3): n=1, sumR=1.0, score=1.0,              sumZ=-0.5, z=-0.5,          maxR=1.0
def ctop(sb, lo=0):
    oi=(C.c_int*10)(); ov=(d*10)(); tot=C.c_int(); hld=C.c_int()
    n=L.csum_top_query(sb, lo, 10, oi, ov, C.byref(tot), C.byref(hld))
    return [(oi[j], round(ov[j], 4)) for j in range(n)], tot.value, hld.value
s_sc, t1, h1 = ctop(0)   # score = ΣR/√n: idx 3 (4.2426), idx 2 (4.0), idx 1 (3.5355), idx 4 (1.0)
s_sm, _, _   = ctop(1)   # sum   = ΣR:    idx 3 (6.0), idx 1 (5.0), idx 2 (4.0), idx 4 (1.0)
s_z, _, _    = ctop(2)   # z     = ΣZ/√n: idx 1 (2.1213), idx 3 (1.4142), idx 4 (-0.5), idx 2 (-1.0)
s_mx, _, _   = ctop(3)   # max   = maxR:  idx 3 (5.0), idx 2 (4.0), idx 1 (3.0), idx 4 (1.0)
s_lo, _, _   = ctop(0, 1) # lowest score first
ck('combo sums: sumR/sqrt(n), sumR, sumZ/sqrt(n), maxR, void skip & quarantine rollback',
   t1 == 4 and h1 == 4
   and [x[0] for x in s_sc] == [10003, 10002, 10001, 10004]
   and abs(s_sc[0][1] - 6/math.sqrt(2)) < 1e-3 and abs(s_sc[1][1] - 4.0) < 1e-3
   and [x[0] for x in s_sm] == [10003, 10001, 10002, 10004]
   and [x[0] for x in s_z]  == [10001, 10003, 10004, 10002]
   and [x[0] for x in s_mx] == [10003, 10002, 10001, 10004]
   and [x[0] for x in s_lo] == [10004, 10001, 10002, 10003],
   (s_sc, s_sm, s_z, s_mx))
# 6d closed-rounds Top-100 merge + open round + dropped rounds counter when archive fills
L.csum_reset(2); all_ref=[]
for rd in range(1, 5):
    L.combo_round_begin(rd, 50)
    for p in range(2):
        for i in range(50):
            rv=R.gauss(0,1); zv=R.gauss(0,1)
            L.csum_add(i, 1+(i%49), d(rv), d(zv), 1)
            if p==0: all_ref.append([rd*10000+i+1, rv, zv, rv])
            else:
                e=all_ref[-50+i]; e[1]+=rv; e[2]+=zv; e[3]=max(e[3], rv)
    if rd < 4: L.combo_round_close()   # rounds 1..3 closed, round 4 open!
s_sc2, t2, h2 = ctop(0)
want_sc = sorted(all_ref, key=lambda e: -e[1]/math.sqrt(2))[:10]
s_lo2, _, _ = ctop(0, 1)
want_lo = sorted(all_ref, key=lambda e: e[1]/math.sqrt(2))[:10]
ck('combo sums: closed-round Top-100 cache + open round matches brute force',
   t2 == 200 and h2 == 200
   and [x[0] for x in s_sc2] == [e[0] for e in want_sc]
   and [x[0] for x in s_lo2] == [e[0] for e in want_lo],
   (t2, h2, [x[0] for x in s_sc2[:3]], [e[0] for e in want_sc[:3]]))
L.csum_reset(2)
for rd in range(1, 53):   # 50 rounds x 1000 = 50000 (full), rounds 51..52 dropped
    L.combo_round_begin(rd, 1000)
    L.combo_round_close()
ck('combo sums: dropped rounds counted once 50000 cap reached',
   L.combo_sum_count() == 50000 and L.combo_sum_dropped() == 2,
   (L.combo_sum_count(), L.combo_sum_dropped()))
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
