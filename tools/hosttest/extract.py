"""Cuts the functions under test out of main/*.c, unchanged, into one C file
that builds on the PC. A function that is renamed or removed there fails here."""
import os, re
MAIN = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'main')
S='\n'.join(open(os.path.join(MAIN, f), encoding='utf-8').read() for f in ('sensor.c','diag.c','softdown.c','stats.c','pool.c','archive.c','nodes.c')); H='\n'.join(open(os.path.join(MAIN, f), encoding='utf-8').read() for f in ('sensor.h','diag.h','softdown.h','archive.h'))
def fn(name):
    m=re.search(r'^(static )?[\w ]+[ \*]'+name+r'\([^;{]*\)\s*\{',S,re.M); e=S.index('\n}\n',m.start())+3 if '\n' in S[m.start():S.index('}',m.start())] else S.index('}\n',m.start())+2
    return S[m.start():e].replace('static ','EX ',1) if m.group(1) else 'EX '+S[m.start():e]
a=H.index('typedef struct {\n    int16_t    index;'); b=H.index('_Static_assert(sizeof(RunResult)',a)
rr=H[a:H.index('\n',b)+1]
ta=H.index('typedef struct {\n    uint16_t round, index;'); tb=H.index('} TripRec;',ta)
tr=H[ta:H.index('\n',tb)+1]
sa=S.index('#define SCORE_TRIP_CAP'); sb=S.index('static int           s_score_n;',sa)
sw_decl=S[sa:S.index('\n',sb)+1]
ca=H.index('#define COMBOSUM_MAX'); cb=H.index('_Static_assert(sizeof(ComboSum)',ca)
cs_hdr=H[ca:H.index('\n',cb)+1]
csa=S.index('#define COMBOSUM_CHUNK'); csb=S.index('static ComboWork *s_csum_base;',csa)
cs_decl=S[csa:S.index('\n',csb)+1]
la=H.index('#define LOOP_HIST'); lb=H.index('} LoopStat;',la)
lh_hdr=H[la:H.index('\n',lb)+1]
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
'''+''.join(re.findall(r'^#define (?:DIAG_SPAN_N|DRIFT_MIN_SPANS|MAU_MAX|NODE_MISS_LIMIT) .*\n',H+S,re.M))+''.join(re.findall(r'^#define NODE_(?:SOFT|MEAN)_\w+ .*\n',H,re.M))+''.join(re.findall(r'^#define POOL_(?:MAIN|EURO)_\d+ .*\n',H,re.M))+rr+tr+sw_decl+cs_hdr+cs_decl+lh_hdr+'''
static struct { double k_z,lam,k_mau,k_ser,k_disp,k_byt,k_sync; int meas_passes; } g_cfg; 
static struct { int runs_completed, compacted, trip_n; RunResult results[NUM_RUNS]; TripRec trip_hist[TRIPX_MAX]; } g_arch;
static struct { int loop_hist_n; LoopStat *loop_hist; } g_blocks;
static int s_loop_mux;
#define portENTER_CRITICAL(m) ((void)(m))
#define portEXIT_CRITICAL(m) ((void)(m))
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
/* soft-down: the nodes, and what a check calls besides */
typedef struct { bool ok; uint8_t soft_down; uint32_t lost; char ip[16]; double sigma,z_mean; uint32_t z_n; } NodeStatusT;
static struct { NodeStatusT nodes[MAX_NODES]; int node_count,node_ok; uint32_t net_lost,net_missed; } g_net;
static struct { int round, round_base, scoring_pass, scoring_euro; bool cal_did_sweep; } g_run;
static float *s_node_z;
static node_mask_t s_blk_contrib; static uint8_t s_soft_clean[MAX_NODES]; static int n_trip_rec;
typedef struct { double s,ss; int n; } NodeSum;
static NodeSum s_score_nsum[MAX_NODES], s_blk_nsum[MAX_NODES], s_pass_nsum[MAX_NODES];
static int s_pass_first_blk = -1, s_pass_base_slot = 0;
typedef struct { double znode[MAX_NODES]; bool have[MAX_NODES]; int k; node_mask_t mask; double z; float u[AGREE_COLS][MAX_NODES]; } WindowMeas;
static struct { char fault[112]; bool abort_requested; } g_ctl;
typedef NodeStatusT NodeStatus;
static struct { double v_eff,drift_slope,drift_t,off_first,off_last,pair_r_max,pair_r[MAX_NODES][MAX_NODES]; int drift_spans,pair_r_i,pair_r_j,pair_n,pair_count; } g_diag;
static int64_t s_now_ms; static int64_t elapsed_ms_now(void){return s_now_ms;}
static bool s_swept; static bool calibrate_all(const char*w){(void)w;return s_swept;}
static int n_evlog;
#define evlog(...) (n_evlog++)
/* the link: what link_account() reads */
#define EL_VOID_MISSED "V:command missed"
#define LINK_LOG_MS 60000
static struct { bool replied; int miss_streak; char reply[32]; } s_link[MAX_NODES-1]; static int s_nslaves; static int64_t s_loss_log_us,s_us; static int s_loss_quiet;
static int64_t esp_timer_get_time(void){return s_us;}
#define note_first_drop(k) ((void)(k))
#define ref_check(w) ((void)(w))
#define calibrate_shorten(w) ((void)0)
static double s_drop_sum,s_drop_sumsq; static int s_drop_n,s_drop_void,s_drop_excl;
'''
m=re.search(r'^typedef struct \{[^}]*\} SoftVerdict;\n',H,re.M); verdict=m.group(0)
for x in (r'typedef struct \{[^}]*\} PairAcc;', r'static PairAcc s_pair.*', r'static int +s_span_n.*', r'static int64_t s_span_ms.*', r'static int +s_span_nseg.*', r'static int +s_ref_nseg.*', r'static struct \{[^}]*\} s_drift;'): verdict+=re.search('^'+x+r'\n',S,re.M).group(0)
out+=verdict
for n in ['archive_store_score','archive_drop_score','combo_ensure_cap','combo_crit','combo_top_offer','combo_round_close','combo_round_begin','combo_pass_begin','combo_item_add','combo_pass_rollback','combo_sum_top','combo_sum_count','combo_sum_dropped','combo_sum_rows','trip_offer','trip_count_kind','trip_commit','trip_hist_copy','trip_record_range','trip_record_score']: out+=fn(n)+'\n'
out+='#define trip_record_range(f,l,b,i,m,s) (n_trip_rec++, (trip_record_range)(f,l,b,i,m,s))\n#define trip_record_score(i,c,m,s) (n_trip_rec++, (trip_record_score)(i,c,m,s))\n'
for n in ['z_parse','mau_check','window_min_k','link_account','soft_floor_keep','node_sum_add','node_sum_sigma','soft_judge','softdown_add_score','softdown_check_score','softdown_drop_score','softdown_drop_pass','softdown_pass_start','softdown_block_stats','softdown_close_block','loop_hist_copy','compute_v_eff','pairs_commit_span','publish_pair_stats','drift_add','diag_close_span','diag_add_window','sweep','sample_sigma','rank_w01','rank_q_null','q_two_rstar','q_one_wh','disp_u','rank_window','sync_rstar','window_sync','rank_key','result_ranked','keyidx_desc','item_crit','sort_val','rank_order','full_push','pass_compact','comb','unlimited_pool_sizes','nth_combination']: out+=fn(n)+'\n'
out+='#undef trip_record_range\n#undef trip_record_score\n'
out+='''
#undef printf
/* soft-down: sd[i] over n windows (exact mean 0 and σ sd), then one check. pass = 1: as block 0. Returns the soft mask;
 * info: quarantine, trip origins, windows of node 0 left over */
EX void soft_reset(int nodes){memset(&g_net,0,sizeof g_net);g_net.node_count=nodes;for(int i=0;i<nodes;i++)g_net.nodes[i].ok=true;
  memset(s_soft_clean,0,sizeof s_soft_clean);memset(s_score_nsum,0,sizeof s_score_nsum);memset(s_blk_nsum,0,sizeof s_blk_nsum);
  softdown_drop_pass();s_score_win=NULL;s_node_z=NULL;archive_drop_score();g_arch.trip_n=0;n_trip_rec=n_evlog=0;}
/* one window of 10 nodes with Mau v on `node`; returns abort, k and the fault */
EX int mau_step(int node,float v,int have,char *fault){WindowMeas w;memset(&w,0,sizeof w);memset(&g_ctl,0,sizeof g_ctl);soft_reset(10);strcpy(g_net.nodes[4].ip,"192.168.178.145");w.k=10;w.mask=1023;
  for(int i=0;i<10;i++)w.have[i]=i!=node||have;w.u[1][node]=v;w.u[1][9]=NAN;mau_check(&w);strcpy(fault,g_ctl.fault);int h=0;for(int i=0;i<10;i++)h+=w.have[i];return g_ctl.abort_requested*1000+w.k*20+h;}
/* fewest nodes of a window: bit masks of the ok and the soft-down nodes */
EX int min_k(int nodes,int ok,int soft){soft_reset(nodes);for(int i=0;i<nodes;i++){g_net.nodes[i].ok=ok>>i&1;g_net.nodes[i].soft_down=soft>>i&1;}return window_min_k();}
/* windows of the link at us[j], one letter per slave: z reply, m missed, f flush void, - silent. o = node_ok lost missed abort loglines, lost of each slave */
EX void link_run(int slaves,const char *w,const double *us,int n,int *o){soft_reset(slaves+1);memset(s_link,0,sizeof s_link);memset(&g_ctl,0,sizeof g_ctl);s_loss_log_us=s_loss_quiet=0;s_nslaves=slaves;g_net.node_ok=slaves+1;
  for(int j=0;j<n;j++){s_us=(int64_t)us[j];for(int k=0;k<slaves;k++){char c=w[j*slaves+k];s_link[k].replied=c!='-';strcpy(s_link[k].reply,c=='m'?EL_VOID_MISSED:c=='f'?"V:ring flush timeout":"Z:0.1");}link_account();}
  *o++=g_net.node_ok;*o++=g_net.net_lost;*o++=g_net.net_missed;*o++=g_ctl.abort_requested;*o++=n_evlog;for(int k=0;k<slaves;k++)*o++=g_net.nodes[k+1].lost;}
EX void soft_sweep(void){s_swept=true;sweep("x");}
/* scoring trip origins: feed scoring windows (round, pass, num, euro, z[node]) then record a trip;
 * returns trip_n and writes out[3*5] = (round, spass, index, is_euro, z*1000) for the top 3 items of trip 0. */
static ScoreTripWin s_sc_buf[SCORE_TRIP_CAP];
static float s_nz_buf[NUM_RUNS * MAX_NODES];
EX void sc_trip_reset(void){soft_reset(10);s_score_win=s_sc_buf;s_node_z=s_nz_buf;archive_drop_score();g_arch.trip_n=0;g_arch.runs_completed=0;g_run.round_base=0;memset(g_arch.trip_hist,0,sizeof g_arch.trip_hist);}
EX void sc_trip_add(int round,int pass,int num,int euro,int node,double z,int have){
  RunResult r; WindowMeas w; memset(&r,0,sizeof r); memset(&w,0,sizeof w);
  r.round=(uint16_t)round; r.index=(int16_t)num; if(euro) r.euro[0]=(uint8_t)num; else r.nums[0]=(uint8_t)num;
  w.have[node]=have!=0; w.znode[node]=z; archive_store_score(&r,&w,(uint16_t)pass);}
/* End-to-end scoring window: feeds BOTH softdown_add_score and archive_store_score (all 10 nodes). */
EX void sc_e2e_win(int round,int pass,int num,int euro,const double *z,const uint8_t *have){
  RunResult r; WindowMeas w; memset(&r,0,sizeof r); memset(&w,0,sizeof w);
  r.round=(uint16_t)round; r.index=(int16_t)num; if(euro) r.euro[0]=(uint8_t)num; else r.nums[0]=(uint8_t)num;
  for(int i=0;i<10;i++){w.have[i]=have[i]!=0; w.znode[i]=z[i];}
  softdown_add_score(&w); archive_store_score(&r,&w,(uint16_t)pass);}
EX int sc_e2e_check(int round,int spass,int euro,int *out){
  g_run.round=round; g_run.scoring_pass=spass; g_run.scoring_euro=euro;
  softdown_check_score();
  if(g_arch.trip_n>0){TripRec *t=&g_arch.trip_hist[g_arch.trip_n-1];
    for(int k=0;k<TRIPX_TOP_N;k++){int *p=out+5*k;
      if(k<t->n){p[0]=t->it[k].round;p[1]=t->it[k].spass;p[2]=t->it[k].index;p[3]=t->it[k].euro[0]?1:0;p[4]=(int)lround(t->it[k].z*1000.0);}
      else p[0]=p[1]=p[2]=p[3]=p[4]=0;}}
  return g_arch.trip_n;}
EX int sc_ring_len(void){return s_score_n;}
EX int sc_trip_pass(int block_idx,int round,int node,double z,double mean,double sigma){
  int prev=g_arch.trip_n, slot=g_arch.runs_completed++;
  memset(&g_arch.results[slot],0,sizeof(RunResult));
  g_arch.results[slot].block=(uint16_t)block_idx; g_arch.results[slot].round=(uint16_t)round; g_arch.results[slot].index=1;
  for(int i=0;i<MAX_NODES;i++) s_node_z[(size_t)slot*MAX_NODES+i]=NAN;
  s_node_z[(size_t)slot*MAX_NODES+node]=(float)z;
  trip_record_range(block_idx,block_idx,g_run.round_base,node,mean,sigma);
  return g_arch.trip_n>prev?g_arch.trip_n:0;}
EX int sc_trip_rec(int round,int spass,int euro,int node,int count,double mean,double sigma,int *out){
  int prev=g_arch.trip_n;
  g_run.round=round; g_run.scoring_pass=spass; g_run.scoring_euro=euro;
  trip_record_score(node,count,mean,sigma);
  if(g_arch.trip_n<=prev) return 0;
  TripRec *t=&g_arch.trip_hist[g_arch.trip_n-1];
  for(int k=0;k<TRIPX_TOP_N;k++){int *p=out+5*k;
    if(k<t->n){p[0]=t->it[k].round;p[1]=t->it[k].spass;p[2]=t->it[k].index;p[3]=t->it[k].euro[0]?1:0;p[4]=(int)lround(t->it[k].z*1000.0);}
    else p[0]=p[1]=p[2]=p[3]=p[4]=0;}
  return t->n + (t->block==0?100:0) + (t->euro?10:0);}
EX int soft_step(const double *sd,int n,int pass,int *info,int short3,double mean3){info[0]=0;
  for(int i=0;i<g_net.node_count;i++){NodeSum*q=pass?&s_pass_nsum[i]:&s_score_nsum[i];int c=i==3?n-short3:n;double m=i==3?mean3:0;q->n+=c;q->s+=m*c;q->ss+=(sd[i]*sd[i]+m*m)*c;}
  if(pass){for(int i=0;i<g_net.node_count;i++)if(!g_net.nodes[i].soft_down)s_blk_contrib|=(node_mask_t)(1u<<i);}
  if(pass) info[0]=softdown_close_block(0, pass==2).quarantine; else softdown_check_score();
  info[1]=n_trip_rec;info[2]=pass?s_pass_nsum[0].n:s_score_nsum[0].n;info[3]=n_evlog;int m=0;for(int i=0;i<g_net.node_count;i++)m|=(g_net.nodes[i].soft_down?1:0)<<i;return m;}
EX int soft_pass_counts(const double *sd,const int *cnt,int final_pass,int *info){
  for(int i=0;i<g_net.node_count;i++){int c=cnt[i];s_pass_nsum[i].n+=c;s_pass_nsum[i].ss+=sd[i]*sd[i]*c;if(c>0&&!g_net.nodes[i].soft_down)s_blk_contrib|=(node_mask_t)(1u<<i);}
  SoftVerdict v=softdown_close_block(0, final_pass!=0);
  info[0]=v.quarantine; info[1]=v.checked; info[2]=s_pass_nsum[3].n; info[3]=n_trip_rec;
  int m=0;for(int i=0;i<g_net.node_count;i++)m|=(g_net.nodes[i].soft_down?1:0)<<i;return m;}
static LoopStat s_lh_buf[LOOP_HIST];
EX void lh_reset(void){g_blocks.loop_hist=s_lh_buf;g_blocks.loop_hist_n=0;memset(s_lh_buf,0,sizeof s_lh_buf);}
EX void lh_push(uint32_t t_s,float sigma){int s=g_blocks.loop_hist_n;memset(&s_lh_buf[s%LOOP_HIST],0,sizeof(LoopStat));s_lh_buf[s%LOOP_HIST].t_s=t_s;s_lh_buf[s%LOOP_HIST].sigma=sigma;g_blocks.loop_hist_n=s+1;}
EX int lh_get(int seq,uint32_t *t_s,float *sigma){LoopStat r;if(!loop_hist_copy(seq,&r))return 0;*t_s=r.t_s;*sigma=r.sigma;return 1;}
/* session diagnostics: n windows z[n][10] (NaN = node absent) at t_ms[n], a sweep before window j where sw[j] */
EX void diag(const double *z,const double *t,const uint8_t *sw,const int *seg,int n,double *o){
  soft_reset(10);memset(&g_diag,0,sizeof g_diag);memset(s_pair,0,sizeof s_pair);memset(&s_drift,0,sizeof s_drift);s_span_n=s_span_nseg=0;
  for(int j=0;j<n;j++){WindowMeas w;s_swept=sw[j];sweep("x");s_now_ms=(int64_t)t[j];for(int i=0;i<10;i++){double x=z[j*10+i];w.have[i]=isfinite(x);w.znode[i]=w.have[i]?x:0;}diag_add_window(&w,seg[j],1000);}
  diag_close_span();*o++=g_diag.drift_spans;*o++=g_diag.drift_slope;*o++=g_diag.drift_t;*o++=g_diag.v_eff;*o++=g_diag.off_first;*o++=g_diag.off_last;
  for(int i=0;i<10;i++)*o++=g_net.nodes[i].sigma;for(int i=0;i<10;i++)for(int j=i+1;j<10;j++)*o++=g_diag.pair_r[i][j];}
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
EX int compact_q(const float *v,const uint8_t *quar,int n,int cap,int used,int16_t *held,int *nh,int16_t *full,int *nf){
  memset(g_arch.results,0,sizeof g_arch.results);
  g_arch.runs_completed=n; s_full_cap=cap; s_full_n=used;
  for(int j=0;j<n;j++){RunResult*r=&g_arch.results[j]; r->index=(int16_t)j; r->k=10; r->key=v[j]; r->skip_rank=quar&&quar[j]?1:0;}
  int end=pass_compact();
  *nh=g_arch.runs_completed; for(int j=0;j<*nh;j++) held[j]=g_arch.results[j].index;
  *nf=s_full_n-used; for(int j=0;j<*nf;j++) full[j]=full_row[used+j].index; return end; }
EX int compact(const float *v,int n,int cap,int used,int16_t *held,int *nh,int16_t *full,int *nf){
  return compact_q(v,NULL,n,cap,used,held,nh,full,nf); }
EX void csum_reset(int mpasses){g_cfg.meas_passes=mpasses;s_csum_n=0;s_csum_round_base=0;s_csum_round_len=0;s_csum_open=false;s_csum_dropped=0;s_csum_closed_ranked=0;memset(s_csum_top_n,0,sizeof s_csum_top_n);s_csum_full_logged=false;s_csum_oom_logged=false;}
EX void csum_add(int idx,int n0,double key,double z,int valid){uint8_t nm[6]={(uint8_t)n0,0,0,0,0,0},eu[2]={0,0};combo_item_add(idx,nm,eu,key,z,valid!=0);}
EX int csum_top_query(int sort_by,int low,int max,int *out_idx,double *out_val,int *total,int *held){
  ComboSum buf[COMBOSUM_TOP]; int n=combo_sum_top(buf,max,sort_by,low!=0,total,held);
  for(int i=0;i<n;i++){out_idx[i]=buf[i].round*10000+buf[i].index; out_val[i]=combo_crit(&buf[i],sort_by);}
  return n; }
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
