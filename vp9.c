/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Copyright (C) 2026 theofficialgman
 */
#include "vp9.h"
#include <string.h>

/* The specification's default probabilities, as a nvdec_vp9EntropyProbs_t */
static const uint8_t defaults[] = {
#include "vp9_defaults.h"
};
_Static_assert(sizeof(defaults) == sizeof(nvdec_vp9EntropyProbs_t), "vp9_defaults.h has the wrong size");
#define DEFAULTS ((const nvdec_vp9EntropyProbs_t *)defaults)

#define EACH(i, n) for (int i = 0; i < (n); i++)

/* ---- uncompressed header ---- */

struct reader { const uint8_t *p; uint32_t at, end; };

static uint32_t u(struct reader *r, int n)
{
    uint32_t v = 0;
    for (; n--; r->at++)
        v = v << 1 | (r->at < r->end ? r->p[r->at >> 3] >> (7 - (r->at & 7)) & 1 : 0);
    return v;
}

static int su(struct reader *r, int n)
{
    int v = u(r, n);
    return u(r, 1) ? -v : v;
}

static void frame_size(struct reader *r)
{
    u(r, 32);
}

static void render_size(struct reader *r)
{
    if (u(r, 1))
        u(r, 32);
}

#define SYNC_CODE 0x498342

int vp9_read_header(struct vp9_state *s, struct vp9_frame *f, const uint8_t *header, uint32_t size,
                    uint32_t width, uint32_t height, nvdec_vp9_pic_s *t, uint16_t tiles[VP9_TILES])
{
    static const uint8_t feature_bits[] = { 8, 6, 2, 0 };
    struct reader r = { header, 0, size * 8 };
    uint32_t cols = (width + 63) / 64, rows = (height + 63) / 64, max;
    uint8_t *bias = f->sign_bias;

    memset(f, 0, sizeof(*f));
    memset(t, 0, sizeof(*t));
    memset(tiles, 0, VP9_TILES * sizeof(*tiles));

    /* marker 2, profile 0, no "show existing frame" */
    if (u(&r, 5) != 0x10)
        return -1;
    f->key       = !u(&r, 1);
    f->show      = u(&r, 1);
    f->error_res = u(&r, 1);
    if (f->key) {
        if (u(&r, 24) != SYNC_CODE || u(&r, 3) == 7)
            return -1;
        u(&r, 1); /* colour range */
        frame_size(&r);
        render_size(&r);
    } else {
        f->intra_only    = f->show ? 0 : u(&r, 1);
        f->reset_context = f->error_res ? 0 : u(&r, 2);
        if (f->intra_only) {
            if (u(&r, 24) != SYNC_CODE)
                return -1;
            u(&r, 8);
            frame_size(&r);
            render_size(&r);
        } else {
            int found = 0;
            u(&r, 8);
            for (int i = 1; i < 4; i++) {
                u(&r, 3);
                bias[i] = u(&r, 1);
            }
            for (int i = 0; i < 3 && !found; i++)
                found = u(&r, 1);
            if (!found)
                frame_size(&r);
            render_size(&r);
            f->high_precision_mv = u(&r, 1);
            f->interp = u(&r, 1) ? VP9_SWITCHABLE : u(&r, 2);
        }
    }
    f->refresh_context = f->error_res ? 0 : u(&r, 1);
    f->parallel        = f->error_res ? 1 : u(&r, 1);
    f->context         = u(&r, 2);

    if (f->key || f->intra_only || f->error_res) {
        static const int8_t deltas[] = { 1, 0, -1, -1 };
        memcpy(s->ref_deltas, deltas, sizeof(deltas));
        memset(s->mode_deltas, 0, sizeof(s->mode_deltas));
        memset(s->enabled, 0, sizeof(s->enabled));
        memset(s->value, 0, sizeof(s->value));
        s->absolute = 0;
    }

    t->loopFilterLevel     = u(&r, 6);
    t->loopFilterSharpness = u(&r, 3);
    t->modeRefLfEnabled    = u(&r, 1);
    if (t->modeRefLfEnabled && u(&r, 1)) {
        EACH(i, 4) if (u(&r, 1)) s->ref_deltas[i] = su(&r, 6);
        EACH(i, 2) if (u(&r, 1)) s->mode_deltas[i] = su(&r, 6);
    }
    memcpy(t->mbRefLfDelta, s->ref_deltas, 4);
    memcpy(t->mbModeLfDelta, s->mode_deltas, 2);

    t->qpYAc  = u(&r, 8);
    t->qpYDc  = u(&r, 1) ? su(&r, 4) : 0;
    t->qpChDc = u(&r, 1) ? su(&r, 4) : 0;
    t->qpChAc = u(&r, 1) ? su(&r, 4) : 0;
    f->lossless = !t->qpYAc && !t->qpYDc && !t->qpChDc && !t->qpChAc;

    memset(f->tree_probs, 255, sizeof(f->tree_probs));
    memset(f->pred_probs, 255, sizeof(f->pred_probs));
    if ((t->segmentEnabled = u(&r, 1))) {
        if ((t->segmentMapUpdate = u(&r, 1))) {
            EACH(i, 7) if (u(&r, 1)) f->tree_probs[i] = u(&r, 8);
            if ((t->segmentMapTemporalUpdate = u(&r, 1)))
                EACH(i, 3) if (u(&r, 1)) f->pred_probs[i] = u(&r, 8);
        }
        if (u(&r, 1)) {
            s->absolute = u(&r, 1);
            EACH(i, 8) EACH(j, 4) {
                s->value[i][j] = 0;
                if ((s->enabled[i][j] = u(&r, 1)))
                    s->value[i][j] = j < 2 ? su(&r, feature_bits[j]) : (int)u(&r, feature_bits[j]);
            }
        }
        t->segmentFeatureMode = s->absolute;
        memcpy(t->segmentFeatureEnable, s->enabled, sizeof(s->enabled));
        memcpy(t->segmentFeatureData, s->value, sizeof(s->value));
    }

    while (64u << t->log2_tile_columns < cols)
        t->log2_tile_columns++;
    for (max = 1; cols >> max >= 4; max++)
        ;
    for (max--; (uint32_t)t->log2_tile_columns < max && u(&r, 1);)
        t->log2_tile_columns++;
    if (u(&r, 1))
        t->log2_tile_rows = 1 + u(&r, 1);
    u(&r, 16); /* size of the compressed header */
    if (r.at > r.end || !cols || !rows)
        return -1;

    uint16_t *z = tiles;
    for (uint32_t i = 0; i < 1u << t->log2_tile_rows; i++)
        for (uint32_t j = 0; j < 1u << t->log2_tile_columns; j++) {
            *z++ = (cols * (j + 1) >> t->log2_tile_columns) - (cols * j >> t->log2_tile_columns);
            *z++ = (rows * (i + 1) >> t->log2_tile_rows) - (rows * i >> t->log2_tile_rows);
        }
    tiles[0x37a] = 9;
    tiles[0x37b] = 1;

    t->width                   = width;
    t->height                  = height;
    t->keyFrame                = f->key;
    t->intraOnly               = f->intra_only;
    t->errorResilient          = f->error_res;
    t->lossless                = f->lossless;
    t->allow_high_precision_mv = f->high_precision_mv;
    t->mcomp_filter_type       = f->interp;
    memcpy(t->refFrameSignBias, bias, 4);
    if (bias[1] != bias[2] || bias[1] != bias[3]) {
        int fixed = bias[1] == bias[2] ? 3 : bias[1] == bias[3] ? 2 : 1;
        t->comp_fixed_ref  = fixed;
        t->comp_var_ref[0] = fixed == 1 ? 2 : 1;
        t->comp_var_ref[1] = fixed == 3 ? 2 : 3;
    }
    return (r.at + 7) / 8;
}

/* ---- bool decoder ---- */

struct bits { const uint8_t *p, *end; uint64_t value; int count; uint32_t range; int over; };

static int get(struct bits *b, int prob)
{
    uint32_t split = 1 + (((b->range - 1) * prob) >> 8);
    int bit;

    while (b->count < 8) { /* value holds count valid bits */
        b->value = b->value << 8 | (b->p < b->end ? *b->p : 0);
        b->over += b->p >= b->end;
        b->p++;
        b->count += 8;
    }
    uint64_t big = (uint64_t)split << (b->count - 8);
    if ((bit = b->value >= big)) {
        b->value -= big;
        b->range -= split;
    } else {
        b->range = split;
    }
    while (b->range < 128) {
        b->range <<= 1;
        b->count--;
    }
    return bit;
}

static int literal(struct bits *b, int n)
{
    int v = 0;
    while (n--)
        v = v << 1 | get(b, 128);
    return v;
}

static int recenter(int v, int m)
{
    return v > 2 * m ? v : v & 1 ? m - ((v + 1) >> 1) : m + (v >> 1);
}

static void update(struct bits *b, uint8_t *p)
{
    int d, m = *p;

    if (!get(b, 252))
        return;
    if (!get(b, 128))
        d = literal(b, 4);
    else if (!get(b, 128))
        d = literal(b, 4) + 16;
    else if (!get(b, 128))
        d = literal(b, 5) + 32;
    else {
        d = literal(b, 7);
        d = d < 65 ? d + 64 : (d << 1) - 1 + get(b, 128);
    }
    /* the first 20 codes are coarse steps over the whole range, the others fill the gaps */
    if (d < 20)
        d = 7 + 13 * d;
    else
        d = d - 19 + (d - 14) / 12;
    if (d > 254)
        d = 253;
    m--;
    *p = 1 + (2 * m <= 254 ? recenter(d, m) : 254 - recenter(d, 254 - m));
}

static void update_mv(struct bits *b, uint8_t *p)
{
    if (get(b, 252))
        *p = literal(b, 7) << 1 | 1;
}

typedef uint8_t coef_probs[2][2][6][6][4];

static coef_probs *coefs(vp9_probs *p, int tx)
{
    return tx == 0 ? &p->probCoeffs : tx == 1 ? &p->probCoeffs8x8 : tx == 2 ? &p->probCoeffs16x16 : &p->probCoeffs32x32;
}

static int read_compressed(struct vp9_frame *f, const uint8_t *data, uint32_t size)
{
    static const uint8_t max_tx[] = { 0, 1, 2, 3, 3 };
    struct bits b = { data, data + size, 0, 0, 255, 0 };
    vp9_probs *p = &f->probs;

    if (!size || get(&b, 128))
        return -1;

    f->tx_mode = 0;
    if (!f->lossless) {
        f->tx_mode = literal(&b, 2);
        if (f->tx_mode == 3)
            f->tx_mode += literal(&b, 1);
    }
    if (f->tx_mode == VP9_TX_SELECT) {
        EACH(i, 2) update(&b, &p->tx8x8_prob[i][0]);
        EACH(i, 2) EACH(j, 2) update(&b, &p->tx16x16_prob[i][j]);
        EACH(i, 2) EACH(j, 3) update(&b, &p->tx32x32_prob[i][j]);
    }

    EACH(tx, max_tx[f->tx_mode] + 1) {
        if (!literal(&b, 1))
            continue;
        EACH(i, 2) EACH(j, 2) EACH(k, 6) EACH(l, k ? 6 : 3) EACH(m, 3)
            update(&b, &(*coefs(p, tx))[i][j][k][l][m]);
    }
    EACH(i, 3) update(&b, &p->mbskip_probs[i]);

    f->ref_mode = VP9_SINGLE_REF;
    if (!f->key && !f->intra_only) {
        EACH(i, 7) EACH(j, 3) update(&b, &p->inter_mode_prob[i][j]);
        if (f->interp == VP9_SWITCHABLE)
            EACH(i, 4) EACH(j, 2) update(&b, &p->switchable_interp_prob[i][j]);
        EACH(i, 4) update(&b, &p->intra_inter_prob[i]);

        if (f->sign_bias[2] != f->sign_bias[1] || f->sign_bias[3] != f->sign_bias[1])
            if (literal(&b, 1))
                f->ref_mode = literal(&b, 1) ? VP9_REF_SELECT : VP9_COMPOUND_REF;
        if (f->ref_mode == VP9_REF_SELECT)
            EACH(i, 5) update(&b, &p->comp_inter_prob[i]);
        if (f->ref_mode != VP9_COMPOUND_REF)
            EACH(i, 5) EACH(j, 2) update(&b, &p->single_ref_prob[i][j]);
        if (f->ref_mode != VP9_SINGLE_REF)
            EACH(i, 5) update(&b, &p->comp_ref_prob[i]);

        EACH(i, 4) EACH(j, 9) update(&b, j < 8 ? &p->sb_ymode_prob[i][j] : &p->sb_ymode_probB[i][0]);
        EACH(i, 16) EACH(j, 3) update(&b, &p->partition_prob[1][i][j]);

        nvdec_nmv_context *mv = &p->nmvc;
        EACH(i, 3) update_mv(&b, &mv->joints[i]);
        EACH(i, 2) {
            update_mv(&b, &mv->sign[i]);
            EACH(j, 10) update_mv(&b, &mv->classes[i][j]);
            update_mv(&b, &mv->class0[i][0]);
            EACH(j, 10) update_mv(&b, &mv->bits[i][j]);
        }
        EACH(i, 2) {
            EACH(j, 2) EACH(k, 3) update_mv(&b, &mv->class0_fp[i][j][k]);
            EACH(k, 3) update_mv(&b, &mv->fp[i][k]);
        }
        if (f->high_precision_mv)
            EACH(i, 2) {
                update_mv(&b, &mv->class0_hp[i]);
                update_mv(&b, &mv->hp[i]);
            }
    }
    return b.over > 8 ? -1 : 0;
}

int vp9_begin(struct vp9_state *s, struct vp9_frame *f, const uint8_t *header, uint32_t size)
{
    if (f->key || f->error_res || (f->intra_only && f->reset_context == 3))
        EACH(i, 4) s->context[i] = DEFAULTS->a;
    else if (f->intra_only && f->reset_context == 2)
        s->context[f->context & 3] = DEFAULTS->a;
    if (f->key || f->error_res || f->intra_only)
        f->context = 0;
    f->context &= 3;
    f->probs = s->context[f->context];
    return read_compressed(f, header, size);
}

int vp9_adapts(const struct vp9_frame *f)
{
    return f->refresh_context && !f->error_res && !f->parallel;
}

/* ---- backward adaptation ---- */

static uint8_t merge(uint8_t pre, uint32_t c0, uint32_t c1, uint32_t saturate, uint32_t rate)
{
    uint64_t den = (uint64_t)c0 + c1;
    uint32_t p, w;

    if (!den)
        return pre;
    p = ((uint64_t)c0 * 256 + (den >> 1)) / den;
    p = p < 1 ? 1 : p > 255 ? 255 : p;
    w = rate * (den < saturate ? (uint32_t)den : saturate) / saturate;
    return (pre * (256 - w) + p * w + 128) >> 8;
}

static uint8_t mode(uint8_t pre, uint32_t c0, uint32_t c1)
{
    return merge(pre, c0, c1, 20, 128);
}

/* Trees as in the specification: positive entries are nodes, others leaves (negated) */
static uint32_t tree_counts(const int8_t *tree, int i, const uint32_t *c, uint32_t (*out)[2])
{
    uint32_t l = tree[i] <= 0 ? c[-tree[i]] : tree_counts(tree, tree[i], c, out);
    uint32_t r = tree[i + 1] <= 0 ? c[-tree[i + 1]] : tree_counts(tree, tree[i + 1], c, out);
    out[i >> 1][0] = l;
    out[i >> 1][1] = r;
    return l + r;
}

static void tree(const int8_t *t, int n, const uint32_t *c, const uint8_t *pre, uint8_t *p)
{
    uint32_t b[10][2];
    tree_counts(t, 0, c, b);
    EACH(i, n) p[i] = mode(pre[i], b[i][0], b[i][1]);
}

static const int8_t intra_tree[] = { 0, 2, -9, 4, -1, 6, 8, 12, -2, 10, -4, -5, -3, 14, -8, 16, -6, -7 };
static const int8_t tree4[]      = { 0, 2, -1, 4, -2, -3 }; /* partitions, joints, fractions */
static const int8_t tree3[]      = { 0, 2, -1, -2 };
static const int8_t class_tree[] = { 0, 2, -1, 4, 6, 8, -2, -3, 10, 12, -4, -5, -6, 14, 16, 18, -7, -8, -9, -10 };

static void intra(const uint32_t *c, const uint8_t *pre, uint8_t pre8, uint8_t *p, uint8_t *p8)
{
    uint8_t in[9], out[9];
    memcpy(in, pre, 8);
    in[8] = pre8;
    tree(intra_tree, 9, c, in, out);
    memcpy(p, out, 8);
    *p8 = out[8];
}

static void adapt(const struct vp9_state *s, struct vp9_frame *f, const nvdec_vp9EntropyCounts_t *c)
{
    const uint32_t rate = !f->key && !f->intra_only && s->last_was_key ? 128 : 112;
    vp9_probs *p = &f->probs, *q = (vp9_probs *)&s->context[f->context];
    const uint32_t (*cc[4])[2][6][6][4] = { c->countCoeffs, c->countCoeffs8x8, c->countCoeffs16x16, c->countCoeffs32x32 };

    EACH(t, 4) EACH(i, 2) EACH(j, 2) EACH(k, 6) EACH(l, k ? 6 : 3) {
        const uint32_t *n = cc[t][i][j][k][l];
        const uint8_t *pre = (*coefs(q, t))[i][j][k][l];
        uint8_t *out = (*coefs(p, t))[i][j][k][l];
        out[0] = merge(pre[0], n[3], c->countEobs[t][i][j][k][l] - n[3], 24, rate);
        out[1] = merge(pre[1], n[0], n[1] + n[2], 24, rate);
        out[2] = merge(pre[2], n[1], n[2], 24, rate);
    }
    if (f->key || f->intra_only)
        return;

#define BINARY(field, count) (p->field = mode(q->field, c->count[0], c->count[1]))
    EACH(i, 4) BINARY(intra_inter_prob[i], intra_inter_count[i]);
    EACH(i, 5) BINARY(comp_inter_prob[i], comp_inter_count[i]);
    EACH(i, 5) BINARY(comp_ref_prob[i], comp_ref_count[i]);
    EACH(i, 5) EACH(j, 2) BINARY(single_ref_prob[i][j], single_ref_count[i][j]);
    EACH(i, 3) BINARY(mbskip_probs[i], mbskip_count[i]);

    EACH(i, 7) { /* zero, nearest, near or new */
        const uint32_t (*n)[2] = c->inter_mode_counts[i];
        p->inter_mode_prob[i][0] = mode(q->inter_mode_prob[i][0], n[0][0], n[1][0] + n[2][0] + n[2][1]);
        p->inter_mode_prob[i][1] = mode(q->inter_mode_prob[i][1], n[1][0], n[2][0] + n[2][1]);
        p->inter_mode_prob[i][2] = mode(q->inter_mode_prob[i][2], n[2][0], n[2][1]);
    }
    EACH(i, 4) intra(c->sb_ymode_counts[i], q->sb_ymode_prob[i], q->sb_ymode_probB[i][0], p->sb_ymode_prob[i], p->sb_ymode_probB[i]);
    EACH(i, 10) intra(c->uv_mode_counts[i], q->uv_mode_prob[i], q->uv_mode_probB[i][0], p->uv_mode_prob[i], p->uv_mode_probB[i]);
    EACH(i, 16) tree(tree4, 3, c->partition_counts[i], q->partition_prob[1][i], p->partition_prob[1][i]);
    if (f->interp == VP9_SWITCHABLE)
        EACH(i, 4) tree(tree3, 2, c->switchable_interp_counts[i], q->switchable_interp_prob[i], p->switchable_interp_prob[i]);
    if (f->tx_mode == VP9_TX_SELECT)
        EACH(i, 2) {
            BINARY(tx8x8_prob[i][0], tx8x8_count[i]);
            tree(tree3, 2, c->tx16x16_count[i], q->tx16x16_prob[i], p->tx16x16_prob[i]);
            tree(tree4, 3, c->tx32x32_count[i], q->tx32x32_prob[i], p->tx32x32_prob[i]);
        }

    tree(tree4, 3, c->nmvcount.joints, q->nmvc.joints, p->nmvc.joints);
    EACH(i, 2) {
        BINARY(nmvc.sign[i], nmvcount.sign[i]);
        tree(class_tree, 10, c->nmvcount.classes[i], q->nmvc.classes[i], p->nmvc.classes[i]);
        BINARY(nmvc.class0[i][0], nmvcount.class0[i]);
        EACH(j, 10) BINARY(nmvc.bits[i][j], nmvcount.bits[i][j]);
        EACH(j, 2) tree(tree4, 3, c->nmvcount.class0_fp[i][j], q->nmvc.class0_fp[i][j], p->nmvc.class0_fp[i][j]);
        tree(tree4, 3, c->nmvcount.fp[i], q->nmvc.fp[i], p->nmvc.fp[i]);
        if (f->high_precision_mv) {
            BINARY(nmvc.class0_hp[i], nmvcount.class0_hp[i]);
            BINARY(nmvc.hp[i], nmvcount.hp[i]);
        }
    }
}

void vp9_end(struct vp9_state *s, struct vp9_frame *f, const nvdec_vp9EntropyCounts_t *counts)
{
    if (vp9_adapts(f))
        adapt(s, f, counts);
    if (f->refresh_context)
        s->context[f->context] = f->probs;
    s->last_was_key = f->key;
}

void vp9_fill_table(const struct vp9_frame *f, nvdec_vp9EntropyProbs_t *t)
{
    *t   = *DEFAULTS;
    t->a = f->probs;
    memcpy(t->mb_segment_tree_probs, f->tree_probs, sizeof(f->tree_probs));
    memcpy(t->segment_pred_probs, f->pred_probs, sizeof(f->pred_probs));
}
