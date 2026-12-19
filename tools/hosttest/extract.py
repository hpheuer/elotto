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
#define NUM_RUNS 1400
#define MAX_NODES 10
#define EL_SLOTS 10
#define BSIG_MAX 8192
#define SPAN_ROBUST_MAX 64
#define AGREE_COLS 5
#define DN_Z_CAP 5.0
'''+''.join(re.findall(r'^#define POOL_(?:MAIN|EURO)_\d+ .*\n',H,re.M))+rr+'''
typedef struct { double s, ss; int n; } NodeAcc;
typedef struct { float sig_p; uint8_t frozen; } BlockRankSig;
static struct { double k_z,k_dn,k_mau,k_ser,k_disp,k_byt,k_sync; } g_cfg; static struct { int node_count; } g_net;
static struct { int runs_completed, compacted; RunResult results[NUM_RUNS]; } g_arch;
static NodeAcc s_nacc[MAX_NODES]; static int s_blocks_centred; static bool s_open_centred;
static BlockRankSig sb[BSIG_MAX], *s_bsig=sb;
static float A[6][NUM_RUNS*MAX_NODES];
static float *s_node_z=A[0],*s_node_mau=A[1],*s_node_ser=A[2],*s_node_disp=A[3],*s_node_byt=A[4],*s_item_sync=A[5];
#define printf(...) ((void)0)
/* compaction: one chunk of full table, the heap and the lock of the PC */
#define PASS_KEEP_EXTREME 1000
#define UNLIM_RUNS_MAX 400
#define WSIG_KEEP_N 100
#define FULL_CAP 25000
enum { SUM_KEY=-1, SUM_Z=100, SUM_DISP, SUM_NSD, SUM_SER, SUM_BYT, SUM_MAU, SUM_SYNC };
#define heap_caps_calloc(n,s,c) calloc(n,s)
#define heap_caps_malloc(n,c) malloc(n)
#define heap_caps_free free
#define archive_lock() ((void)0)
#define archive_unlock() ((void)0)
#define wsig_refresh(a,b) ((void)0)
typedef struct { double a; uint16_t j; } KeyIdx;
static RunResult full_row[FULL_CAP]; static float full_key[FULL_CAP]; static int s_full_cap,s_full_n;
#define FULL_ROW(i) full_row[i]
#define FULL_KEY(i) full_key[i]
static double s_drop_sum,s_drop_sumsq; static int s_drop_n,s_drop_void,s_drop_excl;
'''
for n in ['soft_floor_keep','rank_z','result_centred','dbl_cmp','sample_sigma','robust_sigma','node_span_col','node_span_agree','block_sig_compute','block_sig_of','zstar_w01','norm_quantile','dn_z','zstar_combine','zstar_of','sync_scale','sync_rstar','window_sync','rank_key','center_block','result_ranked','keyidx_desc','item_crit','ranked_key','sort_val','rank_order','node_z_move','full_push','pass_compact','comb','unlimited_pool_sizes','nth_combination']: out+=fn(n)+'\n'
out+='''
#undef printf
EX void setw(const double *w){g_cfg.k_z=w[0];g_cfg.k_dn=w[1];g_cfg.k_mau=w[2];g_cfg.k_ser=w[3];g_cfg.k_disp=w[4];g_cfg.k_byt=w[5];g_cfg.k_sync=w[6];}
/* one block: cols[5][n][10], sync[n]; NaN z = node absent. out[n][8] = z_ctr dn mau ser disp byt sync key */
EX void block(const float *cols,const float *sync,int n,double *o){
  memset(&g_arch.results,0,sizeof g_arch.results); memset(s_nacc,0,sizeof s_nacc); memset(sb,0,sizeof sb);
  g_net.node_count=10; g_arch.runs_completed=n; s_blocks_centred=0; s_open_centred=false;
  for(int c=0;c<5;c++) memcpy(A[c],cols+(size_t)c*n*10,sizeof(float)*n*10);
  memcpy(A[5],sync,sizeof(float)*n);
  for(int j=0;j<n;j++){RunResult*r=&g_arch.results[j];
    for(int i=0;i<10;i++){double v=A[0][j*10+i]; if(isfinite(v)){r->have_mask|=1u<<i;r->k++;s_nacc[i].s+=v;s_nacc[i].ss+=v*v;s_nacc[i].n++;}}}
  center_block(0,s_nacc); s_blocks_centred=1; block_sig_compute(0,true);
  for(int j=0;j<n;j++){RunResult*r=&g_arch.results[j]; double*q=o+8*j;
    q[0]=r->z_ctr;q[1]=r->node_sd;q[2]=r->mau;q[3]=run_ser(r);q[4]=r->disp;q[5]=run_byt(r);q[6]=run_sync(r);q[7]=rank_key(r);}}
/* n rows of one closed block, z = v; full table with room for cap rows, used rows taken.
 * held[]/full[] = the .index of the rows kept in results[] / copied to the table. */
EX int compact(const float *v,int n,int cap,int used,int16_t *held,int *nh,int16_t *full,int *nf){
  memset(g_arch.results,0,sizeof g_arch.results); memset(sb,0,sizeof sb);
  g_arch.runs_completed=n; s_blocks_centred=1; s_open_centred=false; s_full_cap=cap; s_full_n=used;
  for(int j=0;j<n;j++){RunResult*r=&g_arch.results[j]; r->index=(int16_t)j; r->k=10; r->z_ctr=v[j];}
  block_sig_compute(0,true); int end=pass_compact();
  *nh=g_arch.runs_completed; for(int j=0;j<*nh;j++) held[j]=g_arch.results[j].index;
  *nf=s_full_n-used; for(int j=0;j<*nf;j++) full[j]=full_row[used+j].index; return end; }
static uint64_t nx(uint64_t*s){uint64_t z=(*s+=0x9E3779B97F4A7C15ull);z=(z^(z>>30))*0xBF58476D1CE4E5B9ull;z=(z^(z>>27))*0x94D049BB133111EBull;return z^(z>>31);}
static double nrm(uint64_t*s){double u=((nx(s)>>11)+0.5)/9007199254740992.0,v=((nx(s)>>11)+0.5)/9007199254740992.0;return sqrt(-2*log(u))*cos(6.283185307179586*v);}
/* null: independent N(0,1) slots through window_sync(); sums for moments + tail counts */
EX void mc(uint64_t seed,int N,int nodes,int slots,double *o){ float sl[MAX_NODES][EL_SLOTS];
  static const double T[8]={-4,-3,-2,-1,1,2,3,4};
  for(int q=0;q<N;q++){ for(int i=0;i<10;i++)for(int t=0;t<10;t++) sl[i][t]=(i<nodes&&t<slots)?(float)nrm(&seed):NAN;
    double z=window_sync(sl,(node_mask_t)((1u<<nodes)-1)); if(!isfinite(z)){o[12]++;continue;}
    o[0]++;o[1]+=z;o[2]+=z*z;o[3]+=z*z*z; for(int k=0;k<8;k++) o[4+k]+= k<4? z<T[k] : z>T[k]; } }
'''
def write(path):
    with open(path, 'w', encoding='utf-8') as f: f.write(out)
