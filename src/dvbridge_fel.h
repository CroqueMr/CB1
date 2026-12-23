/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DVBRIDGE_FEL_H
#define DVBRIDGE_FEL_H
#include <libavcodec/avcodec.h>
#include <stdbool.h>

struct dvbridge_fel;
/* Single decoder-thread owner. Returned frames retain their hardware surface. */
struct dvbridge_fel *dvbridge_fel_create(const AVCodecParameters *parameters, AVRational time_base);
/* Declared tracks provide their own codec parameters; only interleaved input uses a splitter. */
struct dvbridge_fel *dvbridge_fel_create_layers(const AVCodecParameters *base,
                                               const AVCodecParameters *enhancement,
                                               AVRational time_base);
void dvbridge_fel_destroy(struct dvbridge_fel *fel);
void dvbridge_fel_reset(struct dvbridge_fel *fel);
bool dvbridge_fel_device(struct dvbridge_fel *fel, AVBufferRef *device);
bool dvbridge_fel_submit(struct dvbridge_fel *fel, const AVPacket *packet);
/* Declared dual-track timing before conversion to Kodi's clock. AV_NOPTS_VALUE
 * marks an absent layer in a terminal unit; an EL-only unit never decodes BL.
 * A non-presentable BL remains a required compressed decoder reference. */
struct dvbridge_fel_source {
    int64_t base_pts, enhancement_pts;
    AVRational time_base;
    uint64_t epoch;
    bool presentable;
};
/* The optional enhancement is its own normalized HEVC access unit. */
bool dvbridge_fel_submit_layers(struct dvbridge_fel *fel, const AVPacket *enhancement,
                               const struct dvbridge_fel_source *source);
/* Optional reason is set only when the final drain identifies a specific fault. */
bool dvbridge_fel_drain(struct dvbridge_fel *fel, const char **reason);
/* A repeated packed EL behind the decoder frontier left this BL without a residual. */
#define DVBRIDGE_FEL_RETIRED (-2)
/* 1: exact pair, 0: need input, 2: discard preroll. Negative values are fatal. */
int dvbridge_fel_take(struct dvbridge_fel *fel, int64_t pts, AVFrame **frame);
/* The caller supplies the current BL picture's own RPU. Return 3 if it proves
 * no residual is needed. Disc EL references are retained until a self-contained IDR. */
int dvbridge_fel_take_mel(struct dvbridge_fel *fel, int64_t pts, AVFrame **frame,
                         const void *metadata, size_t metadata_size);
bool dvbridge_fel_failed(const struct dvbridge_fel *fel);
bool dvbridge_fel_has_enhancement(const struct dvbridge_fel *fel);
/* Recovery is waiting for a new shared random-access picture. */
bool dvbridge_fel_recovering(const struct dvbridge_fel *fel);
/* Decoder reached EOF and no enhancement surface remains to pair. */
bool dvbridge_fel_exhausted(const struct dvbridge_fel *fel);
#endif
