/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Copyright (C) 2026 theofficialgman
 */
/*
 * Checks vp9.c against a record of FFmpeg's software decoder. For every frame it has the headers,
 * the setup, probabilities and tiles made from FFmpeg's state, and the counts FFmpeg made.
 */
#include "vp9.h"
#include <stddef.h>
#include <stdio.h>
#include <string.h>

/* Compare up to end; report the first differences */
static int differs(const char *what, int n, const void *a, const void *b, size_t start, size_t end)
{
    const uint8_t *x = a, *y = b;
    int count = 0, first = -1;

    for (size_t i = start; i < end; i++)
        if (x[i] != y[i]) {
            first = first < 0 ? (int)i : first;
            count++;
        }
    if (count)
        printf("frame %d %s: %d bytes differ, first at %d: %d, should be %d\n", n, what, count, first, x[first], y[first]);
    return count != 0;
}

#define READ(p, size) (fread(p, size, 1, in) == 1)

int main(int argc, char **argv)
{
    static struct vp9_state s;
    static struct vp9_frame f;
    static nvdec_vp9EntropyProbs_t want, got;
    static nvdec_vp9EntropyCounts_t counts;
    static nvdec_vp9_pic_s setup, right;
    static uint16_t tiles[VP9_TILES], right_tiles[VP9_TILES];
    static uint8_t header[131072];
    char tag[4];
    int z[4], n = 0, bad = 0, open = 0, adapted = 0;
    FILE *in = argc > 1 ? fopen(argv[1], "rb") : NULL;

    if (!in)
        return 2;
    while (READ(tag, 4)) {
        if (!memcmp(tag, "CNTS", 4)) {
            if (!READ(&counts, sizeof(counts)) || !open)
                return 2;
            vp9_end(&s, &f, &counts);
            adapted++;
            open = 0;
            continue;
        }
        if (open)
            vp9_end(&s, &f, NULL);
        if (!READ(z, sizeof(z)) || z[0] > (int)sizeof(header) || !READ(header, z[0]) || !READ(&right, sizeof(right)) ||
            !READ(&want, sizeof(want)) || !READ(right_tiles, sizeof(tiles)))
            return 2;

        int size = vp9_read_header(&s, &f, header, z[0], z[2], z[3], &setup, tiles), wrong = size != z[1];
        if (wrong)
            printf("frame %d: header of %d bytes, should be %d\n", n, size, z[1]);
        if (vp9_begin(&s, &f, header + z[1], z[0] - z[1])) {
            printf("frame %d: broken compressed header\n", n);
            wrong = 1;
        }
        vp9_fill_table(&f, &got);

        setup.transform_mode = f.tx_mode;
        setup.comp_pred_mode = f.ref_mode;
        /* what the caller fills in; and FFmpeg here had U and V the wrong way round */
        right.prevIsKeyFrame = right.prevShowFrame = 0;
        int dc = right.qpChAc;
        right.qpChAc = right.qpChDc;
        right.qpChDc = dc;
        /* left over from earlier frames in FFmpeg where they don't apply */
        if (setup.keyFrame || setup.intraOnly)
            right.mcomp_filter_type = setup.mcomp_filter_type;
        if (!setup.segmentMapUpdate)
            right.segmentMapTemporalUpdate = 0;
        /* FFmpeg leaves the tables of transform sizes that a frame cannot use as they were */
        const size_t end[] = { offsetof(vp9_probs, probCoeffs8x8), offsetof(vp9_probs, probCoeffs16x16),
                               offsetof(vp9_probs, probCoeffs32x32), sizeof(vp9_probs) };
        const size_t a = offsetof(nvdec_vp9_pic_s, width), b = offsetof(nvdec_vp9_pic_s, framestride);
        wrong |= differs("size", n, &setup, &right, a, b);
        wrong |= differs("setup", n, &setup, &right, b + 4, offsetof(nvdec_vp9_pic_s, segmentFeatureEnable));
        if (setup.segmentEnabled)
            wrong |= differs("segments", n, &setup, &right, offsetof(nvdec_vp9_pic_s, segmentFeatureEnable),
                             offsetof(nvdec_vp9_pic_s, modeRefLfEnabled));
        wrong |= differs("filter", n, &setup, &right, offsetof(nvdec_vp9_pic_s, modeRefLfEnabled), offsetof(nvdec_vp9_pic_s, v1));
        wrong |= differs("probabilities", n, &got.a, &want.a, 0, end[f.tx_mode > 3 ? 3 : f.tx_mode]);
        if (setup.segmentMapUpdate)
            wrong |= differs("segment probabilities", n, got.mb_segment_tree_probs, want.mb_segment_tree_probs, 0, 10);
        wrong |= differs("tiles", n, tiles, right_tiles, 0, sizeof(tiles));
        bad += wrong;
        n++;
        open = 1;
    }
    printf("%d frames, %d adapted, %d wrong\n", n, adapted, bad);
    return !n || bad;
}
