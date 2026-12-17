/* FFmpeg 8.1.3 (libavcodec) video encode / decode over generated video.
 *
 * The input is generated deterministically in memory from a prebaked tileable
 * texture and object motion vectors (ffmpeg_origin.h), with small per-frame
 * SEED-based mutations, so motion search, intra prediction and entropy coding
 * all see realistic work. Integer only.
 *
 * Knobs (-D):
 *   ENCODER  mpeg4      mpeg4 | mpeg2video | mjpeg | prores_ks | ffv1
 *   MODE     0          0 decode: encoded once in setup, decoded ITERS times
 *                         (checksum over the decoded frames)
 *                       1 encode: encoded ITERS times
 *                         (checksum over the bitstream)
 *   ITERS    64 / 8     measured iterations (MODE 0 / MODE 1)
 *   WIDTH    160        frame width, even
 *   HEIGHT   90         frame height, even
 *   FRAMES   48         frames per iteration
 *   GOP      48         keyframe interval
 *   QSCALE   4          fixed quantizer for mpeg4, mpeg2video and mjpeg
 *   SEED     0x9E3779B9 per-frame mutation RNG seed
 */
#define BENCH_NAME "ffmpeg"
#include "bench.h"

#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>

#include "ffmpeg_origin.h"

#define STR_(x) #x
#define STR(x) STR_(x)

#ifdef ENCODER
#define ENCODER_NAME STR(ENCODER)
#else
#define ENCODER_NAME "mpeg4"
#endif

#ifndef MODE
#define MODE 0
#endif

#ifndef ITERS
#define ITERS (MODE == 0 ? 64 : 8)
#endif

#ifndef FRAMES
#define FRAMES 48
#endif

#ifndef WIDTH
#define WIDTH 160
#endif

#ifndef HEIGHT
#define HEIGHT 90
#endif

#ifndef GOP
#define GOP 48
#endif

#ifndef QSCALE
#define QSCALE 4
#endif


/* Frame geometry. Frames are stored as 8-bit 4:2:0 with the Y, U and V planes
 * packed back to back. */
static const int luma_width = WIDTH;
static const int luma_height = HEIGHT;
static const int chroma_width = WIDTH / 2;
static const int chroma_height = HEIGHT / 2;

static size_t luma_bytes(void) {
    return (size_t)luma_width * luma_height;
}

static size_t chroma_bytes(void) {
    return (size_t)chroma_width * chroma_height;
}

static size_t frame_bytes(void) {
    return luma_bytes() + 2 * chroma_bytes();
}


/* Copies `rows` rows of `width` bytes between buffers with different strides. */
static void copy_plane(uint8_t *dst, int dst_stride,
                       const uint8_t *src, int src_stride,
                       int width, int rows) {
    for (int y = 0; y < rows; y++) {
        memcpy(dst + (size_t)y * dst_stride, src + (size_t)y * src_stride, (size_t)width);
    }
}

static AVCodecContext *new_decoder(enum AVCodecID id) {
    const AVCodec *codec = avcodec_find_decoder(id);
    if (!codec) {
        bench_fail("no decoder for codec %d", (int)id);
    }

    AVCodecContext *dec = avcodec_alloc_context3(codec);
    dec->thread_count = 1;
    dec->flags |= AV_CODEC_FLAG_BITEXACT;
    return dec;
}


/* ---- source video ------------------------------------------------------ */

static uint8_t clamp_luma(int v) {
    return (uint8_t)(v < 16 ? 16 : v > 235 ? 235 : v);
}

static int wrap_coord(int pos, int limit) {
    int r = pos % limit;
    return r < 0 ? r + limit : r;
}

static void draw_background(uint8_t *y_plane, uint8_t *u_plane, uint8_t *v_plane, int frame_idx) {
    int px = (frame_idx * 3) & (FFMPEG_TEX_W - 1);
    int py = (frame_idx * 2) & (FFMPEG_TEX_H - 1);

    for (int y = 0; y < luma_height; y++) {
        int ty = (y + py) & (FFMPEG_TEX_H - 1);
        const uint8_t *tex_row = ffmpeg_tex + ty * FFMPEG_TEX_W;
        uint8_t *out_row = y_plane + (size_t)y * luma_width;
        int grad = y * 64 / luma_height;

        for (int x = 0; x < luma_width; x++) {
            int tx = (x + px) & (FFMPEG_TEX_W - 1);
            int v = (tex_row[tx] * 3 / 4 + grad) & 0xff;
            out_row[x] = (uint8_t)(16 + v * 219 / 255);
        }
    }

    for (int y = 0; y < chroma_height; y++) {
        uint8_t v_val = (uint8_t)(160 - y * 64 / chroma_height);
        uint8_t *u_row = u_plane + (size_t)y * chroma_width;
        uint8_t *v_row = v_plane + (size_t)y * chroma_width;

        for (int x = 0; x < chroma_width; x++) {
            u_row[x] = (uint8_t)(96 + x * 64 / chroma_width);
            v_row[x] = v_val;
        }
    }
}

static void draw_object(uint8_t *y_plane, uint8_t *u_plane, uint8_t *v_plane,
                        const FFmpegObject *obj, int frame_idx) {
    int cx = wrap_coord((obj->ox_q8 * luma_width >> 8) + obj->vx * frame_idx, luma_width);
    int cy = wrap_coord((obj->oy_q8 * luma_height >> 8) + obj->vy * frame_idx, luma_height);
    int r = (obj->sz_q8 * luma_height) >> 9;
    if (r < 2) {
        r = 2;
    }

    for (int y = cy - r; y < cy + r; y++) {
        if (y < 0 || y >= luma_height) {
            continue;
        }
        int dy = y - cy;
        int ty = ((dy + r) * 2) & (FFMPEG_TEX_H - 1);

        for (int x = cx - r; x < cx + r; x++) {
            if (x < 0 || x >= luma_width) {
                continue;
            }
            int dx = x - cx;
            if (dx * dx + dy * dy > r * r) {
                continue;
            }
            int tx = ((dx + r) * 2) & (FFMPEG_TEX_W - 1);
            int luma = ffmpeg_tex[ty * FFMPEG_TEX_W + tx] / 2 + 64 + obj->lum;
            y_plane[(size_t)y * luma_width + x] = clamp_luma(luma);
            u_plane[(size_t)(y / 2) * chroma_width + x / 2] = obj->cu;
            v_plane[(size_t)(y / 2) * chroma_width + x / 2] = obj->cv;
        }
    }
}

static void mutate_frame(uint8_t *y_plane) {
    size_t count = luma_bytes() / 16;
    for (size_t i = 0; i < count; i++) {
        uint32_t r = crnd();
        size_t pos = r % luma_bytes();
        int delta = (int)((r >> 24) & 7u) - 3;
        y_plane[pos] = clamp_luma((int)y_plane[pos] + delta);
    }
}

/* Generates FRAMES packed 8-bit 4:2:0 frames from the prebaked origin assets. */
static uint8_t *make_video(void) {
    if (luma_width <= 0 || luma_height <= 0 || (luma_width & 1) || (luma_height & 1)) {
        bench_fail("invalid dimensions %dx%d", luma_width, luma_height);
    }

    corpus_seed(SEED);
    uint8_t *video = bench_alloc((size_t)FRAMES * frame_bytes());

    for (int f = 0; f < FRAMES; f++) {
        uint8_t *y_plane = video + (size_t)f * frame_bytes();
        uint8_t *u_plane = y_plane + luma_bytes();
        uint8_t *v_plane = u_plane + chroma_bytes();

        draw_background(y_plane, u_plane, v_plane, f);
        for (int k = 0; k < FFMPEG_NOBJ; k++) {
            draw_object(y_plane, u_plane, v_plane, &ffmpeg_objs[k], f);
        }
        mutate_frame(y_plane);
    }

    return video;
}


/* ---- encoded stream ---------------------------------------------------- */

/* An encoded video kept in memory: all packets back to back, plus each
 * packet's size so the decoder can be fed one packet at a time. */
typedef struct {
    enum AVCodecID codec;

    uint8_t *extradata;
    int extradata_size;

    uint8_t *data;
    size_t length;
    size_t capacity;

    int *packet_sizes;
    int packet_count;
    int packet_capacity;
} Stream;

static void stream_add(Stream *s, const AVPacket *packet) {
    size_t needed = s->length + (size_t)packet->size;
    if (needed > s->capacity) {
        s->capacity = needed * 2;
        s->data = realloc(s->data, s->capacity);
        if (!s->data) {
            bench_fail("out of memory");
        }
    }

    if (s->packet_count == s->packet_capacity) {
        s->packet_capacity = s->packet_capacity ? s->packet_capacity * 2 : 64;
        s->packet_sizes = realloc(s->packet_sizes, sizeof(int) * (size_t)s->packet_capacity);
        if (!s->packet_sizes) {
            bench_fail("out of memory");
        }
    }

    memcpy(s->data + s->length, packet->data, (size_t)packet->size);
    s->length += (size_t)packet->size;
    s->packet_sizes[s->packet_count] = packet->size;
    s->packet_count++;
}

static void stream_free(Stream *s) {
    free(s->data);
    free(s->packet_sizes);
    av_freep(&s->extradata);
}


/* ---- encode ------------------------------------------------------------ */

/* Copies one packed source frame into the encoder's input frame. prores_ks
 * takes 10-bit 4:2:2, so for it each chroma row is used twice and every
 * sample is shifted up by two bits. */
static void fill_frame(AVFrame *frame, const uint8_t *src) {
    const uint8_t *planes[3] = {
        src,
        src + luma_bytes(),
        src + luma_bytes() + chroma_bytes(),
    };

    if (frame->format == AV_PIX_FMT_YUV422P10) {
        for (int p = 0; p < 3; p++) {
            int width = (p == 0) ? luma_width : chroma_width;

            for (int y = 0; y < luma_height; y++) {
                int src_row = (p == 0) ? y : y / 2;
                const uint8_t *in = planes[p] + (size_t)src_row * width;
                uint16_t *out = (uint16_t *)(frame->data[p] + (size_t)y * frame->linesize[p]);

                for (int x = 0; x < width; x++) {
                    out[x] = (uint16_t)(in[x] << 2);
                }
            }
        }
        return;
    }

    copy_plane(frame->data[0], frame->linesize[0], planes[0], luma_width, luma_width, luma_height);
    copy_plane(frame->data[1], frame->linesize[1], planes[1], chroma_width, chroma_width, chroma_height);
    copy_plane(frame->data[2], frame->linesize[2], planes[2], chroma_width, chroma_width, chroma_height);
}

static AVCodecContext *new_encoder(void) {
    const AVCodec *codec = avcodec_find_encoder_by_name(ENCODER_NAME);
    if (!codec) {
        bench_fail("encoder %s is not built in", ENCODER_NAME);
    }

    AVCodecContext *enc = avcodec_alloc_context3(codec);
    enc->width = luma_width;
    enc->height = luma_height;
    enc->pix_fmt = AV_PIX_FMT_YUV420P;
    enc->time_base = (AVRational){1, 24};
    enc->framerate = (AVRational){24, 1};
    enc->gop_size = GOP;
    enc->thread_count = 1;
    enc->flags |= AV_CODEC_FLAG_BITEXACT;

    switch (codec->id) {
    case AV_CODEC_ID_MJPEG:
        enc->color_range = AVCOL_RANGE_JPEG;
        /* fall through */
    case AV_CODEC_ID_MPEG4:
    case AV_CODEC_ID_MPEG2VIDEO:
        enc->flags |= AV_CODEC_FLAG_QSCALE;
        enc->global_quality = FF_QP2LAMBDA * QSCALE;
        break;

    case AV_CODEC_ID_PRORES:
        enc->pix_fmt = AV_PIX_FMT_YUV422P10;
        break;

    default:
        break;
    }

    if (avcodec_open2(enc, codec, NULL) < 0) {
        bench_fail("cannot open encoder %s", ENCODER_NAME);
    }
    return enc;
}

/* Moves every packet the encoder has ready into the stream. */
static void drain_encoder(AVCodecContext *enc, AVPacket *packet, Stream *s) {
    int ret;
    while ((ret = avcodec_receive_packet(enc, packet)) == 0) {
        stream_add(s, packet);
        av_packet_unref(packet);
    }

    if (ret != AVERROR(EAGAIN) && ret != AVERROR_EOF) {
        bench_fail("receive_packet %d", ret);
    }
}

/* Encodes FRAMES source frames into `s`, replacing what it held. */
static void encode(const uint8_t *video, Stream *s) {
    AVCodecContext *enc = new_encoder();

    AVFrame *frame = av_frame_alloc();
    frame->format = enc->pix_fmt;
    frame->width = luma_width;
    frame->height = luma_height;
    frame->color_range = enc->color_range;
    if (av_frame_get_buffer(frame, 0) < 0) {
        bench_fail("frame buffer");
    }

    AVPacket *packet = av_packet_alloc();

    s->codec = enc->codec_id;
    s->length = 0;
    s->packet_count = 0;

    for (int f = 0; f < FRAMES; f++) {
        if (av_frame_make_writable(frame) < 0) {
            bench_fail("make_writable");
        }
        fill_frame(frame, video + (size_t)f * frame_bytes());
        frame->pts = f;

        if (avcodec_send_frame(enc, frame) < 0) {
            bench_fail("send_frame");
        }
        drain_encoder(enc, packet, s);
    }

    /* A NULL frame flushes the frames the encoder is still holding. */
    avcodec_send_frame(enc, NULL);
    drain_encoder(enc, packet, s);

    /* Codec headers (e.g. ffv1's) the decoder needs before the first packet. */
    av_freep(&s->extradata);
    s->extradata_size = enc->extradata_size;
    if (enc->extradata_size > 0) {
        s->extradata = av_mallocz((size_t)enc->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
        memcpy(s->extradata, enc->extradata, (size_t)enc->extradata_size);
    }

    av_packet_free(&packet);
    av_frame_free(&frame);
    avcodec_free_context(&enc);
}


/* ---- decode ------------------------------------------------------------ */

/* Folds the visible pixels of every plane into `h`, whatever the format. */
static uint32_t hash_frame(uint32_t h, const AVFrame *frame) {
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(frame->format);
    int planes = av_pix_fmt_count_planes(frame->format);

    for (int p = 0; p < planes; p++) {
        int is_chroma = (p == 1 || p == 2);
        int rows = is_chroma ? AV_CEIL_RSHIFT(frame->height, desc->log2_chroma_h) : frame->height;
        int row_bytes = av_image_get_linesize(frame->format, frame->width, p);

        for (int y = 0; y < rows; y++) {
            h = fold32(h, frame->data[p] + (size_t)y * frame->linesize[p], (size_t)row_bytes);
        }
    }
    return h;
}

/* Decodes the whole stream, folding every frame into `h`. */
static uint32_t decode(const Stream *s, uint32_t h, int *frames_out) {
    AVCodecContext *dec = new_decoder(s->codec);
    dec->width = luma_width;
    dec->height = luma_height;

    if (s->extradata_size > 0) {
        dec->extradata = av_mallocz((size_t)s->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
        memcpy(dec->extradata, s->extradata, (size_t)s->extradata_size);
        dec->extradata_size = s->extradata_size;
    }

    if (avcodec_open2(dec, dec->codec, NULL) < 0) {
        bench_fail("cannot open decoder %s", dec->codec->name);
    }

    AVPacket *packet = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    size_t offset = 0;
    *frames_out = 0;

    /* One pass per packet, then one more with NULL to flush the decoder. */
    for (int i = 0; i <= s->packet_count; i++) {
        int ret;
        if (i < s->packet_count) {
            packet->data = s->data + offset;
            packet->size = s->packet_sizes[i];
            offset += (size_t)s->packet_sizes[i];
            ret = avcodec_send_packet(dec, packet);
        } else {
            ret = avcodec_send_packet(dec, NULL);
        }
        if (ret < 0) {
            bench_fail("send_packet %d", ret);
        }

        while ((ret = avcodec_receive_frame(dec, frame)) == 0) {
            h = hash_frame(h, frame);
            (*frames_out)++;
            av_frame_unref(frame);
        }

        if (ret != AVERROR(EAGAIN) && ret != AVERROR_EOF) {
            bench_fail("receive_frame %d", ret);
        }
    }

    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&dec);
    return h;
}


/* ---- benchmark --------------------------------------------------------- */

BENCH_EXPORT uint32_t runtime(void) {
    av_log_set_level(AV_LOG_ERROR);

    uint8_t *video = make_video();
    Stream stream = {0};
    uint32_t h = 2166136261u;

    if (MODE == 0) {
        encode(video, &stream);
    }

    for (long it = 0; it < ITERS; it++) {
        if (MODE == 0) {
            int frames;
            h = decode(&stream, h, &frames);
            if (frames != FRAMES) {
                bench_fail("decoded %d of %d frames", frames, FRAMES);
            }
        } else {
            encode(video, &stream);
            h = fold32(h, stream.data, stream.length);
        }
    }

    free(video);
    stream_free(&stream);
    return h;
}

BENCH_MAIN
