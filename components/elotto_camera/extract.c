#include <string.h>
#include <stdlib.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "soc/soc.h"
#include "soc/cache_reg.h"
#include "extract.h"

/* ── Reference: the original byte-at-a-time loop ───────────────────────────
 * It is not dead code — it is the definition of what the fast path has to
 * reproduce, and the self-test runs it on the target every time it is asked. */
/* Close a LSB mini-run and start the next. Integer only: the extractor
 * never calls into soft-float, so the sums go out as sums and camera.c reduces
 * them to a σ at publish time. Called once per 3200 pixels, i.e. 200 times per
 * frame against 160000 bulk iterations — it is not on the hot path in any
 * meaningful sense. */
/* popcount of a 4-bit value. One byte load against seven ALU ops, and the
 * table is 16 bytes — it lives in the same cache line for the life of the
 * loop. Used by the runs channel in both extractors. */
static const uint8_t s_pc4[16] = { 0,1,1,2,1,2,2,3,1,2,2,3,2,3,3,4 };

static inline void raw_tick(cam_raw_t *raw)
{
    if (raw->run_bits < CAM_RAW_MINIRUN_BITS) return;
    uint64_t o = raw->run_ones;
    raw->mr_sum   += o;
    raw->mr_sumsq += o * o;
    raw->mr_n++;
    raw->run_ones = 0;
    raw->run_bits = 0;
}

void cam_extract_ref(const uint8_t *a, const uint8_t *b, uint32_t n,
                     cam_pack_t *st, cam_emit_fn emit, void *ctx,
                     uint32_t *out_zeros, uint32_t *out_any, uint32_t *out_psum,
                     cam_raw_t *raw)
{
    uint32_t acc = st->bitacc;
    int      accn = st->bitacc_n;
    uint32_t zeros = 0, psum = 0;
    uint8_t  any = 0;
    uint32_t rw = 0;

    for (uint32_t i = 0; i < n; i++) {
        psum += a[i];
        uint8_t d = (uint8_t)(b[i] - a[i]);
        any |= d;
        if (d == 0) zeros++;
        uint32_t bit = d & 1u;
        if (raw) { raw->ones += bit; raw->run_ones += bit; rw += bit;
                   raw->bits++; raw->run_bits++; raw_tick(raw);
                   if (raw->want_runs) {
                       if (raw->have_prev) raw->trans += (bit ^ raw->prev);
                       raw->prev = bit; raw->have_prev = true;
                   } }
        acc = (acc << 1) | bit;
        if (++accn == 32) { emit(acc, rw, ctx); acc = 0; accn = 0; rw = 0; }
    }

    st->bitacc = acc; st->bitacc_n = accn;
    if (out_zeros) *out_zeros += zeros;
    if (out_any)   *out_any   |= any;
    if (out_psum)  *out_psum  += psum;
}

/* ── Fast: 4 pixels per 32-bit XOR ─────────────────────────────────────────
 *
 * Three tricks, all exact:
 *
 * 1. LSB(b-a) == LSB(a)^LSB(b), so the subtraction disappears (extract.h).
 *
 * 2. Gathering the four byte-LSBs of a word into a nibble, in pixel order and
 *    MSB-first, is one mask and one multiply:
 *        nib = ((x & 0x01010101) * 0x08040201) >> 24
 *    The multiplier is 2^27+2^18+2^9+2^0, so byte k's LSB lands in bit 27-k and
 *    nothing else reaches bits 24..27. RV32 here has no PEXT to do it directly.
 *
 * 3. Counting ZERO bytes must be exact, because zero_diff_frac is published.
 *    ⚠ The usual haszero trick (x-0x01010101) & ~x & 0x80808080 is NOT exact
 *    for counting: a zero byte borrows into the next byte and flags it too
 *    (byte pair 0x01,0x00 reports two zeros). This is the borrow-free form —
 *    adding 0x7F to a 7-bit value cannot carry out of its byte — which is exact
 *    per byte:
 *        ~( ((x & 0x7F7F7F7F) + 0x7F7F7F7F) | x | 0x7F7F7F7F )
 *    leaves 0x80 in a byte position iff that byte is zero, and nowhere else. */
#define LSB_MASK   0x01010101u
#define GATHER_MUL 0x08040201u
#define LOW7       0x7F7F7F7Fu

void cam_extract_fast(const uint8_t *a, const uint8_t *b, uint32_t n,
                      cam_pack_t *st, cam_emit_fn emit, void *ctx,
                      uint32_t *out_zeros, uint32_t *out_any, uint32_t *out_psum,
                      cam_raw_t *raw)
{
    uint32_t acc = st->bitacc;
    int      accn = st->bitacc_n;
    uint32_t zeros = 0, orx = 0, psum = 0;
    const int k = 4;                     /* one bit per pixel */
    uint32_t i = 0;

    /* ── The LSB monitor, entirely in LOCALS for the duration ───────
     * Locals are invisible to emit() by construction, so the whole monitor
     * lives in registers and is written back once, at the end.
     *
     * ⚠ `ones` and `bits` are uint32 here on purpose: both are bounded by `n`,
     * one frame is 640000 pixels, and the widening happens at write-back. The
     * mini-run sums stay 64-bit — mr_sumsq grows by up to 3200² per term.
     * ⚠ `bits` counts PIXELS CONSUMED and every path below consumes all of
     * them, so it is not incremented in any loop: it is `n`, added at the end. */
    uint32_t r_word     = 0;             /* ones since the last emit         */
    uint32_t r_ones     = 0;             /* ones in the words already emitted */
    uint32_t r_run_ones = raw ? raw->run_ones : 0u;
    uint32_t r_run_bits = raw ? raw->run_bits : 0u;
    uint32_t r_mr_n     = 0;
    uint64_t r_mr_sum   = 0, r_mr_sumsq = 0;
    /* Runs channel, same locals-only treatment as the rest of the monitor.
     * `r_tmask` mixes have_prev into the transition mask so the "no previous
     * bit yet" case costs a move rather than a test: 0x7 drops the leading
     * transition of the very first nibble, and every path sets it to 0xF the
     * moment it has consumed a bit. */
    const bool wr       = raw && raw->want_runs;
    uint32_t r_trans    = 0;
    uint32_t r_prev     = wr ? raw->prev : 0u;
    uint32_t r_tmask    = (wr && raw->have_prev) ? 0xFu : 0x7u;

    /* raw_tick() against the locals. Same test, same moment, same result — the
     * self-test compares mr_n, mr_sum, mr_sumsq, run_ones and run_bits against
     * the reference path on every case, so a divergence here cannot ship. */
#define RAW_TICK()                                                      \
    do {                                                                \
        if (r_run_bits >= CAM_RAW_MINIRUN_BITS) {                       \
            uint64_t o_ = r_run_ones;                                   \
            r_mr_sum += o_; r_mr_sumsq += o_ * o_; r_mr_n++;            \
            r_run_ones = 0; r_run_bits = 0;                             \
        }                                                               \
    } while (0)
#define RAW_EMIT()  do { emit(acc, r_word, ctx);                        \
                         r_ones += r_word; r_word = 0; } while (0)

    /* The bulk path emits 4 bits at a time, so it can only run from a state
     * where that cannot straddle a word boundary. A byte-wise prologue walks
     * into that state; in practice the frame size is a multiple of 64 and the
     * state is already clean, so the prologue runs zero times. */
    /* BOTH pointers must be 4-aligned, not just a: the bulk loads from each.
     * If the two frames happen to differ in alignment mod 4 this condition
     * never clears and the whole frame goes byte-wise -- correct, just slow.
     * The V4L2 buffers are DMA-aligned, so it does not happen here. */
    while (i < n && ((accn % k) != 0 ||
                     (((uintptr_t)(a + i) | (uintptr_t)(b + i)) & 3u))) {
        psum += a[i];
        uint8_t d = (uint8_t)(b[i] - a[i]);
        orx |= d;
        if (d == 0) zeros++;
        uint32_t bit = d & 1u;
        if (raw) { r_word += bit; r_run_ones += bit; r_run_bits++; RAW_TICK(); }
        if (wr) { r_trans += (r_tmask >> 3) & (bit ^ r_prev);
                  r_prev = bit; r_tmask = 0xFu; }
        acc = (acc << 1) | bit;
        if (++accn == 32) { RAW_EMIT(); acc = 0; accn = 0; }
        i++;
    }

    for (; i + 4 <= n; i += 4) {
        uint32_t aw, bw;
        memcpy(&aw, a + i, 4);           // no alignment assumption; compiles to lw
        memcpy(&bw, b + i, 4);
        uint32_t x = aw ^ bw;
        orx |= x;

        /* Byte sum of `aw` without unpacking: two 16-bit lanes, then add the
         * lanes. Max 640000*255 = 1,6e8, so a uint32 accumulator cannot
         * overflow within one frame. */
        uint32_t ps = (aw & 0x00FF00FFu) + ((aw >> 8) & 0x00FF00FFu);
        psum += (ps & 0xFFFFu) + (ps >> 16);

        /* zt carries 0x80 in each zero byte and nothing else, so shifting the
         * flags down to bit 0 of their byte and multiplying by 0x01010101 sums
         * them into the top byte -- three cheap ops instead of a libgcc call. */
        uint32_t zt = ~(((x & LOW7) + LOW7) | x | LOW7);
        zeros += ((zt >> 7) * 0x01010101u) >> 24;

        /* LSB ones for these 4 pixels. `x & LSB_MASK` is already needed
         * for the gather below, and multiplying a 0/1-per-byte value by
         * 0x01010101 sums the four bytes into the top byte — the same trick
         * `zeros` uses, max 4 so it cannot carry out. Three ops, and it reads
         * no memory the loop was not already holding in registers. */
        if (raw) {
            uint32_t ro = ((x & LSB_MASK) * 0x01010101u) >> 24;
            r_word += ro; r_run_ones += ro; r_run_bits += 4;
            RAW_TICK();
        }

        uint32_t nib = ((x & LSB_MASK) * GATHER_MUL) >> 24;   // p0 p1 p2 p3

        /* Transitions among prev,p0,p1,p2,p3. Stack the carried bit on top of
         * the nibble and XOR against a one-bit right shift: bit 3 becomes
         * prev^p0, bits 2..0 the three internal pairs. Masking with r_tmask
         * drops bit 3 on the very first nibble of a window. */
        if (wr) {
            uint32_t w = (r_prev << 4) | nib;
            r_trans += s_pc4[(w ^ (w >> 1)) & r_tmask];
            r_prev = nib & 1u;                              /* p3 */
            r_tmask = 0xFu;
        }

        uint32_t v = nib;
        acc = (acc << k) | v;
        accn += k;
        if (accn == 32) { RAW_EMIT(); acc = 0; accn = 0; }
    }

    for (; i < n; i++) {                 // tail
        psum += a[i];
        uint8_t d = (uint8_t)(b[i] - a[i]);
        orx |= d;
        if (d == 0) zeros++;
        uint32_t bit = d & 1u;
        if (raw) { r_word += bit; r_run_ones += bit; r_run_bits++; RAW_TICK(); }
        if (wr) { r_trans += (r_tmask >> 3) & (bit ^ r_prev);
                  r_prev = bit; r_tmask = 0xFu; }
        acc = (acc << 1) | bit;
        if (++accn == 32) { RAW_EMIT(); acc = 0; accn = 0; }
    }

    if (raw) {
        raw->ones     += r_ones + r_word;   /* r_word: the unemitted partial */
        raw->bits     += n;                 /* every path consumed all of it */
        raw->run_ones  = r_run_ones;
        raw->run_bits  = r_run_bits;
        raw->mr_n     += r_mr_n;
        raw->mr_sum   += r_mr_sum;
        raw->mr_sumsq += r_mr_sumsq;
        /* Only when armed: with the channel off r_prev/r_tmask were never
         * advanced and writing them back would leave `prev` describing a bit
         * that is now thousands of pixels behind. r_tmask == 0xF is exactly
         * "have_prev was already set, or this call consumed at least one
         * pixel", so it doubles as the new have_prev. */
        if (wr) {
            raw->trans    += r_trans;
            raw->prev      = r_prev;
            raw->have_prev = (r_tmask == 0xFu);
        }
    }

    st->bitacc = acc; st->bitacc_n = accn;
    if (out_zeros) *out_zeros += zeros;
    if (out_any)   *out_any   |= orx;
    if (out_psum)  *out_psum  += psum;
}
#undef RAW_TICK
#undef RAW_EMIT

/* ── RAW10 tables ──────────────────────────────────────────────────────────
 * Indexed by x = a[4]^b[4], the XOR of a group's LSB byte.
 *   s_r10_nib[x]     the 4 stream bits, pixel 0 in bit 3
 *   s_r10_tab[j][x]  that nibble at the position of group j of four in a
 *                    16-bit chunk (bits 15-4j..12-4j), plus its ones count at
 *                    bit 16. The four entries of a chunk ADD without carries:
 *                    the nibbles are disjoint, the counts sum to <= 16.
 *   s_r10_lt[x]      pixel p's 2-bit LSB field spread into byte lane p, so
 *                    OR-ing it onto the group's four high bytes gives a word
 *                    whose lane p is zero iff pixel p's 10-bit diff is zero.
 * INTERNAL RAM on purpose: a table in flash is read through the L2 cache,
 * which the frame stream flushes every pair. 5,25 KB. Built once; both callers
 * write the same values, so a race on first use is harmless. */
static uint8_t  s_r10_nib[256];
static uint32_t s_r10_tab[4][256];
static uint32_t s_r10_lt[256];
static volatile bool s_r10_ok;

static void r10_tables_init(void)
{
    if (s_r10_ok) return;
    for (uint32_t x = 0; x < 256; x++) {
        uint32_t nib = ((x & 0x01u) << 3) | ((x & 0x04u) >> 0) |
                       ((x & 0x10u) >> 3) | ((x & 0x40u) >> 6);
        s_r10_nib[x] = (uint8_t)nib;
        for (uint32_t j = 0; j < 4; j++)
            s_r10_tab[j][x] = (nib << (12 - 4 * j)) | ((uint32_t)s_pc4[nib] << 16);
        s_r10_lt[x] = (x & 3u) | (((x >> 2) & 3u) << 8) |
                      (((x >> 4) & 3u) << 16) | (((x >> 6) & 3u) << 24);
    }
    __sync_synchronize();
    s_r10_ok = true;
}

/* ── RAW10 reference ────────────────────────────────────────────────────────
 * The plain loop is the definition the fast path has to reproduce — not a
 * cleaner re-derivation of it.
 * ⚠ Its 4-bit steps assume bitacc_n and run_bits are multiples of 4 on entry;
 * a misaligned entry is walked bit by bit (and stays bit by bit while the two
 * disagree mod 4 — slow, still correct). */
void cam_extract_raw10_ref(const uint8_t *a, const uint8_t *b, uint32_t n,
                           cam_pack_t *st, cam_emit_fn emit, void *ctx,
                           uint32_t *out_zeros, uint32_t *out_any, uint32_t *out_psum,
                           cam_raw_t *raw)
{
    cam_raw_t scratch;
    if (!raw) { memset(&scratch, 0, sizeof(scratch)); raw = &scratch; }
    r10_tables_init();

    uint32_t zeros = 0, orx = 0, psum = 0;
    uint32_t acc  = st->bitacc;
    int      accn = st->bitacc_n;

    uint32_t r_word = 0, r_ones = 0;
    uint32_t r_run_ones = raw->run_ones, r_run_bits = raw->run_bits, r_mr_n = 0;
    uint64_t r_mr_sum = 0, r_mr_sumsq = 0;
    const bool wr = raw->want_runs;
    uint32_t r_trans = 0;
    uint32_t r_prev  = wr ? raw->prev : 0u;
    uint32_t r_tmask = (wr && raw->have_prev) ? 0xFu : 0x7u;

    uint32_t groups = n / 5;
    for (uint32_t g = 0; g < groups; g++) {
        const uint8_t *pa = a + g * 5;
        const uint8_t *pb = b + g * 5;
        uint32_t x  = (uint32_t)(pa[4] ^ pb[4]);
        uint32_t e0 = (uint32_t)(pa[0] ^ pb[0]), e1 = (uint32_t)(pa[1] ^ pb[1]);
        uint32_t e2 = (uint32_t)(pa[2] ^ pb[2]), e3 = (uint32_t)(pa[3] ^ pb[3]);
        orx  |= e0 | e1 | e2 | e3 | x;
        zeros += (uint32_t)((e0 | (x & 0x03u)) == 0) + (uint32_t)((e1 | (x & 0x0Cu)) == 0)
               + (uint32_t)((e2 | (x & 0x30u)) == 0) + (uint32_t)((e3 | (x & 0xC0u)) == 0);
        psum += (uint32_t)pa[0] + pa[1] + pa[2] + pa[3];
        uint32_t nib = s_r10_nib[x];

        if (((accn | (int)r_run_bits) & 3) == 0) {
            uint32_t pop = cam_popcount32(nib);
            r_word += pop; r_run_ones += pop; r_run_bits += 4;
            if (r_run_bits >= CAM_RAW_MINIRUN_BITS) {
                uint64_t o = r_run_ones;
                r_mr_sum += o; r_mr_sumsq += o * o; r_mr_n++;
                r_run_ones = 0; r_run_bits = 0;
            }
            if (wr) {
                uint32_t prevs = (r_prev << 3) | (nib >> 1);
                r_trans += cam_popcount32((nib ^ prevs) & r_tmask);
                r_prev = nib & 1u; r_tmask = 0xFu;
            }
            acc = (acc << 4) | nib;
            accn += 4;
            if (accn == 32) {
                emit(acc, r_word, ctx);
                r_ones += r_word; r_word = 0; acc = 0; accn = 0;
            }
        } else {
            for (int k = 3; k >= 0; k--) {           /* misaligned entry: bit by bit */
                uint32_t bit = (nib >> k) & 1u;
                r_word += bit; r_run_ones += bit; r_run_bits++;
                if (r_run_bits >= CAM_RAW_MINIRUN_BITS) {
                    uint64_t o = r_run_ones;
                    r_mr_sum += o; r_mr_sumsq += o * o; r_mr_n++;
                    r_run_ones = 0; r_run_bits = 0;
                }
                if (wr) { r_trans += (r_tmask >> 3) & (bit ^ r_prev);
                          r_prev = bit; r_tmask = 0xFu; }
                acc = (acc << 1) | bit;
                if (++accn == 32) {
                    emit(acc, r_word, ctx);
                    r_ones += r_word; r_word = 0; acc = 0; accn = 0;
                }
            }
        }
    }
    st->bitacc = acc; st->bitacc_n = accn;

    raw->ones     += r_ones + r_word;
    raw->bits     += groups * 4;
    raw->run_ones  = r_run_ones;
    raw->run_bits  = r_run_bits;
    raw->mr_n     += r_mr_n;
    raw->mr_sum   += r_mr_sum;
    raw->mr_sumsq += r_mr_sumsq;
    if (wr) {
        raw->trans    += r_trans;
        raw->prev      = r_prev;
        raw->have_prev = (r_tmask == 0xFu);
    }

    if (out_zeros) *out_zeros += zeros;
    if (out_any)   *out_any   |= orx;
    if (out_psum)  *out_psum  += psum;
}

/* ── RAW10 fast: four groups (16 pixels, 20 bytes) per step  ─────────
 * Twenty bytes are five aligned words per frame, and the layout lines up:
 * group k's LSB byte sits in word k+1, lane k. So one XOR per word, and
 *
 *  - the stream: each LSB byte indexes s_r10_tab[k]; the four entries add to
 *    the 16 stream bits in order plus their ones count (tables above);
 *  - zeros, EXACT: the four high bytes of group k are realigned into one word
 *    M_k with two shifts, OR-ed with s_r10_lt[x_k], and zero lanes are counted
 *    with the borrow-free test of cam_extract_fast() — lane p is zero iff pixel
 *    p's whole 10-bit diff is;
 *  - psum: the LSB lane of each `a` word is masked out and the rest summed in
 *    two 16-bit lanes, as in cam_extract_fast();
 *  - `any` is not accumulated at all: a pixel differs iff its diff is non-zero,
 *    so "some pixel differed" is exactly zeros < pixels.
 *
 * The step runs only from a state where it cannot straddle a word: bitacc_n a
 * multiple of 16 and both frames' current group 4-aligned. A group-by-group
 * prologue walks there — on the live path it runs zero times (DMA-aligned
 * buffers, and a 1640x1232 frame is a whole number of words). A mini-run may
 * close INSIDE a step (after a flush the packer restarts but the mini-run does
 * not), so that case splits the 16 bits at the boundary.
 * ⚠ If the two frames disagree in alignment mod 4, or bitacc_n is not a
 * multiple of 4, the step never becomes legal and the whole call runs group by
 * group — correct, slow. /camtest covers both. */
#define R10_LOW7   0x7F7F7F7Fu
#define R10_TAB(t, off)  (*(const uint32_t *)((const uint8_t *)(t) + (off)))
#define R10_ZLANES(z)    ((~((((z) & R10_LOW7) + R10_LOW7) | (z) | R10_LOW7)) >> 7)

/* `full` is a compile-time constant in both callers below: true adds the zero
 * count and the pixel sum (mean_px, zero_diff), false is the stream, its
 * monitor and the stuck verdict only. Without them the stuck verdict is the OR
 * of every XOR word — exact, a pixel differs iff its 10-bit diff is non-zero. */
static inline __attribute__((always_inline))
void r10_fast_body(const uint8_t *a, const uint8_t *b, uint32_t n,
                   cam_pack_t *st, cam_emit_fn emit, void *ctx,
                   uint32_t *out_zeros, uint32_t *out_any, uint32_t *out_psum,
                   cam_raw_t *raw, const bool full)
{
    cam_raw_t scratch;
    if (!raw) { memset(&scratch, 0, sizeof(scratch)); raw = &scratch; }
    r10_tables_init();

    const uint32_t groups = n / 5;
    uint32_t zeros = 0, psum = 0;
    uint32_t slow_px = 0;       /* pixels done group by group (zeros counted there) */
    uint32_t anyw = 0;          /* !full: OR of the bulk XOR words */
    uint32_t acc  = st->bitacc;
    int      accn = st->bitacc_n;

    /* The monitor in locals, as in cam_extract_fast(). */
    uint32_t r_word = 0, r_ones = 0;
    uint32_t r_run_ones = raw->run_ones, r_run_bits = raw->run_bits, r_mr_n = 0;
    uint64_t r_mr_sum = 0, r_mr_sumsq = 0;
    const bool wr = raw->want_runs;
    uint32_t r_trans = 0;
    uint32_t r_prev  = wr ? raw->prev : 0u;
    bool     r_have  = wr && raw->have_prev;

#define R10_CLOSE_RUN()                                                 \
    do {                                                                \
        uint64_t o_ = r_run_ones;                                       \
        r_mr_sum += o_; r_mr_sumsq += o_ * o_; r_mr_n++;                \
        r_run_ones = 0; r_run_bits = 0;                                 \
    } while (0)

    /* One group, one pixel at a time: the prologue and the tail. */
#define R10_GROUP_SLOW(pa, pb)                                          \
    do {                                                                \
        uint32_t x_ = (uint32_t)((pa)[4] ^ (pb)[4]);                    \
        for (uint32_t p_ = 0; p_ < 4; p_++) {                           \
            uint32_t e_ = (uint32_t)((pa)[p_] ^ (pb)[p_]);              \
            zeros += (uint32_t)((e_ | (x_ & (3u << (2 * p_)))) == 0);   \
            psum  += (pa)[p_];                                          \
            uint32_t bit_ = (x_ >> (2 * p_)) & 1u;                      \
            r_word += bit_; r_run_ones += bit_; r_run_bits++;           \
            if (r_run_bits >= CAM_RAW_MINIRUN_BITS) R10_CLOSE_RUN();    \
            if (wr) { if (r_have) r_trans += bit_ ^ r_prev;             \
                      r_prev = bit_; r_have = true; }                   \
            acc = (acc << 1) | bit_;                                    \
            if (++accn == 32) {                                         \
                emit(acc, r_word, ctx);                                 \
                r_ones += r_word; r_word = 0; acc = 0; accn = 0;        \
            }                                                           \
        }                                                               \
    } while (0)

    const uint8_t *pa = a, *pb = b;
    uint32_t g = 0;
    while (g < groups &&
           ((accn & 15) != 0 || (((uintptr_t)pa | (uintptr_t)pb) & 3u) != 0)) {
        R10_GROUP_SLOW(pa, pb);
        pa += 5; pb += 5; g++; slow_px += 4;
    }

    for (; g + 4 <= groups; g += 4, pa += 20, pb += 20) {
        uint32_t A0, A1, A2, A3, A4, B0, B1, B2, B3, B4;
        memcpy(&A0, pa, 4);      memcpy(&B0, pb, 4);
        memcpy(&A1, pa + 4, 4);  memcpy(&B1, pb + 4, 4);
        memcpy(&A2, pa + 8, 4);  memcpy(&B2, pb + 8, 4);
        memcpy(&A3, pa + 12, 4); memcpy(&B3, pb + 12, 4);
        memcpy(&A4, pa + 16, 4); memcpy(&B4, pb + 16, 4);
        uint32_t E0 = A0 ^ B0, E1 = A1 ^ B1, E2 = A2 ^ B2, E3 = A3 ^ B3, E4 = A4 ^ B4;

        /* Byte offsets (x_k * 4) of the four LSB bytes into the uint32 tables. */
        uint32_t o0 = (E1 << 2)  & 0x3FCu;
        uint32_t o1 = (E2 >> 6)  & 0x3FCu;
        uint32_t o2 = (E3 >> 14) & 0x3FCu;
        uint32_t o3 = (E4 >> 22) & 0x3FCu;

        uint32_t s   = R10_TAB(s_r10_tab[0], o0) + R10_TAB(s_r10_tab[1], o1)
                     + R10_TAB(s_r10_tab[2], o2) + R10_TAB(s_r10_tab[3], o3);
        uint32_t v16 = s & 0xFFFFu;          /* 16 stream bits, first pixel on top */
        uint32_t pop = s >> 16;              /* their ones, 0..16 */

        if (full) {
            /* Zeros: realign each group's four high bytes, add its LSB fields. */
            uint32_t z0 = E0                        | R10_TAB(s_r10_lt, o0);
            uint32_t z1 = ((E1 >> 8)  | (E2 << 24)) | R10_TAB(s_r10_lt, o1);
            uint32_t z2 = ((E2 >> 16) | (E3 << 16)) | R10_TAB(s_r10_lt, o2);
            uint32_t z3 = ((E3 >> 24) | (E4 << 8))  | R10_TAB(s_r10_lt, o3);
            uint32_t zl = R10_ZLANES(z0) + R10_ZLANES(z1) + R10_ZLANES(z2) + R10_ZLANES(z3);
            zeros += (zl * 0x01010101u) >> 24;   /* lanes <= 4, total <= 16 */

            /* psum: high bytes of `a`, the LSB lane of words 1..4 masked out.
             * 16-bit lanes hold at most 10 x 255. */
            uint32_t m1 = A1 & 0xFFFFFF00u, m2 = A2 & 0xFFFF00FFu;
            uint32_t m3 = A3 & 0xFF00FFFFu, m4 = A4 & 0x00FFFFFFu;
            uint32_t ps = (A0 & 0x00FF00FFu) + ((A0 >> 8) & 0x00FF00FFu)
                        + (m1 & 0x00FF00FFu) + ((m1 >> 8) & 0x00FF00FFu)
                        + (m2 & 0x00FF00FFu) + ((m2 >> 8) & 0x00FF00FFu)
                        + (m3 & 0x00FF00FFu) + ((m3 >> 8) & 0x00FF00FFu)
                        + (m4 & 0x00FF00FFu) + ((m4 >> 8) & 0x00FF00FFu);
            psum += (ps & 0xFFFFu) + (ps >> 16);
        } else {
            anyw |= E0 | E1 | E2 | E3 | E4;
        }

        /* Monitor. The mini-run closes inside these 16 bits only when fewer
         * than 16 are left in it; then the bits split at the boundary. */
        r_word += pop;
        uint32_t room = CAM_RAW_MINIRUN_BITS - r_run_bits;      /* >= 1 */
        if (room > 16) {
            r_run_ones += pop; r_run_bits += 16;
        } else {
            uint32_t head = (room == 16) ? pop : cam_popcount32(v16 >> (16 - room));
            r_run_ones += head;
            R10_CLOSE_RUN();
            r_run_ones = pop - head; r_run_bits = 16 - room;
        }
        if (wr) {
            /* Bit 15 is prev^first, bit i the pair (i+1, i) in stream order;
             * bit 15 is dropped on the very first bit of a window. */
            uint32_t d = (v16 ^ (((r_prev << 16) | v16) >> 1)) & (r_have ? 0xFFFFu : 0x7FFFu);
            r_trans += cam_popcount32(d);
            r_prev = v16 & 1u; r_have = true;
        }

        acc = (acc << 16) | v16;
        accn += 16;
        if (accn == 32) {
            emit(acc, r_word, ctx);
            r_ones += r_word; r_word = 0; acc = 0; accn = 0;
        }
    }

    for (; g < groups; g++, pa += 5, pb += 5, slow_px += 4)
        R10_GROUP_SLOW(pa, pb);

    st->bitacc = acc; st->bitacc_n = accn;

    const uint32_t npix = groups * 4;
    raw->ones     += r_ones + r_word;
    raw->bits     += npix;
    raw->run_ones  = r_run_ones;
    raw->run_bits  = r_run_bits;
    raw->mr_n     += r_mr_n;
    raw->mr_sum   += r_mr_sum;
    raw->mr_sumsq += r_mr_sumsq;
    if (wr) {
        raw->trans    += r_trans;
        raw->prev      = r_prev;
        raw->have_prev = r_have;
    }

    if (full) {
        if (out_zeros) *out_zeros += zeros;
        if (out_any)   *out_any   |= (zeros != npix) ? 1u : 0u;
        if (out_psum)  *out_psum  += psum;
    } else {
        if (out_any)   *out_any   |= (anyw != 0 || zeros != slow_px) ? 1u : 0u;
    }
}

void cam_extract_raw10_fast(const uint8_t *a, const uint8_t *b, uint32_t n,
                            cam_pack_t *st, cam_emit_fn emit, void *ctx,
                            uint32_t *out_zeros, uint32_t *out_any, uint32_t *out_psum,
                            cam_raw_t *raw)
{
    r10_fast_body(a, b, n, st, emit, ctx, out_zeros, out_any, out_psum, raw, true);
}

void cam_extract_raw10_lsb(const uint8_t *a, const uint8_t *b, uint32_t n,
                           cam_pack_t *st, cam_emit_fn emit, void *ctx,
                           uint32_t *out_zeros, uint32_t *out_any, uint32_t *out_psum,
                           cam_raw_t *raw)
{
    (void)out_zeros; (void)out_psum;
    r10_fast_body(a, b, n, st, emit, ctx, NULL, out_any, NULL, raw, false);
}
#undef R10_GROUP_SLOW
#undef R10_CLOSE_RUN
#undef R10_ZLANES
#undef R10_TAB
#undef R10_LOW7

/* ── Word statistics: ones and lag-1..4 both-ones counts ──────────────────
 * The popcount is reduced lazily: each value only to nibble counts (<= 4),
 * three words summed per nibble (<= 12), folded to bytes (<= 24, so both
 * nibbles are masked BEFORE the add: one mask after it would cut 24 to 8) and
 * accumulated over ten such groups (<= 240) before one widening. Exact. */
static inline uint32_t ws_nib(uint32_t v)
{
    v = v - ((v >> 1) & 0x55555555u);
    return (v & 0x33333333u) + ((v >> 2) & 0x33333333u);
}

static inline uint32_t ws_bytes(uint32_t v)
{
    v = (v & 0x00FF00FFu) + ((v >> 8) & 0x00FF00FFu);
    return (v & 0xFFFFu) + (v >> 16);
}

void cam_words_stats_ref(const uint32_t *w, uint32_t n, uint32_t out[5])
{
    for (int k = 0; k < 5; k++) out[k] = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t x = w[i];
        out[0] += cam_popcount32(x);
        for (int L = 1; L <= 4; L++) out[L] += cam_popcount32(x & (x << L));
    }
}

void cam_words_stats(const uint32_t *w, uint32_t n, uint32_t out[5])
{
    uint32_t t0 = 0, t1 = 0, t2 = 0, t3 = 0, t4 = 0;
    uint32_t i = 0;
    while (i + 3 <= n) {
        uint32_t b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0;
        for (int g = 0; g < 10 && i + 3 <= n; g++, i += 3) {
            uint32_t a = w[i], b = w[i + 1], c = w[i + 2];
            uint32_t s0 = ws_nib(a) + ws_nib(b) + ws_nib(c);
            uint32_t s1 = ws_nib(a & (a << 1)) + ws_nib(b & (b << 1)) + ws_nib(c & (c << 1));
            uint32_t s2 = ws_nib(a & (a << 2)) + ws_nib(b & (b << 2)) + ws_nib(c & (c << 2));
            uint32_t s3 = ws_nib(a & (a << 3)) + ws_nib(b & (b << 3)) + ws_nib(c & (c << 3));
            uint32_t s4 = ws_nib(a & (a << 4)) + ws_nib(b & (b << 4)) + ws_nib(c & (c << 4));
            b0 += (s0 & 0x0F0F0F0Fu) + ((s0 >> 4) & 0x0F0F0F0Fu);
            b1 += (s1 & 0x0F0F0F0Fu) + ((s1 >> 4) & 0x0F0F0F0Fu);
            b2 += (s2 & 0x0F0F0F0Fu) + ((s2 >> 4) & 0x0F0F0F0Fu);
            b3 += (s3 & 0x0F0F0F0Fu) + ((s3 >> 4) & 0x0F0F0F0Fu);
            b4 += (s4 & 0x0F0F0F0Fu) + ((s4 >> 4) & 0x0F0F0F0Fu);
        }
        t0 += ws_bytes(b0); t1 += ws_bytes(b1); t2 += ws_bytes(b2);
        t3 += ws_bytes(b3); t4 += ws_bytes(b4);
    }
    for (; i < n; i++) {
        uint32_t x = w[i];
        t0 += cam_popcount32(x);
        t1 += cam_popcount32(x & (x << 1));
        t2 += cam_popcount32(x & (x << 2));
        t3 += cam_popcount32(x & (x << 3));
        t4 += cam_popcount32(x & (x << 4));
    }
    out[0] = t0; out[1] = t1; out[2] = t2; out[3] = t3; out[4] = t4;
}

/* ── On-target self-test and micro-benchmark ───────────────────────────────
 * Runs on the node, in the binary that will do the measuring, because that is
 * the only place the claim actually has to hold. A host test would prove
 * something about a different compiler and a different memory system.
 *
 * ⚠ The buffers are the CALLER'S frame size, not a fixed 256 KB: the number
 * this produces is used to price the live pair loop, so it has to run on the
 * live geometry -- 2x640000 B, 64-byte aligned like the DMA buffers -- or the
 * comparison is between two different memory systems.
 *
 * BENCH_MIN/MAX only bound what a caller may ask for; nothing here assumes a
 * particular size. */
#define BENCH_MIN     (64u * 1024u)
#define BENCH_MAX     (2048u * 1024u)
#define BENCH_WORDS_FOR(n)   ((n) / 32u + 8u)

/* `ro_hash` folds the per-word raw-ones count handed to emit, in order: it is
 * what process_word() stores beside each word, and a path that put the right
 * total on the wrong words would pass every aggregate check. */
typedef struct { uint32_t *buf; uint32_t n, cap; uint32_t ro_hash; } collect_t;

static void collect_emit(uint32_t w, uint32_t ro, void *ctx)
{
    collect_t *c = (collect_t *)ctx;
    c->ro_hash = c->ro_hash * 31u + ro;
    if (c->n < c->cap) c->buf[c->n] = w;
    c->n++;
}

typedef void (*extract_fn)(const uint8_t *, const uint8_t *, uint32_t,
                           cam_pack_t *, cam_emit_fn, void *,
                           uint32_t *, uint32_t *, uint32_t *, cam_raw_t *);

static void count_emit(uint32_t w, uint32_t ro, void *ctx)
{
    (void)w; (void)ro;
    (*(volatile uint32_t *)ctx)++;   /* volatile: must not be optimised away */
}

/* A stand-in for the per-word statistics, so the benchmark can price them
 * separately from the extraction: one popcount for the bias, the mini-run sigma
 * accumulation, and the four lag popcounts the autocorrelation gate needs.
 * ⚠ It is the WORD-BY-WORD form with 64-bit counters in memory. The live path
 * batches them with locals (process_words() in camera.c), so ns_stats
 * and ns10_stats now OVER-price it; /diagjson's ms_extract is the live cost. */
typedef struct {
    uint64_t bits, ones, run_ones, run_bits;
    uint64_t ac[4];
    double   mean, m2;
    int      n;
} statsim_t;

static void stats_emit(uint32_t w, uint32_t ro, void *ctx)
{
    statsim_t *s = (statsim_t *)ctx;
    (void)ro;
    int ones = (int)cam_popcount32(w);
    s->bits += 32; s->ones += ones;
    s->run_ones += ones; s->run_bits += 32;
    if (s->run_bits >= 6400) {
        double z = (s->run_ones - 3200.0) / 40.0;
        s->n++;
        double d = z - s->mean;
        s->mean += d / s->n;
        s->m2 += d * (z - s->mean);
        s->run_ones = 0; s->run_bits = 0;
    }
    for (int L = 1; L <= 4; L++)
        s->ac[L - 1] += (uint64_t)cam_popcount32(w & (w << L));
}

static uint32_t xs32(uint32_t *s)
{
    uint32_t x = *s; x ^= x << 13; x ^= x >> 17; x ^= x << 5; return (*s = x);
}

/* One equivalence case: run both implementations over the same bytes from the
 * same starting state and compare the emitted words, the zero count, and the
 * stuck-frame verdict. `pk0`/`rw0` preset the carried state (NULL = a fresh
 * window), so a case can start mid-word or mid-mini-run like a live pair can. */
static bool case_equal_fn(extract_fn ref, extract_fn fast,
                          const uint8_t *a, const uint8_t *b, uint32_t n,
                          uint32_t *wa, uint32_t *wb, uint32_t cap, uint32_t *out_words,
                          cam_selftest_t *rep, const cam_pack_t *pk0, const cam_raw_t *rw0,
                          bool px)
{
    /* px false: `fast` computes no zero count and no pixel sum, so only the
     * stream, the monitor, the stuck verdict and the packer are compared. */
    cam_pack_t s1 = {0}, s2 = {0};
    if (pk0) { s1 = *pk0; s2 = *pk0; }
    collect_t c1 = { wa, 0, cap, 0 }, c2 = { wb, 0, cap, 0 };
    uint32_t z1 = 0, z2 = 0, a1 = 0, a2 = 0, p1 = 0, p2 = 0;
    /* The runs channel is ARMED here: it is gated at runtime, and a self-test
     * that left it off would compare two zeros and call the paths equal. */
    cam_raw_t r1 = {0}, r2 = {0};
    if (rw0) { r1 = *rw0; r2 = *rw0; }
    r1.want_runs = true; r2.want_runs = true;

    ref (a, b, n, &s1, collect_emit, &c1, &z1, &a1, &p1, &r1);
    fast(a, b, n, &s2, collect_emit, &c2, &z2, &a2, &p2, &r2);

    if (out_words) *out_words = c1.n;
    rep->ref_z = z1; rep->fast_z = z2;
    if (c1.n != c2.n || c1.n > cap) {
        rep->what = 1; rep->bad_at = c1.n; rep->ref_w = c1.n; rep->fast_w = c2.n;
        return false;
    }
    if (px && z1 != z2)              { rep->what = 2; return false; }
    /* The LSB monitor is held to the same standard as the emitted bits.
     * The bulk path derives its raw count with the byte-sum trick while the
     * reference adds one bit at a time, so this is a real comparison of two
     * different computations, not a tautology — and it is the only thing that
     * would catch the gather mask and the sum mask being confused. */
    if (r1.ones != r2.ones || r1.bits != r2.bits || r1.mr_n != r2.mr_n ||
        r1.mr_sum != r2.mr_sum || r1.mr_sumsq != r2.mr_sumsq ||
        r1.run_ones != r2.run_ones || r1.run_bits != r2.run_bits) {
        rep->what = 7;
        rep->ref_w  = (uint32_t)r1.ones;  rep->fast_w = (uint32_t)r2.ones;
        rep->bad_at = (uint32_t)r1.bits;
        return false;
    }
    /* The runs channel, held to the same standard. The reference compares one
     * bit against its predecessor; the bulk path derives four transitions at a
     * time out of a nibble and a carried bit, so this is a real comparison of
     * two different computations. The carried state is compared too — a path
     * that counted correctly but left `prev` wrong would drop or invent one
     * transition per frame pair, which no aggregate here would show. */
    if (r1.trans != r2.trans || r1.prev != r2.prev ||
        r1.have_prev != r2.have_prev) {
        rep->what = 9;
        rep->ref_w  = (uint32_t)r1.trans; rep->fast_w = (uint32_t)r2.trans;
        rep->bad_at = (uint32_t)r1.bits;
        return false;
    }
    /* Emitted words ARE the LSBs, so ones in the monitor and popcount of the
     * words must agree. Remainder sits in the packer. */
    {
        uint64_t emitted = 0;
        for (uint32_t i = 0; i < c1.n; i++) emitted += cam_popcount32(wa[i]);
        emitted += cam_popcount32(s1.bitacc);
        /* A preset partial word is emitted too, but its bits were never this
         * call's pixels; a preset monitor starts from its own count. */
        emitted -= pk0 ? cam_popcount32(pk0->bitacc) : 0u;
        if (emitted != r1.ones - (rw0 ? rw0->ones : 0u)) {
            rep->what = 8;
            rep->ref_w = (uint32_t)emitted; rep->fast_w = (uint32_t)r1.ones;
            return false;
        }
    }
    /* The pixel sum feeds mean_px, so it is held to the same standard as the
     * bits: exactly equal. */
    if (px && p1 != p2) { rep->what = 6; rep->ref_w = p1; rep->fast_w = p2; return false; }
    if ((a1 != 0) != (a2 != 0))      { rep->what = 3; return false; }
    if (s1.bitacc != s2.bitacc || s1.bitacc_n != s2.bitacc_n) {
        rep->what = 4; rep->ref_w = s1.bitacc; rep->fast_w = s2.bitacc;
        rep->bad_at = (uint32_t)s1.bitacc_n;
        return false;
    }
    for (uint32_t i = 0; i < c1.n; i++)
        if (wa[i] != wb[i]) {
            rep->what = 5; rep->bad_at = i; rep->ref_w = wa[i]; rep->fast_w = wb[i];
            return false;
        }
    if (c1.ro_hash != c2.ro_hash) {
        rep->what = 10; rep->ref_w = c1.ro_hash; rep->fast_w = c2.ro_hash;
        return false;
    }
    return true;
}

static bool case_equal(const uint8_t *a, const uint8_t *b, uint32_t n,
                       uint32_t *wa, uint32_t *wb, uint32_t cap, uint32_t *out_words,
                       cam_selftest_t *rep)
{
    return case_equal_fn(cam_extract_ref, cam_extract_fast, a, b, n,
                         wa, wb, cap, out_words, rep, NULL, NULL, true);
}

/* The RAW10 cases. Each one exists for a path of cam_extract_raw10_fast():
 *   1 the live shape — bulk steps, 2 bytes of remainder, a 2-group tail;
 *   2 identical frames — every pixel zero, stuck;
 *   3 one bit flipped in one byte — the stuck verdict turns on a single pixel;
 *   4 203 groups — a 3-group tail;
 *   5 frames misaligned against each other — the step never becomes legal,
 *     the whole call runs group by group;
 *   6 a mini-run 10 bits from closing, a carried runs bit — every 200th step
 *     splits at the boundary, the first transition is prev^first;
 *   7 a half-packed word (4 bits) and a frame one byte past alignment — three
 *     prologue groups, then the step, then the tail.
 * Returns the 1-based failing case, 0 if all agree. */
static int r10_cases(extract_fn F, bool px,
                     uint8_t *a, uint8_t *b, uint32_t bytes, uint32_t *wa, uint32_t *wb,
                     uint32_t cap, cam_selftest_t *rep, int *ncases)
{
    extract_fn R = cam_extract_raw10_ref;
    uint32_t w;
    int c = 0;

    uint8_t *b_save = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    *ncases = 0;
    if (!b_save) return -1;
    memcpy(b_save, b, bytes);

    c++; if (!case_equal_fn(R, F, a, b, bytes, wa, wb, cap, &w, rep, NULL, NULL, px)) goto fail;
    memcpy(b, a, bytes);
    c++; if (!case_equal_fn(R, F, a, b, bytes, wa, wb, cap, &w, rep, NULL, NULL, px)) goto fail;
    b[bytes / 3] ^= 1u;
    c++; if (!case_equal_fn(R, F, a, b, bytes, wa, wb, cap, &w, rep, NULL, NULL, px)) goto fail;
    memcpy(b, b_save, bytes);

    c++; if (!case_equal_fn(R, F, a, b, 1015, wa, wb, cap, &w, rep, NULL, NULL, px)) goto fail;
    c++; if (!case_equal_fn(R, F, a + 1, b + 3, 4095, wa, wb, cap, &w, rep, NULL, NULL, px)) goto fail;
    {
        cam_raw_t rw0 = {0};
        rw0.run_bits = CAM_RAW_MINIRUN_BITS - 10; rw0.run_ones = 5;
        rw0.prev = 1; rw0.have_prev = true;
        c++; if (!case_equal_fn(R, F, a, b, bytes, wa, wb, cap, &w, rep, NULL, &rw0, px)) goto fail;
    }
    {
        cam_pack_t pk0 = { .bitacc = 0xAu, .bitacc_n = 4 };
        c++; if (!case_equal_fn(R, F, a + 1, b + 1, 100003, wa, wb, cap, &w, rep, &pk0, NULL, px)) goto fail;
    }
    heap_caps_free(b_save);
    *ncases = c;
    return 0;
fail:
    memcpy(b, b_save, bytes);
    heap_caps_free(b_save);
    *ncases = c;
    return c;
}

bool cam_extract_selftest(cam_selftest_t *out, uint32_t bytes)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));

    if (bytes < BENCH_MIN) bytes = BENCH_MIN;
    if (bytes > BENCH_MAX) bytes = BENCH_MAX;
    bytes &= ~63u;                       /* whole cache lines, like a frame */
    const uint32_t BENCH_BYTES = bytes;
    const uint32_t BENCH_WORDS = BENCH_WORDS_FOR(BENCH_BYTES);
    out->bench_bytes = BENCH_BYTES;

    /* 64-byte aligned, matching the V4L2 capture buffers. Unaligned starts would
     * send the fast path through its byte-wise prologue and price a loop the
     * live one never runs. */
    uint8_t  *a  = heap_caps_aligned_alloc(64, BENCH_BYTES, MALLOC_CAP_SPIRAM);
    uint8_t  *b  = heap_caps_aligned_alloc(64, BENCH_BYTES, MALLOC_CAP_SPIRAM);
    uint32_t *wa = heap_caps_aligned_alloc(64, BENCH_WORDS * 4, MALLOC_CAP_SPIRAM);
    uint32_t *wb = heap_caps_aligned_alloc(64, BENCH_WORDS * 4, MALLOC_CAP_SPIRAM);
    if (!a || !b || !wa || !wb) {
        heap_caps_free(a); heap_caps_free(b);
        heap_caps_free(wa); heap_caps_free(wb);
        return false;
    }

    /* Realistic content: a dark frame plus a small independent perturbation, so
     * some pixels come out with diff == 0 like the real source does. A
     * uniform-random pair would exercise the zero-byte counter far less than
     * the instrument actually does. */
    uint32_t rs = 0x1234567u;
    for (uint32_t i = 0; i < BENCH_BYTES; i++) {
        uint32_t r = xs32(&rs);
        a[i] = (uint8_t)(16 + (r & 7));
        b[i] = (uint8_t)(a[i] + (int)((r >> 8) % 5) - 2);
    }

    /* ── popcount equivalence ──────────────────────────────────────────────
     * Every 32-bit value would be 4,3e9 iterations; this walks the structured
     * cases that break SWAR implementations (each single bit, each byte
     * boundary, all-ones, alternating masks) and then a pseudo-random sweep. */
    out->popcount_ok = true;
    out->popcount_n  = 0;
    {
        uint32_t rs2 = 0xC0FFEEu;
        for (uint32_t t = 0; t < 200000u && out->popcount_ok; t++) {
            uint32_t v;
            if (t < 32)        v = 1u << t;
            else if (t < 64)   v = 0xFFFFFFFFu >> (t - 32);
            else if (t < 96)   v = 0xFFFFFFFFu << (t - 64);
            else if (t == 96)  v = 0u;
            else if (t == 97)  v = 0xFFFFFFFFu;
            else if (t == 98)  v = 0xAAAAAAAAu;
            else if (t == 99)  v = 0x55555555u;
            else               v = xs32(&rs2);
            out->popcount_n++;
            if (cam_popcount32(v) != (uint32_t)__builtin_popcount(v)) {
                out->popcount_ok  = false;
                out->popcount_bad = v;
            }
        }
    }

    int cases = 0, failed = 0;
    uint32_t words = 0, w;

    /* 1: the real shape. */
    cases++; if (!case_equal(a, b, BENCH_BYTES, wa, wb, BENCH_WORDS, &w, out)) failed = cases;
    words = w;
    /* 2: identical frames -- the stuck-frame path, and every diff zero. */
    memcpy(b, a, BENCH_BYTES);
    cases++; if (!failed && !case_equal(a, b, BENCH_BYTES, wa, wb, BENCH_WORDS, &w, out)) failed = cases;
    /* 3: a single differing byte, so the stuck verdict must flip on one pixel. */
    b[BENCH_BYTES / 3] ^= 1u;
    cases++; if (!failed && !case_equal(a, b, BENCH_BYTES, wa, wb, BENCH_WORDS, &w, out)) failed = cases;
    /* 4/5: lengths that are NOT a multiple of 4, to exercise prologue and tail. */
    for (uint32_t i = 0; i < BENCH_BYTES; i++) b[i] = (uint8_t)(a[i] + (xs32(&rs) & 3u) - 1u);
    cases++; if (!failed && !case_equal(a, b, 1023, wa, wb, BENCH_WORDS, &w, out)) failed = cases;
    cases++; if (!failed && !case_equal(a + 1, b + 3, 4095, wa, wb, BENCH_WORDS, &w, out)) failed = cases;

    out->cases = cases;
    out->failed_case = failed;
    out->equal = (failed == 0) && out->popcount_ok;
    out->words = words;

    /* RAW10 on the same buffers, its own report so a RAW8 failure above keeps
     * its diagnostics. */
    {
        cam_selftest_t rr;
        memset(&rr, 0, sizeof(rr));
        int n10 = 0;
        int f10 = r10_cases(cam_extract_raw10_fast, true,
                            a, b, BENCH_BYTES, wa, wb, BENCH_WORDS, &rr, &n10);
        out->r10_cases       = n10;
        out->r10_failed_case = f10;
        out->r10_equal       = (f10 == 0) && out->popcount_ok;
        out->r10_what        = rr.what;
        out->r10_bad_at      = rr.bad_at;
        out->r10_ref_w       = rr.ref_w;
        out->r10_fast_w      = rr.fast_w;

        /* The LSB-only path (the live IMX219 extractor): same cases, without
         * the zero count and the pixel sum it does not compute. */
        memset(&rr, 0, sizeof(rr));
        n10 = 0;
        f10 = r10_cases(cam_extract_raw10_lsb, false,
                        a, b, BENCH_BYTES, wa, wb, BENCH_WORDS, &rr, &n10);
        out->r10l_failed_case = f10;
        out->r10l_equal       = (f10 == 0) && out->popcount_ok;
        out->r10l_what        = rr.what;
    }

    /* ── Benchmark. Same bytes, same order, three passes each; the median of a
     * three-run min is overkill here because the buffers do not move. */
    const uint32_t N = BENCH_BYTES;
    int64_t t0;
    volatile uint32_t sink = 0;
    cam_pack_t st;
    uint32_t z, an, ps;

    t0 = esp_timer_get_time();
    { uint32_t o = 0;
      for (uint32_t i = 0; i + 4 <= N; i += 4) {
          uint32_t x, y; memcpy(&x, a + i, 4); memcpy(&y, b + i, 4); o |= x ^ y;
      }
      sink = o; }
    out->ns_read = (float)((esp_timer_get_time() - t0) * 1000.0 / N);

    st = (cam_pack_t){0}; z = 0; an = 0; sink = 0;
    t0 = esp_timer_get_time();
    cam_extract_ref(a, b, N, &st, count_emit, (void *)&sink, &z, &an, &ps, NULL);
    out->ns_ref = (float)((esp_timer_get_time() - t0) * 1000.0 / N);

    st = (cam_pack_t){0}; z = 0; an = 0; sink = 0;
    t0 = esp_timer_get_time();
    cam_extract_fast(a, b, N, &st, count_emit, (void *)&sink, &z, &an, &ps, NULL);
    out->ns_fast = (float)((esp_timer_get_time() - t0) * 1000.0 / N);

    /* The LSB monitor priced on its own, against ns_fast directly above.
     * It is the only number that says whether the monitor may stay always-on
     * or has to be gated to calibration and idle: the extraction loop is
     * compute-bound under measurement load, so a cost here is a cost in
     * the loaded bit rate, and nowhere is it visible at idle. */
    { cam_raw_t rw; memset(&rw, 0, sizeof(rw));
      st = (cam_pack_t){0}; z = 0; an = 0; sink = 0;
      t0 = esp_timer_get_time();
      cam_extract_fast(a, b, N, &st, count_emit, (void *)&sink, &z, &an, &ps, &rw);
      out->ns_raw = (float)((esp_timer_get_time() - t0) * 1000.0 / N);
      sink = (uint32_t)rw.ones; }

    { statsim_t ss; memset(&ss, 0, sizeof(ss));
      st = (cam_pack_t){0}; z = 0; an = 0;
      t0 = esp_timer_get_time();
      cam_extract_fast(a, b, N, &st, stats_emit, &ss, &z, &an, &ps, NULL);
      out->ns_stats = (float)((esp_timer_get_time() - t0) * 1000.0 / N);
      sink = (uint32_t)ss.ones; }

    /* RAW10, monitor on as it runs live, per BYTE like ns_read. */
    { cam_raw_t rw; memset(&rw, 0, sizeof(rw));
      st = (cam_pack_t){0}; z = 0; an = 0; sink = 0;
      t0 = esp_timer_get_time();
      cam_extract_raw10_ref(a, b, N, &st, count_emit, (void *)&sink, &z, &an, &ps, &rw);
      out->ns10_ref = (float)((esp_timer_get_time() - t0) * 1000.0 / N);

      memset(&rw, 0, sizeof(rw));
      st = (cam_pack_t){0}; z = 0; an = 0; sink = 0;
      t0 = esp_timer_get_time();
      cam_extract_raw10_fast(a, b, N, &st, count_emit, (void *)&sink, &z, &an, &ps, &rw);
      out->ns10_fast = (float)((esp_timer_get_time() - t0) * 1000.0 / N);

      memset(&rw, 0, sizeof(rw));
      st = (cam_pack_t){0}; z = 0; an = 0; sink = 0;
      t0 = esp_timer_get_time();
      cam_extract_raw10_lsb(a, b, N, &st, count_emit, (void *)&sink, &z, &an, &ps, &rw);
      out->ns10_lsb = (float)((esp_timer_get_time() - t0) * 1000.0 / N);

      statsim_t ss; memset(&ss, 0, sizeof(ss));
      memset(&rw, 0, sizeof(rw));
      st = (cam_pack_t){0}; z = 0; an = 0;
      t0 = esp_timer_get_time();
      cam_extract_raw10_fast(a, b, N, &st, stats_emit, &ss, &z, &an, &ps, &rw);
      out->ns10_stats = (float)((esp_timer_get_time() - t0) * 1000.0 / N);
      sink = (uint32_t)ss.ones; }

    /* ── Cache autoload experiment  ──────────────────────────────────
     * The L1 DCache and the L2 cache can prefetch ("autoload") the following
     * lines of an address section on their own. The live path arms it per pair
     * (cam_autoload_arm() in camera.c) and stays off the registers while this
     * runs; here it is priced on the bench buffers. Nine registers per level
     * (CTRL, then four ADDR/SIZE pairs), saved and written back exactly. */
    {
        const uint32_t base[2] = { CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG,
                                   CACHE_L2_CACHE_AUTOLOAD_CTRL_REG };
        uint32_t saved[2][9];
        for (int l = 0; l < 2; l++)
            for (int i = 0; i < 9; i++) saved[l][i] = REG_READ(base[l] + 4 * i);
        out->al_l1_ctrl = saved[0][0];
        out->al_l2_ctrl = saved[1][0];

        /* ⚠ No run with the L2 alone (m = 0, its results stay 0): it is the
         * suspect for a state that slows every later extraction by a third to
         * a half and survives esp_restart(), until the board loses power. */
        for (int m = 1; m < 3; m++) {                 /* 1 L1, 2 both */
            for (int l = 0; l < 2; l++) {
                bool on = (m == 2) || (l == 0);
                if (!on) continue;
                REG_WRITE(base[l], 0);
                REG_WRITE(base[l] + 4,  (uint32_t)a); REG_WRITE(base[l] + 8,  N);
                REG_WRITE(base[l] + 12, (uint32_t)b); REG_WRITE(base[l] + 16, N);
                /* ENA | ascending | miss+hit trigger | sections 0,1 | gid kept */
                REG_WRITE(base[l], 1u | (2u << 3) | (1u << 8) | (1u << 9) |
                                   (saved[l][0] & (0xFu << 12)));
            }

            t0 = esp_timer_get_time();
            { uint32_t o = 0;
              for (uint32_t i = 0; i + 4 <= N; i += 4) {
                  uint32_t x, y; memcpy(&x, a + i, 4); memcpy(&y, b + i, 4); o |= x ^ y;
              }
              sink = o; }
            out->ns_read_al[m] = (float)((esp_timer_get_time() - t0) * 1000.0 / N);

            cam_raw_t rw; memset(&rw, 0, sizeof(rw));
            st = (cam_pack_t){0}; z = 0; an = 0; sink = 0;
            t0 = esp_timer_get_time();
            cam_extract_raw10_fast(a, b, N, &st, count_emit, (void *)&sink, &z, &an, &ps, &rw);
            out->ns10_fast_al[m] = (float)((esp_timer_get_time() - t0) * 1000.0 / N);

            memset(&rw, 0, sizeof(rw));
            st = (cam_pack_t){0}; z = 0; an = 0; sink = 0;
            t0 = esp_timer_get_time();
            cam_extract_raw10_lsb(a, b, N, &st, count_emit, (void *)&sink, &z, &an, &ps, &rw);
            out->ns10_lsb_al[m] = (float)((esp_timer_get_time() - t0) * 1000.0 / N);

            for (int l = 0; l < 2; l++) {             /* restore, CTRL last */
                REG_WRITE(base[l], saved[l][0] & ~1u);
                for (int i = 1; i < 9; i++) REG_WRITE(base[l] + 4 * i, saved[l][i]);
                REG_WRITE(base[l], saved[l][0]);
            }
        }
    }

    /* ── Word statistics: equality on every length, then the price on a batch
     * in internal RAM, as live (s_wb). */
    {
        static uint32_t wbuf[256];
        out->ws_equal = true;
        for (int pat = 0; pat < 3 && out->ws_equal; pat++) {
            for (uint32_t i = 0; i < 256; i++)
                wbuf[i] = pat == 0 ? xs32(&rs) : pat == 1 ? 0xFFFFFFFFu : 0u;
            for (uint32_t len = 0; len <= 200; len++) {
                uint32_t r[5], f[5];
                cam_words_stats_ref(wbuf + (len & 7), len, r);
                cam_words_stats    (wbuf + (len & 7), len, f);
                if (memcmp(r, f, sizeof(r)) != 0) {
                    out->ws_equal = false; out->ws_bad_n = len; break;
                }
            }
        }
        for (uint32_t i = 0; i < 256; i++) wbuf[i] = xs32(&rs);
        enum { WS_REPS = 2000, WS_N = 64 };
        uint32_t o[5], acc = 0;
        t0 = esp_timer_get_time();
        for (int r = 0; r < WS_REPS; r++) { wbuf[0] = (uint32_t)r; cam_words_stats_ref(wbuf, WS_N, o); acc += o[r % 5]; }
        out->ns_ws_ref = (float)((esp_timer_get_time() - t0) * 1000.0 / (WS_REPS * WS_N));
        t0 = esp_timer_get_time();
        for (int r = 0; r < WS_REPS; r++) { wbuf[0] = (uint32_t)r; cam_words_stats(wbuf, WS_N, o); acc += o[r % 5]; }
        out->ns_ws = (float)((esp_timer_get_time() - t0) * 1000.0 / (WS_REPS * WS_N));
        sink = acc;
    }

    (void)sink;
    out->ran = true;
    heap_caps_free(a); heap_caps_free(b); heap_caps_free(wa); heap_caps_free(wb);
    return true;
}

/* ── BITSCAN (see extract.h) ─────────────────────────────────────────────── */
static void bs_flush_words(cam_bitscan_t *s, const uint32_t *w)
{
    const bool cross = s->words > 0;
    for (int k = 0; k < s->nbits; k++) {
        cam_bs_bit_t *x = &s->b[k];
        uint32_t v = w[k];
        uint32_t pop = cam_popcount32(v);
        x->ones     += pop;
        x->run_ones += pop;
        x->trans    += cam_popcount32((v ^ (v >> 1)) & 0x7FFFFFFFu)
                     + (cross ? ((v >> 31) ^ x->prev) : 0u);
        x->prev      = v & 1u;
        for (int L = 1; L <= 4; L++) {
            x->ac_both1[L - 1] += cam_popcount32(v & (v << L));
            x->ac_pairs[L - 1] += 32u - (uint32_t)L;
        }
        x->both0 += cam_popcount32(v & w[0]);
    }
    s->words++;
    if (++s->run_words == CAM_RAW_MINIRUN_BITS / 32u) {
        for (int k = 0; k < s->nbits; k++) {
            cam_bs_bit_t *x = &s->b[k];
            uint64_t o = x->run_ones;
            x->mr_sum += o; x->mr_sumsq += o * o; x->mr_n++;
            x->run_ones = 0;
        }
        s->run_words = 0;
    }
}

void cam_bitscan_pair(cam_bitscan_t *s, const uint8_t *a, const uint8_t *b,
                      uint32_t n, bool packed_raw10)
{
    const int      nb   = s->nbits;
    const uint32_t mask = (1u << nb) - 1u;
    const int32_t  half = 1 << (nb - 1);
    uint32_t w[CAM_BS_BITS_MAX];
    for (int k = 0; k < nb; k++) w[k] = s->b[k].w;
    uint32_t wn = s->wn;
    uint64_t zeros = 0, sq = 0, pix = 0;
    int64_t  sum = 0;

    uint32_t npx = packed_raw10 ? n / 5 * 4 : n;
    for (uint32_t i = 0; i < npx; i++) {
        uint32_t va, vb;
        if (packed_raw10) {
            uint32_t g = (i >> 2) * 5, p = i & 3u;
            va = ((uint32_t)a[g + p] << 2) | ((a[g + 4] >> (2 * p)) & 3u);
            vb = ((uint32_t)b[g + p] << 2) | ((b[g + 4] >> (2 * p)) & 3u);
        } else {
            va = a[i]; vb = b[i];
        }
        uint32_t d = (vb - va) & mask;
        int32_t  sd = (int32_t)d >= half ? (int32_t)d - (int32_t)(mask + 1u) : (int32_t)d;
        zeros += (d == 0);
        sum   += sd;
        sq    += (uint64_t)((int64_t)sd * sd);
        for (int k = 0; k < nb; k++) w[k] = (w[k] << 1) | ((d >> k) & 1u);
        if (++wn == 32) { bs_flush_words(s, w); wn = 0; }
    }
    pix = npx;
    for (int k = 0; k < nb; k++) s->b[k].w = w[k];
    s->wn = wn;
    s->pixels += pix; s->zeros += zeros;
    s->d_sum  += sum; s->d_sumsq += sq;
    s->pairs++;
}
