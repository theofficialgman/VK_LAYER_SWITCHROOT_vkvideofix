/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Copyright (C) 2026 theofficialgman
 */
/*
 * VP9 entropy contexts for NVDEC: reads a frame's compressed header and adapts the
 * probabilities afterwards from the counts the chip made. Follows the VP9
 * bitstream specification; works directly on the chip's table layout.
 */
#ifndef VP9_H
#define VP9_H
#include <stdint.h>
#include "nvdec_drv.h"

typedef nvdec_vp9AdaptiveEntropyProbs_t vp9_probs;

enum { VP9_TX_SELECT = 4, VP9_SWITCHABLE = 4 };
enum { VP9_SINGLE_REF, VP9_COMPOUND_REF, VP9_REF_SELECT };

struct vp9_frame {
    /* in, from the uncompressed header */
    uint8_t show, key, intra_only, error_res, reset_context, context, refresh_context, parallel;
    uint8_t lossless, high_precision_mv, interp /* VP9_SWITCHABLE or a fixed filter */;
    uint8_t sign_bias[4]; /* intra, last, golden, altref */
    uint8_t tree_probs[7], pred_probs[3];
    /* out, from the compressed header */
    uint8_t tx_mode, ref_mode;
    vp9_probs probs;
};

struct vp9_state {
    vp9_probs context[4];
    uint8_t last_was_key;
    /* loop filter and segmentation settings last until they are changed */
    int8_t ref_deltas[4], mode_deltas[2];
    uint8_t absolute, enabled[8][4];
    int16_t value[8][4];
};

/*
 * Read the uncompressed header of a width x height frame. Fills in f, and all of the chip's setup
 * and tile table that doesn't depend on the pictures or on the compressed header. Returns the size
 * of the header, or -1 if it isn't one of a profile 0 frame.
 */
#define VP9_TILES 0x380
int vp9_read_header(struct vp9_state *s, struct vp9_frame *f, const uint8_t *header, uint32_t size,
                    uint32_t width, uint32_t height, nvdec_vp9_pic_s *setup, uint16_t tiles[VP9_TILES]);

/* Choose and reset contexts, read the compressed header. Returns 0, or -1 if the header is broken. */
int vp9_begin(struct vp9_state *s, struct vp9_frame *f, const uint8_t *header, uint32_t size);
/* Does the next frame depend on this one's counts? */
int vp9_adapts(const struct vp9_frame *f);
/* Save the frame's probabilities. counts: what the chip wrote; only read if vp9_adapts(). */
void vp9_end(struct vp9_state *s, struct vp9_frame *f, const nvdec_vp9EntropyCounts_t *counts);
/* The whole table for the chip */
void vp9_fill_table(const struct vp9_frame *f, nvdec_vp9EntropyProbs_t *t);

#endif
