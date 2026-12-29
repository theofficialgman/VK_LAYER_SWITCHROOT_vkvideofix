/* test only: save what NVDEC needs for each VP9 frame */
#include <stdio.h>
#include <stdbool.h>
#include "libavutil/nvdec_drv.h"
struct pocctx { int prev_show_frame; };
static const uint8_t pmconv[] = { 2, 0, 1, 3, 4, 5, 6, 8, 7, 9 };
static void nvtegra_vp9_init_probs(nvdec_vp9EntropyProbs_t *probs) {
    int i, j;

    for (i = 0; i < FF_ARRAY_ELEMS(probs->kf_bmode_prob); ++i) {
        for (j = 0; j < FF_ARRAY_ELEMS(probs->kf_bmode_prob[0]); ++j) {
            memcpy(probs->kf_bmode_prob[i][j], ff_vp9_default_kf_ymode_probs[pmconv[i]][pmconv[j]], 8);
            probs->kf_bmode_probB[i][j][0]   = ff_vp9_default_kf_ymode_probs[pmconv[i]][pmconv[j]][8];
        }
        memcpy(probs->kf_uv_mode_prob[i], ff_vp9_default_kf_uvmode_probs[pmconv[i]], 8);
        probs->kf_uv_mode_probB[i][0]   = ff_vp9_default_kf_uvmode_probs[pmconv[i]][8];
    }
}
static void nvtegra_vp9_update_probs(nvdec_vp9EntropyProbs_t *probs,
                                     VP9Context *s, bool init)
{
    ProbContext *p = &s->prob.p;

    int i, j, k, l;

    if (init) {
        memset(probs, 0, sizeof(nvdec_vp9EntropyProbs_t));
        nvtegra_vp9_init_probs(probs);
    }

    for (i = 0; i < FF_ARRAY_ELEMS(probs->ref_pred_probs); ++i)
        probs->ref_pred_probs[i] = 0;

    memcpy(probs->mb_segment_tree_probs,  s->s.h.segmentation.prob,      sizeof(probs->mb_segment_tree_probs));
    if (s->s.h.segmentation.temporal)
        memcpy(probs->segment_pred_probs, s->s.h.segmentation.pred_prob, sizeof(probs->segment_pred_probs));
    else
        memset(probs->segment_pred_probs, 0xff, sizeof(probs->segment_pred_probs));

    /* Ignored by official software: ref_scores, prob_comppred */

    for (i = 0; i < FF_ARRAY_ELEMS(probs->a.inter_mode_prob); ++i)
        memcpy(probs->a.inter_mode_prob[i], p->mv_mode[i], 3);

    memcpy(probs->a.intra_inter_prob, p->intra, sizeof(probs->a.intra_inter_prob));

    for (i = 0; i < FF_ARRAY_ELEMS(probs->a.uv_mode_prob); ++i) {
        memcpy(probs->a.uv_mode_prob[i], p->uv_mode[pmconv[i]], 8);
        probs->a.uv_mode_probB[i][0]   = p->uv_mode[pmconv[i]][8];
    }

    for (i = 0; i < FF_ARRAY_ELEMS(probs->a.tx8x8_prob); ++i) {
        memcpy(probs->a.tx8x8_prob  [i], &p->tx8p [i], 1);
        memcpy(probs->a.tx16x16_prob[i],  p->tx16p[i], 2);
        memcpy(probs->a.tx32x32_prob[i],  p->tx32p[i], 3);
    }

    for (i = 0; i < FF_ARRAY_ELEMS(probs->a.sb_ymode_prob); ++i) {
        memcpy(probs->a.sb_ymode_prob[i], p->y_mode[i], 8);
        probs->a.sb_ymode_probB[i][0]   = p->y_mode[i][8];
    }

    for (i = 0; i < 4; ++i) {
        for (j = 0; j < 4; ++j) {
            memcpy(probs->a.partition_prob[0][4*(3-i)+j],
                   &ff_vp9_default_kf_partition_probs[i][j], 3);
            memcpy(probs->a.partition_prob[1][4*(3-i)+j], &p->partition[i][j], 3);
        }
    }

    memcpy(probs->a.switchable_interp_prob, p->filter, sizeof(probs->a.switchable_interp_prob));
    memcpy(probs->a.comp_inter_prob,        p->comp,   sizeof(probs->a.comp_inter_prob));
    memcpy(probs->a.mbskip_probs,           p->skip,   sizeof(probs->a.mbskip_probs));

    memcpy(probs->a.nmvc.joints, p->mv_joint, 3);
    for (i = 0; i < FF_ARRAY_ELEMS(p->mv_comp); ++i) {
        probs->a.nmvc.sign     [i]       = p->mv_comp[i].sign;
        probs->a.nmvc.class0   [i][0]    = p->mv_comp[i].class0;
        probs->a.nmvc.class0_hp[i]       = p->mv_comp[i].class0_hp;
        probs->a.nmvc.hp       [i]       = p->mv_comp[i].hp;
        memcpy(probs->a.nmvc.fp       [i], p->mv_comp[i].fp,        3);
        memcpy(probs->a.nmvc.classes  [i], p->mv_comp[i].classes,   10);
        memcpy(probs->a.nmvc.class0_fp[i], p->mv_comp[i].class0_fp, 2 * 3);
        memcpy(probs->a.nmvc.bits     [i], p->mv_comp[i].bits,      10);
    }

    memcpy(probs->a.single_ref_prob, p->single_ref, sizeof(probs->a.single_ref_prob));
    memcpy(probs->a.comp_ref_prob,   p->comp_ref,   sizeof(probs->a.comp_ref_prob));

    for (i = 0; i < FF_ARRAY_ELEMS(probs->a.probCoeffs); ++i) {
        for (j = 0; j < FF_ARRAY_ELEMS(probs->a.probCoeffs[0]); ++j) {
            for (k = 0; k < FF_ARRAY_ELEMS(probs->a.probCoeffs[0][0]); ++k) {
                for (l = 0; l < FF_ARRAY_ELEMS(probs->a.probCoeffs[0][0][0]); ++l) {
                    memcpy(probs->a.probCoeffs     [i][j][k][l], s->prob.coef[0][i][j][k][l], 3);
                    memcpy(probs->a.probCoeffs8x8  [i][j][k][l], s->prob.coef[1][i][j][k][l], 3);
                    memcpy(probs->a.probCoeffs16x16[i][j][k][l], s->prob.coef[2][i][j][k][l], 3);
                    memcpy(probs->a.probCoeffs32x32[i][j][k][l], s->prob.coef[3][i][j][k][l], 3);
                }
            }
        }
    }
}
static void nvtegra_vp9_set_tile_sizes(uint16_t *sizes, VP9Context *s) {
    int i, j;

    for (i = 0; i < s->s.h.tiling.tile_rows; ++i) {
        for (j = 0; j < s->s.h.tiling.tile_cols; ++j) {
            sizes[0] = (s->sb_cols * (j + 1) >> s->s.h.tiling.log2_tile_cols) -
                       (s->sb_cols *  j      >> s->s.h.tiling.log2_tile_cols);
            sizes[1] = (s->sb_rows * (i + 1) >> s->s.h.tiling.log2_tile_rows) -
                       (s->sb_rows *  i      >> s->s.h.tiling.log2_tile_rows);
            sizes += 2;
        }
    }
}
static void nvtegra_vp9_prepare_frame_setup(nvdec_vp9_pic_s *setup, AVCodecContext *avctx,
                                            struct pocctx *ctx)
{
    VP9Context       *s = avctx->priv_data;
    VP9SharedContext *h = &s->s;

    int i;

    /* Note: the stride is divided by 2 when the depth is > 8 (not supported on T210) */
#define FWIDTH(f)      ((f && 1) ? f->width       : 0)
#define FHEIGHT(f)     ((f && 1) ? f->height      : 0)
#define FSTRIDE(f, c)  ((f && 1) ? f->linesize[c] : 0)

    /* Note: the v1 substructure isn't filled out on T210 */
    *setup = (nvdec_vp9_pic_s){
        .gptimer_timeout_value    = 0, /* Default value */

        .tileformat               = 0, /* TBL */
        .gob_height               = 0, /* GOB_2 */

        .Vp9BsdCtrlOffset         = FFALIGN(avctx->height, 64) * 912 / 256,

        .ref0_width               = FWIDTH (h->refs[h->h.refidx[0]].f),
        .ref0_height              = FHEIGHT(h->refs[h->h.refidx[0]].f),
        .ref0_stride              = {
            FSTRIDE(h->refs[h->h.refidx[0]].f, 0),
            FSTRIDE(h->refs[h->h.refidx[0]].f, 1),
        },

        .ref1_width               = FWIDTH (h->refs[h->h.refidx[1]].f),
        .ref1_height              = FHEIGHT(h->refs[h->h.refidx[1]].f),
        .ref1_stride              = {
            FSTRIDE(h->refs[h->h.refidx[1]].f, 0),
            FSTRIDE(h->refs[h->h.refidx[1]].f, 1),
        },

        .ref2_width               = FWIDTH (h->refs[h->h.refidx[2]].f),
        .ref2_height              = FHEIGHT(h->refs[h->h.refidx[2]].f),
        .ref2_stride              = {
            FSTRIDE(h->refs[h->h.refidx[2]].f, 0),
            FSTRIDE(h->refs[h->h.refidx[2]].f, 1),
        },

        .width                    = FWIDTH (h->frames[CUR_FRAME].tf.f),
        .height                   = FHEIGHT(h->frames[CUR_FRAME].tf.f),
        .framestride              = {
            FSTRIDE(h->frames[CUR_FRAME].tf.f, 0),
            FSTRIDE(h->frames[CUR_FRAME].tf.f, 1),
        },

        .keyFrame                 = h->h.keyframe,
        .prevIsKeyFrame           = s->last_keyframe,
        .errorResilient           = h->h.errorres,
        .prevShowFrame            = ctx->prev_show_frame,
        .intraOnly                = h->h.intraonly,

        .refFrameSignBias         = {
            0,
            h->h.signbias[0], h->h.signbias[1], h->h.signbias[2],
        },

        .loopFilterLevel          = h->h.filter.level,
        .loopFilterSharpness      = h->h.filter.sharpness,

        .qpYAc                    = h->h.yac_qi,
        .qpYDc                    = h->h.ydc_qdelta,
        .qpChAc                   = h->h.uvdc_qdelta,
        .qpChDc                   = h->h.uvac_qdelta,

        .lossless                 = h->h.lossless,
        .transform_mode           = h->h.txfmmode,
        .allow_high_precision_mv  = h->h.keyframe ? 0 : h->h.highprecisionmvs,
        .mcomp_filter_type        = h->h.filtermode,
        .comp_pred_mode           = h->h.comppredmode,
        .comp_fixed_ref           = h->h.allowcompinter ? h->h.fixcompref + 1 : 0,
        .comp_var_ref             = {
            h->h.allowcompinter ? h->h.varcompref[0] + 1 : 0,
            h->h.allowcompinter ? h->h.varcompref[1] + 1 : 0,
        },

        .log2_tile_columns        = h->h.tiling.log2_tile_cols,
        .log2_tile_rows           = h->h.tiling.log2_tile_rows,

        .segmentEnabled           = h->h.segmentation.enabled,
        .segmentMapUpdate         = h->h.segmentation.update_map,
        .segmentMapTemporalUpdate = h->h.segmentation.temporal,
        .segmentFeatureMode       = h->h.segmentation.absolute_vals,
        .modeRefLfEnabled         = h->h.lf_delta.enabled,
        .mbRefLfDelta             = {
            h->h.lf_delta.ref[0],  h->h.lf_delta.ref[1],
            h->h.lf_delta.ref[2],  h->h.lf_delta.ref[3],
        },
        .mbModeLfDelta            = {
            h->h.lf_delta.mode[0], h->h.lf_delta.mode[1],
        },
    };

    for (i = 0; i < 8; ++i) {
        setup->segmentFeatureEnable[i][0] = h->h.segmentation.feat[i].q_enabled;
        setup->segmentFeatureEnable[i][1] = h->h.segmentation.feat[i].lf_enabled;
        setup->segmentFeatureEnable[i][2] = h->h.segmentation.feat[i].ref_enabled;
        setup->segmentFeatureEnable[i][3] = h->h.segmentation.feat[i].skip_enabled;

        setup->segmentFeatureData[i][0]   = h->h.segmentation.feat[i].q_val;
        setup->segmentFeatureData[i][1]   = h->h.segmentation.feat[i].lf_val;
        setup->segmentFeatureData[i][2]   = h->h.segmentation.feat[i].ref_val;
        setup->segmentFeatureData[i][3]   = 0;
    }

    ctx->prev_show_frame = !h->h.invisible;
}

static FILE *rawf;
static void poc_dump(AVCodecContext *avctx, const uint8_t *pkt, int size)
{
    static FILE *f; static struct pocctx c; static int slot[8], n;
    static nvdec_vp9EntropyProbs_t probs; static uint16_t tiles[0x380]; nvdec_vp9_pic_s setup;
    VP9Context *s = avctx->priv_data; int off = s->s.h.uncompressed_header_size + s->s.h.compressed_header_size;
    if (!f) f = fopen(getenv("VP9DUMP"), "wb");
    nvtegra_vp9_prepare_frame_setup(&setup, avctx, &c); setup.stream_len = size - off;
    nvtegra_vp9_update_probs(&probs, s, 1);
    memset(tiles, 0, sizeof(tiles)); tiles[0x37a] = 9; tiles[0x37b] = 1; nvtegra_vp9_set_tile_sizes(tiles, s);
    int32_t raw[12] = { s->s.h.keyframe, s->s.h.intraonly, s->s.h.errorres, s->s.h.resetctx, s->s.h.framectxid, s->s.h.refreshctx, s->s.h.parallelmode, s->s.h.lossless, s->s.h.highprecisionmvs, s->s.h.filtermode, s->s.h.signbias[0] | s->s.h.signbias[1] << 1 | s->s.h.signbias[2] << 2, s->s.h.compressed_header_size };
    if (getenv("VP9RAW")) { static FILE *g; int32_t z[4] = { off, s->s.h.uncompressed_header_size, avctx->width, avctx->height }; if (!g) g = fopen(getenv("VP9RAW"), "wb"); rawf = g; fwrite("RAWF", 4, 1, g); fwrite(z, sizeof(z), 1, g); fwrite(pkt, off, 1, g); fwrite(&setup, sizeof(setup), 1, g); fwrite(&probs, sizeof(probs), 1, g); fwrite(tiles, sizeof(tiles), 1, g); fflush(g); }
    int32_t h[12] = { 0x56503950, n, sizeof(setup), sizeof(probs), sizeof(tiles), size - off, slot[s->s.h.refidx[0]], slot[s->s.h.refidx[1]],
        slot[s->s.h.refidx[2]], s->s.h.segmentation.enabled && s->s.h.segmentation.update_map, !s->s.h.invisible, s->s.h.keyframe || s->s.h.intraonly };
    fwrite(h, sizeof(h), 1, f); fwrite(&setup, sizeof(setup), 1, f); fwrite(&probs, sizeof(probs), 1, f); fwrite(tiles, sizeof(tiles), 1, f); fwrite(pkt + off, size - off, 1, f); fflush(f);
    fprintf(stderr, "frame %d key %d refs %d %d %d refresh %02x size %d seg %d show %d par %d err %d\n", n, s->s.h.keyframe, h[6], h[7], h[8], s->s.h.refreshrefmask, size, s->s.h.segmentation.enabled, h[10], s->s.h.parallelmode, s->s.h.errorres);
    for (int i = 0; i < 8; i++) if (s->s.h.refreshrefmask & (1 << i)) slot[i] = n;
    n++;
}

/* vp9_dump_counts: software counts in the chip's layout */
static void poc_counts(VP9Context *s)
{
    nvdec_vp9EntropyCounts_t c; VP9TileData *td = s->td; int i, j, k, l, m, n;
    if (!rawf) return;
    memset(&c, 0, sizeof(c));
    for (i = 0; i < 4; i++) for (j = 0; j < 10; j++) c.sb_ymode_counts[i][j] = td->counts.y_mode[i][pmconv[j]];
    for (i = 0; i < 10; i++) for (j = 0; j < 10; j++) c.uv_mode_counts[i][j] = td->counts.uv_mode[pmconv[i]][pmconv[j]];
#define CP(a, b) memcpy(c.a, td->counts.b, sizeof(c.a))
    CP(switchable_interp_counts, filter); CP(intra_inter_count, intra); CP(comp_inter_count, comp); CP(single_ref_count, single_ref); CP(comp_ref_count, comp_ref);
    CP(tx32x32_count, tx32p); CP(tx16x16_count, tx16p); CP(tx8x8_count, tx8p); CP(mbskip_count, skip); CP(nmvcount.joints, mv_joint);
    for (i = 0; i < 7; i++) { c.inter_mode_counts[i][1][0] = td->counts.mv_mode[i][0]; c.inter_mode_counts[i][2][0] = td->counts.mv_mode[i][1]; c.inter_mode_counts[i][0][0] = td->counts.mv_mode[i][2]; c.inter_mode_counts[i][2][1] = td->counts.mv_mode[i][3]; }
    for (i = 0; i < 2; i++) { CP(nmvcount.sign[i], mv_comp[i].sign); CP(nmvcount.classes[i], mv_comp[i].classes); CP(nmvcount.class0[i], mv_comp[i].class0); CP(nmvcount.bits[i], mv_comp[i].bits); CP(nmvcount.class0_fp[i], mv_comp[i].class0_fp); CP(nmvcount.fp[i], mv_comp[i].fp); CP(nmvcount.class0_hp[i], mv_comp[i].class0_hp); CP(nmvcount.hp[i], mv_comp[i].hp); }
    for (i = 0; i < 4; i++) memcpy(c.partition_counts[12 - 4 * i], td->counts.partition[i], sizeof(td->counts.partition[0]));
    for (n = 0; n < 4; n++) for (i = 0; i < 2; i++) for (j = 0; j < 2; j++) for (k = 0; k < 6; k++) for (l = 0; l < 6; l++) {
        unsigned *o = n == 0 ? c.countCoeffs[i][j][k][l] : n == 1 ? c.countCoeffs8x8[i][j][k][l] : n == 2 ? c.countCoeffs16x16[i][j][k][l] : c.countCoeffs32x32[i][j][k][l];
        for (m = 0; m < 3; m++) o[m] = td->counts.coef[n][i][j][k][l][m];
        o[3] = td->counts.eob[n][i][j][k][l][0]; c.countEobs[n][i][j][k][l] = o[3] + td->counts.eob[n][i][j][k][l][1];
    }
    fwrite("CNTS", 4, 1, rawf); fwrite(&c, sizeof(c), 1, rawf); fflush(rawf);
}
