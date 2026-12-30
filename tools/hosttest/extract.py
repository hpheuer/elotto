"""Cuts the functions under test out of main/*.c, unchanged, into one C file
that builds on the PC. A function that is renamed or removed there fails here."""
import os, re
MAIN = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'main')
S='\n'.join(open(os.path.join(MAIN, f), encoding='utf-8').read() for f in ('sensor.c','stats.c','pool.c','archive.c')); H=open(os.path.join(MAIN, 'sensor.h'), encoding='utf-8').read()
def fn(name):
    m=re.search(r'^(static )?[\w ]+[ \*]'+name+r'\([^;{]*\)\s*\{',S,re.M); e=S.index('\n}\n',m.start())+3 if '\n' in S[m.start():S.index('}',m.start())] else S.index('}\n',m.start())+2
    return S[m.start():e].replace('static ','EX ',1) if m.group(1) else 'EX '+S[m.start():e]
a=H.index('typedef struct {\n    int16_t    index;'); b=H.index('_Static_assert(sizeof(RunResult)',a)
rr=H[a:H.index('\n',b)+1]
out='''#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define _USE_MATH_DEFINES
#include <math.h>
#define EX __declspec(dllexport)
typedef uint16_t node_mask_t;
#define NUM_RUNS 2000
#define MAX_NODES 10
#define EL_SLOTS 10
#define AGREE_COLS 5
'''+''.join(re.findall(r'^#define POOL_(?:MAIN|EURO)_\d+ .*\n',H,re.M))+rr+'''
static struct { double k_z,lam,k_mau,k_ser,k_disp,k_byt,k_sync; } g_cfg; 
static struct { int runs_completed, compacted; RunResult results[NUM_RUNS]; } g_arch;
#define printf(...) ((void)0)
/* compaction: one chunk of full table, the heap and the lock of the PC */
#define PASS_KEEP_EXTREME 1000
#define UNLIM_RUNS_MAX 1000
#define WSIG_KEEP_N 100
#define FULL_CAP 25000
enum { SUM_KEY=-1, SUM_Z=100, SUM_DISP, SUM_NSD, SUM_SER, SUM_BYT, SUM_MAU, SUM_SYNC };
#define heap_caps_calloc(n,s,c) calloc(n,s)
#define heap_caps_malloc(n,c) malloc(n)
#define heap_caps_free free
#define archive_lock() ((void)0)
#define archive_unlock() ((void)0)
typedef struct { double a; uint16_t j; } KeyIdx;
static RunResult full_row[FULL_CAP]; static int s_full_cap,s_full_n;
#define FULL_ROW(i) full_row[i]
static double s_drop_sum,s_drop_sumsq; static int s_drop_n,s_drop_void,s_drop_excl;
'''
for n in ['soft_floor_keep','sample_sigma','rank_w01','rank_q_null','disp_u','rank_window','sync_rstar','window_sync','rank_key','result_ranked','keyidx_desc','item_crit','sort_val','rank_order','full_push','pass_compact','comb','unlimited_pool_sizes','nth_combination']: out+=fn(n)+'\n'
out+='''
#undef printf
EX void setw(const double *w){g_cfg.k_z=w[0];g_cfg.lam=w[1];g_cfg.k_mau=w[2];g_cfg.k_ser=w[3];g_cfg.k_disp=w[4];g_cfg.k_byt=w[5];g_cfg.k_sync=w[6];}
/* n windows, each on its own: u[n][5][10], sync[n]; NaN z = node absent. o[n][7] = dn mau ser disp byt sync key */
EX void windows(float *u,const float *sync,int n,double *o){
  for(int j=0;j<n;j++){ float (*w)[MAX_NODES]=(float (*)[MAX_NODES])(u+(size_t)j*50); RunResult r; memset(&r,0,sizeof r); node_mask_t m=0;
    for(int i=0;i<10;i++) if(isfinite(w[0][i])) m|=1u<<i;
    rank_window(w,m,sync[j],&r); double*q=o+7*j;
    q[0]=r.node_sd;q[1]=r.mau;q[2]=run_ser(&r);q[3]=r.disp;q[4]=run_byt(&r);q[5]=run_sync(&r);q[6]=rank_key(&r);}}
/* n rows, R = v; full table with room for cap rows, used rows taken.
 * held[]/full[] = the .index of the rows kept in results[] / copied to the table. */
EX double q_null(int k,float lam,int one,int want){float m,s;rank_q_null(k,lam,one!=0,&m,&s);return want?s:m;}
EX int compact(const float *v,int n,int cap,int used,int16_t *held,int *nh,int16_t *full,int *nf){
  memset(g_arch.results,0,sizeof g_arch.results);
  g_arch.runs_completed=n; s_full_cap=cap; s_full_n=used;
  for(int j=0;j<n;j++){RunResult*r=&g_arch.results[j]; r->index=(int16_t)j; r->k=10; r->key=v[j];}
  int end=pass_compact();
  *nh=g_arch.runs_completed; for(int j=0;j<*nh;j++) held[j]=g_arch.results[j].index;
  *nf=s_full_n-used; for(int j=0;j<*nf;j++) full[j]=full_row[used+j].index; return end; }
static uint64_t nx(uint64_t*s){uint64_t z=(*s+=0x9E3779B97F4A7C15ull);z=(z^(z>>30))*0xBF58476D1CE4E5B9ull;z=(z^(z>>27))*0x94D049BB133111EBull;return z^(z>>31);}
static double nrm(uint64_t*s){double u=((nx(s)>>11)+0.5)/9007199254740992.0,v=((nx(s)>>11)+0.5)/9007199254740992.0;return sqrt(-2*log(u))*cos(6.283185307179586*v);}
/* null: independent cameras, each slot against its window's mean as camera_win_slots() does, through window_sync(); sums for moments + tail counts */
EX void mc(uint64_t seed,int N,int nodes,int slots,double *o){ float sl[MAX_NODES][EL_SLOTS];
  static const double T[8]={-4,-3,-2,-1,1,2,3,4};
  for(int q=0;q<N;q++){ for(int i=0;i<10;i++)for(int t=0;t<10;t++) sl[i][t]=(i<nodes&&t<slots)?(float)nrm(&seed):NAN;
    for(int i=0;i<nodes;i++){double a=0;for(int t=0;t<slots;t++)a+=sl[i][t]/slots;for(int t=0;t<slots;t++)sl[i][t]-=(float)a;}
    double z=window_sync(sl,(node_mask_t)((1u<<nodes)-1)); if(!isfinite(z)){o[12]++;continue;}
    o[0]++;o[1]+=z;o[2]+=z*z;o[3]+=z*z*z; for(int k=0;k<8;k++) o[4+k]+= k<4? z<T[k] : z>T[k]; } }
'''
def write(path):
    with open(path, 'w', encoding='utf-8') as f: f.write(out)
