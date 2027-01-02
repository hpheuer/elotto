/* Soft-down: which cameras are too loud to enter the combine (softdown.h). */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "softdown.h"
#include "nodes.h"
#include "focus.h"

/* Which nodes entered a combine of the current pass check span (may cover
 * several short measuring passes when full_combos < NODE_SOFT_MIN_N). */
static node_mask_t s_blk_contrib;

/* Consecutive clean checks while a node is soft_down (sticky clear). */
static uint8_t s_soft_clean[MAX_NODES];

/* Per-node z sums:
 *  - s_blk_nsum:   THIS single measuring pass (for the /loops row, always cleared).
 *  - s_pass_nsum:  carried across short measuring passes until NODE_SOFT_MIN_N.
 *  - s_score_nsum: carried across scoring passes until NODE_SOFT_SCORE_N. */
typedef struct { double s, ss; int n; } NodeSum;
static NodeSum s_score_nsum[MAX_NODES], s_blk_nsum[MAX_NODES], s_pass_nsum[MAX_NODES];
static int     s_pass_first_blk = -1;
static int     s_pass_base_slot = 0;
static void node_sum_add(NodeSum *acc, const WindowMeas *w)
{
    for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++) {
        if (!w->have[i]) continue;
        acc[i].s  += w->znode[i];
        acc[i].ss += w->znode[i] * w->znode[i];
        acc[i].n++;
    }
}
/* σ of one node's sum, its mean in *mean. 0 = none (mean from 1 window, σ from 2). */
static double node_sum_sigma(const NodeSum *a, double *mean)
{
    double n = (double)a->n, m = a->n > 0 ? a->s / n : 0.0;
    if (mean) *mean = m;
    double v = a->n > 1 ? (a->ss - n * m * m) / (n - 1.0) : 0.0;
    return v > 0.0 ? sqrt(v) : 0.0;
}

/* The floor of the soft-down: at least floor_n nodes stay active (ok, not soft,
 * not tripping). Takes the least-bad tripping node(s) back out of want[].
 * ⚠ Only a node that is still ACTIVE can be spared: un-wanting one that is
 * already soft leaves it soft, and with no active node left the combine falls
 * back to ALL of them (gather_and_combine()), the loud ones included. */
static void soft_floor_keep(bool *want, const double *score, const bool *ok,
                            const bool *soft, int n, int floor_n)
{
    int active = 0;
    for (int i = 0; i < n; i++)
        if (ok[i] && !soft[i] && !want[i]) active++;
    while (active < floor_n) {
        int best = -1;
        for (int i = 0; i < n; i++) {
            if (!want[i] || !ok[i] || soft[i]) continue;
            if (best < 0 || score[i] < score[best]) best = i;
        }
        if (best < 0) return;
        want[best] = false;
        active++;
    }
}

/* The one check behind soft-down, on per-node sums `acc`: a pass span
 * (block_idx >= 0, covering blocks [first_blk .. block_idx] from base_slot) or
 * scoring windows (block_idx -1, softdown_check_score()). Both trip, and both
 * count towards the clean streak. Nodes with fewer than min_n windows are not
 * judged. */
static SoftVerdict soft_judge(const NodeSum *acc, int min_n, int block_idx,
                              int first_blk, int base_slot)
{
    /* Soft downweight — sticky, min-k protected, trigger-block quarantine.
     *
     * Trip: σ > NODE_SOFT_TRIP_K × the peer median. σ ONLY — |mean| over NODE_MEAN_REPORT is
     * flagged into the block row and printed, and excludes nothing. See
     * NODE_MEAN_REPORT in softdown.h.
     * Clear: NODE_SOFT_CLEAR_BLOCKS consecutive clean blocks, where "clean" is
     * measured against the PEERS in that same block.
     * Floor: never soft-exclude so many that fewer than NODE_SOFT_MIN_COMBINE
     * ok nodes remain eligible; keep the least-bad among candidates.
     * Quarantine (pass blocks only): the block that *triggered* a new soft-down is excluded from
     * pass mean/σ and every ranking (results[] still holds every row). Never reboots. */
    bool   want[MAX_NODES] = {false};
    double score[MAX_NODES] = {0};   /* higher = worse; for triage when floor binds */
    bool   have_stats[MAX_NODES] = {false};
    double mean_i[MAX_NODES] = {0}, sig_i[MAX_NODES] = {0};
    double trip_bar = 0.0;
    SoftVerdict out = {0};
    char   what[32];
    if (block_idx >= 0) snprintf(what, sizeof(what), "Block %d", block_idx + 1);
    else snprintf(what, sizeof(what), "Scoring pass %d", g_run.scoring_pass);

    for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++) {
        if (acc[i].n < min_n) continue;
        double m_i, sig = node_sum_sigma(&acc[i], &m_i);
        mean_i[i] = m_i;
        sig_i[i]  = sig;
        have_stats[i] = true;
        if (fabs(m_i) > NODE_MEAN_REPORT) {
            out.mean_mask |= (node_mask_t)(1u << i);
            printf("node %d: block |mean| %.3f over the %.2f report bar "
                   "(σ %.3f, not an exclusion)\n",
                   i, m_i, NODE_MEAN_REPORT, sig);
        }
    }

    /* Trip against THIS block's own median σ. Prefer healthy active peers
     * (ok && !soft_down) so already-loud soft-down or faulted nodes cannot
     * pull the median up and mask a newly loud active arm; fall back to all
     * nodes with stats only when fewer than 2 active peers have stats. */
    {
        double all_sig[MAX_NODES];
        int nall = 0;
        for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++)
            if (have_stats[i] && g_net.nodes[i].ok && !g_net.nodes[i].soft_down)
                all_sig[nall++] = sig_i[i];
        if (nall < 2) {
            nall = 0;
            for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++)
                if (have_stats[i]) all_sig[nall++] = sig_i[i];
        }
        if (nall >= 2) {
            for (int a = 1; a < nall; a++) {
                double vs = all_sig[a];
                int b = a - 1;
                while (b >= 0 && all_sig[b] > vs) { all_sig[b + 1] = all_sig[b]; b--; }
                all_sig[b + 1] = vs;
            }
            double med = (nall & 1) ? all_sig[nall / 2]
                                    : 0.5 * (all_sig[nall / 2 - 1] + all_sig[nall / 2]);
            trip_bar = NODE_SOFT_TRIP_K * med;
            if (trip_bar > 0.0) {
                for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++) {
                    if (!have_stats[i]) continue;
                    if (sig_i[i] > trip_bar) {
                        want[i]  = true;
                        score[i] = sig_i[i] / trip_bar;
                    }
                }
            }
        }
    }

    {
        bool ok[MAX_NODES] = {false}, soft[MAX_NODES] = {false};
        int  nn = g_net.node_count < MAX_NODES ? g_net.node_count : MAX_NODES;
        for (int i = 0; i < nn; i++) {
            ok[i]   = g_net.nodes[i].ok;
            soft[i] = g_net.nodes[i].soft_down != 0;
        }
        soft_floor_keep(want, score, ok, soft, nn, NODE_SOFT_MIN_COMBINE);
    }

    /* The clear bars for THIS block, taken from the peers measured in it. A node
     * that is down is judged against the arms that are up, in the same window. */
    double peer_sig[MAX_NODES];
    int    npeer = 0;
    for (int j = 0; j < g_net.node_count && j < MAX_NODES; j++) {
        if (!g_net.nodes[j].ok || !have_stats[j]) continue;
        if (want[j] || g_net.nodes[j].soft_down) continue;   /* suspect: no reference */
        peer_sig[npeer++] = sig_i[j];
    }
    double clear_sig = NODE_SOFT_CLEAR_SIG;
    if (npeer > 0) {
        for (int a = 1; a < npeer; a++) {          /* insertion sort, n < MAX_NODES */
            double vs = peer_sig[a];
            int b = a - 1;
            while (b >= 0 && peer_sig[b] > vs)  { peer_sig[b + 1]  = peer_sig[b];  b--; }
            peer_sig[b + 1] = vs;
        }
        double med_sig  = (npeer & 1) ? peer_sig[npeer / 2]
                                      : 0.5 * (peer_sig[npeer / 2 - 1] + peer_sig[npeer / 2]);
        double cs = med_sig * NODE_SOFT_CLEAR_SIG_K;
        if (cs > clear_sig)  clear_sig  = cs;      /* the floor stays if it is higher */
    }
    /* ...and never as loose as the TRIP bar (even when npeer == 0), or a block
     * that trips the node could also be counted as a clean one. */
    if (trip_bar > 0.0 && clear_sig > trip_bar * NODE_SOFT_CLEAR_MARGIN)
        clear_sig = trip_bar * NODE_SOFT_CLEAR_MARGIN;
    /* Printed every block because the bar MOVES: without it in the log a
     * clean / not-clean call cannot be checked after the fact. It also travels
     * in the block's /loops row now, so the check survives the console. */
    printf("soft-down clear bar this block: sigma<=%.3f (from %d peer(s))\n",
           clear_sig, npeer);

    for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++) {
        if (!have_stats[i] && !g_net.nodes[i].soft_down) continue;

        if (want[i]) {
            /* Quarantine on every trip that could actually have contaminated
             * this block — i.e. the node was IN the combine while it misbehaved.
             * A soft-excluded node's excursion never entered the numbers, so
             * there is nothing to quarantine; one that was still combining did
             * contaminate them. s_blk_contrib is the mask of nodes that really
             * entered this block's combines. */
            bool first_trip = !g_net.nodes[i].soft_down;
            bool contaminated = block_idx >= 0 && (s_blk_contrib & (1u << i)) != 0;
            printf("node %d: soft-down %s (block mean=%.3f σ=%.3f)%s\n", i,
                   first_trip ? "tripped (sticky)" : "still tripped",
                   mean_i[i], sig_i[i],
                   contaminated ? " — block quarantined" : "");
            if (contaminated) out.quarantine = true;
            /* Before anything else touches results[] or resets the sums:
             * record the measurements that carried the spread. Only on the
             * initial trip (or when this pass span was actually contaminated),
             * so a persistently loud node across many measuring passes cannot
             * fill all TRIPX_PASS_MAX slots or flood the 48-line event ring. */
            if (block_idx >= 0) {
                if (first_trip || contaminated)
                    trip_record_range(first_blk, block_idx, base_slot, i, mean_i[i], sig_i[i]);
            } else if (first_trip) {
                trip_record_score(i, acc[i].n, mean_i[i], sig_i[i]);
            }
            calibrate_shorten("soft-down");
            out.trip_mask |= (node_mask_t)(1u << i);
            if (first_trip || contaminated)
                evlog("%s: %s %s (sigma %.2f, bar %.2f)%s", what,
                    i == 0 ? "master" : g_net.nodes[i].ip,
                    first_trip ? "SOFT-DOWN" : "still soft-down",
                    sig_i[i], trip_bar,
                    contaminated ? ", block quarantined" : "");
            g_net.nodes[i].soft_down = 1;
            s_soft_clean[i] = 0;
        } else if (g_net.nodes[i].soft_down && g_net.nodes[i].ok && have_stats[i]) {
            /* σ only, matching the trip: a criterion that cannot put a node
             * down must not be able to keep it down either. */
            bool clean = (sig_i[i] > 0.0 && sig_i[i] <= clear_sig);
            if (clean) {
                if (s_soft_clean[i] < 255) s_soft_clean[i]++;
                if (s_soft_clean[i] >= NODE_SOFT_CLEAR_BLOCKS) {
                    printf("node %d: soft-down cleared after %d clean blocks "
                           "(mean=%.3f σ=%.3f)\n",
                           i, (int)s_soft_clean[i], mean_i[i], sig_i[i]);
                    g_net.nodes[i].soft_down = 0;
                    s_soft_clean[i] = 0;
                    evlog("%s: %s back in the combine after %d clean checks",
                          what, i == 0 ? "master" : g_net.nodes[i].ip,
                          NODE_SOFT_CLEAR_BLOCKS);
                } else {
                    printf("node %d: soft-down clean %d/%d (mean=%.3f σ=%.3f)\n",
                           i, (int)s_soft_clean[i], NODE_SOFT_CLEAR_BLOCKS,
                           mean_i[i], sig_i[i]);
                }
            } else {
                printf("node %d: soft-down streak broken at %d/%d "
                       "(mean=%.3f sigma=%.3f)\n",
                       i, (int)s_soft_clean[i], NODE_SOFT_CLEAR_BLOCKS,
                       mean_i[i], sig_i[i]);
                s_soft_clean[i] = 0;   /* streak broken */
            }
        }
    }

    for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++)
        if (g_net.nodes[i].soft_down) out.soft_mask |= (node_mask_t)(1u << i);
    out.clear_sig = (float)clear_sig;
    return out;
}

/* Soft-down check at the end of a scoring pass, once most live nodes have
 * NODE_SOFT_SCORE_N windows; fewer (the 12 bonus numbers) carry over into the
 * next pass, and so do those of a node that is short on its own (lost replies).
 * Not on one node's count: without its peers it has nothing to be judged by. A trip
 * acts from the next window on: what is already in ΣR stays. */
void softdown_check_score(void)
{
    int ready = 0, live = 0;
    for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++) {
        if (!g_net.nodes[i].ok) continue;
        live++;
        if (s_score_nsum[i].n >= NODE_SOFT_SCORE_N) ready++;
    }
    if (2 * ready <= live) return;
    soft_judge(s_score_nsum, NODE_SOFT_SCORE_N, -1, -1, 0);
    for (int i = 0; i < MAX_NODES; i++)
        if (s_score_nsum[i].n >= NODE_SOFT_SCORE_N) s_score_nsum[i] = (NodeSum){0};
}

void softdown_add_item(const WindowMeas *w)
{
    node_sum_add(s_blk_nsum, w);
    node_sum_add(s_pass_nsum, w);
    if (w->k > 0) s_blk_contrib |= w->mask;
}

void softdown_add_score(const WindowMeas *w)
{
    node_sum_add(s_score_nsum, w);
}

void softdown_drop_score(void)
{
    memset(s_score_nsum, 0, sizeof(s_score_nsum));
    archive_drop_score();
}

void softdown_drop_pass(void)
{
    memset(s_pass_nsum, 0, sizeof(s_pass_nsum));
    s_blk_contrib    = 0;
    s_pass_first_blk = -1;
    s_pass_base_slot = 0;
}

void softdown_pass_start(int block_idx, int base_slot)
{
    if (s_pass_first_blk < 0) {
        s_pass_first_blk = block_idx;
        s_pass_base_slot = base_slot;
    }
}

void softdown_block_stats(double *mean, double *sigma)
{
    for (int i = 0; i < MAX_NODES; i++)
        sigma[i] = node_sum_sigma(&s_blk_nsum[i], &mean[i]);
}

SoftVerdict softdown_close_block(int block_idx, bool final_pass)
{
    memset(s_blk_nsum, 0, sizeof(s_blk_nsum));
    int ready = 0, live = 0, have = 0;
    for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++) {
        if (s_pass_nsum[i].n >= NODE_SOFT_MIN_N) have++;
        if (!g_net.nodes[i].ok) continue;
        live++;
        if (s_pass_nsum[i].n >= NODE_SOFT_MIN_N) ready++;
    }
    int fblk  = (s_pass_first_blk >= 0) ? s_pass_first_blk : block_idx;
    int bslot = (s_pass_first_blk >= 0) ? s_pass_base_slot : g_run.round_base;
    /* Normally wait until more than half of the live nodes have NODE_SOFT_MIN_N
     * windows so short passes carry over as a span. On the final pass of a round
     * (or before compaction drops the sums), judge whatever nodes already have
     * enough windows (at least 2 peers, or the lone live node) instead of
     * discarding them unjudged. */
    bool run = final_pass ? (have >= 2 || (live == 1 && ready == 1))
                          : (2 * ready > live);
    if (!run) {
        if (final_pass) softdown_drop_pass();
        SoftVerdict v = { .checked = false, .first_blk = fblk, .base_slot = bslot };
        for (int i = 0; i < g_net.node_count && i < MAX_NODES; i++)
            if (g_net.nodes[i].soft_down) v.soft_mask |= (node_mask_t)(1u << i);
        return v;
    }
    SoftVerdict v = soft_judge(s_pass_nsum, NODE_SOFT_MIN_N, block_idx, fblk, bslot);
    v.checked   = true;
    v.first_blk = fblk;
    v.base_slot = bslot;
    /* Clear ALL nodes' pass sums (not only those >= NODE_SOFT_MIN_N): span
     * bounds and contributor mask are reset here and the caller compacts
     * results[], so carrying a short node's old windows forward would judge
     * them as part of the next pass and quarantine/roll back the wrong span. */
    softdown_drop_pass();
    return v;
}

void softdown_session_begin(void)
{
    memset(s_soft_clean, 0, sizeof(s_soft_clean));
    memset(s_blk_nsum, 0, sizeof(s_blk_nsum));
    softdown_drop_pass();
    softdown_drop_score();
}
