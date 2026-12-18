/*
 * Vidvox Hap encoder
 * Copyright (C) 2015 Vittorio Giovara <vittorio.giovara@gmail.com>
 * Copyright (C) 2015 Tom Butterworth <bangnoise@gmail.com>
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

/**
 * @file
 * Hap encoder
 *
 * Fourcc: Hap1, Hap5, HapY, HapA, HapM, Hap7, HapH
 *
 * https://github.com/Vidvox/hap/blob/master/documentation/HapVideoDRAFT.md
 */

#include "config.h"

#include <stdbool.h>
#include <stdint.h>
#include "snappy-c.h"

#include "libavutil/frame.h"
#include "libavutil/float2half.h"
#include "libavutil/imgutils.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/intfloat.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "libavutil/pixdesc.h"

#include "avcodec.h"
#include "bytestream.h"
#include "basisu_wrapper.h"
#include "bc7opaque.h"
#include "codec_internal.h"
#include "encode.h"
#include "hap.h"
#include "texturedsp.h"

#define HAP_MAX_CHUNKS 64

enum HapHeaderLength {
    /* Short header: four bytes with a 24 bit size value */
    HAP_HDR_SHORT = 4,
    /* Long header: eight bytes with a 32 bit size value */
    HAP_HDR_LONG = 8,
};

#define HAP_UINT24_MAX 0x00FFFFFF

static int hap_get_supported_config(const AVCodecContext *avctx,
                                    const AVCodec *codec,
                                    enum AVCodecConfig config,
                                    unsigned flags, const void **out,
                                    int *out_num)
{
    if (config == AV_CODEC_CONFIG_PIX_FORMAT) {
        /* Hap H (BC6H unsigned float) : only formats that carry real HDR.
         * Planar float first, so EXR (gbrp(a)f16) and Radiance HDR
         * (gbrpf32) are taken as decoded, with no swscale step : the
         * legacy swscale float/half path clamps to [0,1]. RGBA64 is NOT
         * offered : it is normalized to [0,1], and ffmpeg auto-picked it
         * from gbrpf32, which silently lost the whole dynamic range. */
        static const enum AVPixelFormat pix_fmts_haph[] = {
            AV_PIX_FMT_GBRPF32LE, AV_PIX_FMT_GBRPF32BE,
            AV_PIX_FMT_GBRAPF32LE, AV_PIX_FMT_GBRAPF32BE,
            AV_PIX_FMT_GBRPF16LE, AV_PIX_FMT_GBRPF16BE,
            AV_PIX_FMT_GBRAPF16LE, AV_PIX_FMT_GBRAPF16BE,
            AV_PIX_FMT_RGBF16LE, AV_PIX_FMT_RGBF16BE,
            AV_PIX_FMT_NONE
        };
        static const enum AVPixelFormat pix_fmts_other[] = {
            AV_PIX_FMT_RGBA, AV_PIX_FMT_NONE
        };
        static const enum AVPixelFormat pix_fmts_hapa[] = {
            AV_PIX_FMT_RGBA, AV_PIX_FMT_GRAY8,
            AV_PIX_FMT_NONE
        };
        const HapContext *ctx = avctx ? avctx->priv_data : NULL;
        const enum AVPixelFormat *fmts = pix_fmts_other;

        if (ctx && ctx->opt_tex_fmt == HAP_FMT_BPTC_UF)
            fmts = pix_fmts_haph;
        else if (ctx && ctx->opt_tex_fmt == HAP_FMT_RGTC1)
            fmts = pix_fmts_hapa;

        *out = fmts;
        if (out_num) {
            int i = 0;
            while (fmts[i] != AV_PIX_FMT_NONE)
                i++;
            *out_num = i;
        }
        return 0;
    }

    return ff_default_get_supported_config(avctx, codec, config, flags, out, out_num);
}

static uint16_t hap_bc6h_float_to_half(float v)
{
    static Float2HalfTables f2h_tables;
    static int f2h_init;

    if (!f2h_init) {
        ff_init_float2half_tables(&f2h_tables);
        f2h_init = 1;
    }

    return float2half(av_float2int(v), &f2h_tables);
}

/* BC6H is UNSIGNED float : negative, NaN and infinite values have no
 * encoding. Clamp them to [0, 65504] (the largest finite half). */
static uint16_t hap_bc6h_sanitize_half(uint16_t h)
{
    if (h & 0x8000)
        return 0;                       /* negative (or -0, -NaN, -inf) */
    if ((h & 0x7C00) == 0x7C00)
        return (h & 0x03FF) ? 0 : 0x7BFF; /* NaN -> 0, +inf -> 65504 */
    return h;
}

static uint16_t hap_bc6h_float_to_half_ufloat(float v)
{
    if (!(v > 0.0f))
        return 0;                       /* negative, zero or NaN */
    if (v > 65504.0f)
        return 0x7BFF;
    return hap_bc6h_float_to_half(v);
}

/* Planar float (GBR / GBRA, 32 or 16 bit, either endianness) straight
 * to the interleaved RGBA half buffer the BC6H encoder reads. Plane
 * order in FFmpeg's planar RGB is G, B, R (A). Alpha is ignored : BC6H
 * has none. */
static int hap_bc6h_prepare_planar(HapContext *ctx, const AVFrame *frame,
                                   uint16_t *dst)
{
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(frame->format);
    const int is_be  = !!(desc->flags & AV_PIX_FMT_FLAG_BE);
    const int is_f16 = desc->comp[0].depth == 16;
    const int width = frame->width, height = frame->height;
    static const int plane_of_channel[3] = { 2, 0, 1 }; /* R, G, B */
    int x, y, c;

    for (y = 0; y < height; y++) {
        for (c = 0; c < 3; c++) {
            const uint8_t *row = frame->data[plane_of_channel[c]] +
                                 y * frame->linesize[plane_of_channel[c]];
            uint16_t *out = dst + (size_t)y * width * 4 + c;
            if (is_f16) {
                for (x = 0; x < width; x++)
                    out[(size_t)x * 4] = hap_bc6h_sanitize_half(
                        is_be ? AV_RB16(row + x * 2) : AV_RL16(row + x * 2));
            } else {
                for (x = 0; x < width; x++)
                    out[(size_t)x * 4] = hap_bc6h_float_to_half_ufloat(
                        av_int2float(is_be ? AV_RB32(row + x * 4)
                                           : AV_RL32(row + x * 4)));
            }
        }
        for (x = 0; x < width; x++)
            dst[((size_t)y * width + x) * 4 + 3] = 0x3C00; /* alpha 1.0 */
    }
    return 0;
}

static int hap_bc6h_prepare_half(HapContext *ctx, const AVFrame *frame)
{
    const int width = frame->width;
    const int height = frame->height;
    const size_t needed = (size_t)width * height * 4 * sizeof(uint16_t);
    uint16_t *dst;
    int x, y;

    if (needed > ctx->bc6h_rgba_u16_size) {
        uint8_t *new_buf = av_realloc(ctx->bc6h_rgba_u16, needed);
        if (!new_buf)
            return AVERROR(ENOMEM);
        ctx->bc6h_rgba_u16 = new_buf;
        ctx->bc6h_rgba_u16_size = needed;
    }

    dst = (uint16_t *)ctx->bc6h_rgba_u16;

    switch (frame->format) {
    case AV_PIX_FMT_GBRPF32LE:  case AV_PIX_FMT_GBRPF32BE:
    case AV_PIX_FMT_GBRAPF32LE: case AV_PIX_FMT_GBRAPF32BE:
    case AV_PIX_FMT_GBRPF16LE:  case AV_PIX_FMT_GBRPF16BE:
    case AV_PIX_FMT_GBRAPF16LE: case AV_PIX_FMT_GBRAPF16BE:
        return hap_bc6h_prepare_planar(ctx, frame, dst);
    }

    if (frame->format == AV_PIX_FMT_RGBF16LE ||
        frame->format == AV_PIX_FMT_RGBF16) {
        const uint16_t alpha = 0x3C00;
        for (y = 0; y < height; y++) {
            const uint8_t *row = frame->data[0] + y * frame->linesize[0];
            for (x = 0; x < width; x++) {
                const uint8_t *src = row + x * 6;
                const size_t idx = ((size_t)y * width + x) * 4;
                dst[idx + 0] = hap_bc6h_sanitize_half(AV_RL16(src));
                dst[idx + 1] = hap_bc6h_sanitize_half(AV_RL16(src + 2));
                dst[idx + 2] = hap_bc6h_sanitize_half(AV_RL16(src + 4));
                dst[idx + 3] = alpha;
            }
        }
    } else if (frame->format == AV_PIX_FMT_RGBF16BE) {
        const uint16_t alpha = 0x3C00;
        for (y = 0; y < height; y++) {
            const uint8_t *row = frame->data[0] + y * frame->linesize[0];
            for (x = 0; x < width; x++) {
                const uint8_t *src = row + x * 6;
                const size_t idx = ((size_t)y * width + x) * 4;
                dst[idx + 0] = hap_bc6h_sanitize_half(AV_RB16(src));
                dst[idx + 1] = hap_bc6h_sanitize_half(AV_RB16(src + 2));
                dst[idx + 2] = hap_bc6h_sanitize_half(AV_RB16(src + 4));
                dst[idx + 3] = alpha;
            }
        }
    } else {
        return AVERROR_INVALIDDATA;
    }

    return 0;
}

static const char *hap_bc6h_profile_name(int quality)
{
    if (quality < 0) quality = 0;
    if (quality > 4) quality = 4;
    switch (quality) {
    case 4:  return "best";
    case 3:  return "slow";
    case 2:  return "normal";
    case 1:  return "fast";
    default: return "fastest";
    }
}

/**
 * Hap R: a BC7 block whose 16 source pixels are opaque decodes at alpha 255 exactly (bc7opaque.h —
 * basis_universal left 254 on 28.6 % of the pixels of an opaque photo at bc7_quality 3, the default).
 */
static int hap_bc7_encode_block(uint8_t *dst, ptrdiff_t stride, const uint8_t *block)
{
    const int ret = basisu_bc7_encode_block(dst, stride, block);

    if (ff_bc7_source_opaque(block, stride))
        ff_bc7_fix_opaque_alpha(dst);
    return ret;
}

static int compress_texture(AVCodecContext *avctx, uint8_t *out, int out_length, const AVFrame *f)
{
    HapContext *ctx = avctx->priv_data;

    if (ctx->texture_count == 2) {
        /* HapM: encode two textures (DXT5-YCoCg + RGTC1 alpha) */
        size_t tex_size_ycocg = avctx->width / TEXTURE_BLOCK_W *
                                avctx->height / TEXTURE_BLOCK_H * ctx->enc[0].tex_ratio;
        size_t tex_size_alpha = avctx->width / TEXTURE_BLOCK_W *
                                avctx->height / TEXTURE_BLOCK_H * ctx->enc[1].tex_ratio;

        if (tex_size_ycocg + tex_size_alpha > out_length)
            return AVERROR_BUFFER_TOO_SMALL;

        /* Encode DXT5-YCoCg texture (RGB data) */
        ctx->enc[0].tex_data.out = out;
        ctx->enc[0].frame_data.in = f->data[0];
        ctx->enc[0].stride = f->linesize[0];
        ctx->enc[0].width  = avctx->width;
        ctx->enc[0].height = avctx->height;
        ff_texturedsp_exec_compress_threads(avctx, &ctx->enc[0]);

        /* Encode RGTC1 alpha texture */
        ctx->enc[1].tex_data.out = out + tex_size_ycocg;
        ctx->enc[1].frame_data.in = f->data[0];
        ctx->enc[1].stride = f->linesize[0];
        ctx->enc[1].width  = avctx->width;
        ctx->enc[1].height = avctx->height;
        ff_texturedsp_exec_compress_threads(avctx, &ctx->enc[1]);

        ctx->tex_size_alpha = tex_size_alpha;
    } else {
        if (ctx->tex_size > out_length)
            return AVERROR_BUFFER_TOO_SMALL;

        ctx->enc[0].tex_data.out = out;
        if (ctx->opt_tex_fmt == HAP_FMT_BPTC_UF) {
            /* BC6H: use the pre-converted RGBA half-float buffer */
            int ret = hap_bc6h_prepare_half(ctx, f);
            if (ret < 0)
                return ret;
            ctx->enc[0].frame_data.in = ctx->bc6h_rgba_u16;
            ctx->enc[0].stride = avctx->width * 8; /* 4 x uint16_t = 8 bytes/pixel */
        } else {
            ctx->enc[0].frame_data.in = f->data[0];
            ctx->enc[0].stride = f->linesize[0];
        }
        ctx->enc[0].width  = avctx->width;
        ctx->enc[0].height = avctx->height;
        ff_texturedsp_exec_compress_threads(avctx, &ctx->enc[0]);
    }

    return 0;
}

/* section_length does not include the header */
static void hap_write_section_header(PutByteContext *pbc,
                                     enum HapHeaderLength header_length,
                                     int section_length,
                                     enum HapSectionType section_type)
{
    /* The first three bytes are the length of the section (not including the
     * header) or zero if using an eight-byte header.
     * For an eight-byte header, the length is in the last four bytes.
     * The fourth byte stores the section type. */
    bytestream2_put_le24(pbc, header_length == HAP_HDR_LONG ? 0 : section_length);
    bytestream2_put_byte(pbc, section_type);

    if (header_length == HAP_HDR_LONG) {
        bytestream2_put_le32(pbc, section_length);
    }
}

static int hap_compress_frame(AVCodecContext *avctx, uint8_t *dst)
{
    HapContext *ctx = avctx->priv_data;
    int i, final_size = 0;

    for (i = 0; i < ctx->chunk_count; i++) {
        HapChunk *chunk = &ctx->chunks[i];
        uint8_t *chunk_src, *chunk_dst;
        int ret;

        if (i == 0) {
            chunk->compressed_offset = 0;
        } else {
            chunk->compressed_offset = ctx->chunks[i-1].compressed_offset
                                       + ctx->chunks[i-1].compressed_size;
        }
        chunk->uncompressed_size = ctx->tex_size / ctx->chunk_count;
        chunk->uncompressed_offset = i * chunk->uncompressed_size;
        chunk->compressed_size = ctx->max_snappy;
        chunk_src = ctx->tex_buf + chunk->uncompressed_offset;
        chunk_dst = dst + chunk->compressed_offset;

        /* Compress with snappy too, write directly on packet buffer. */
        ret = snappy_compress(chunk_src, chunk->uncompressed_size,
                              chunk_dst, &chunk->compressed_size);
        if (ret != SNAPPY_OK) {
            av_log(avctx, AV_LOG_ERROR, "Snappy compress error.\n");
            return AVERROR_BUG;
        }

        /* If there is no gain from snappy, just use the raw texture. */
        if (chunk->compressed_size >= chunk->uncompressed_size) {
            av_log(avctx, AV_LOG_VERBOSE,
                   "Snappy buffer bigger than uncompressed (%zu >= %zu bytes).\n",
                   chunk->compressed_size, chunk->uncompressed_size);
            memcpy(chunk_dst, chunk_src, chunk->uncompressed_size);
            chunk->compressor = HAP_COMP_NONE;
            chunk->compressed_size = chunk->uncompressed_size;
        } else {
            chunk->compressor = HAP_COMP_SNAPPY;
        }

        final_size += chunk->compressed_size;
    }

    return final_size;
}

static int hap_decode_instructions_length(int chunk_count)
{
    /*    Second-Stage Compressor Table (one byte per entry)
     *  + Chunk Size Table (four bytes per entry)
     *  + headers for both sections (short versions)
     *  = chunk_count + (4 * chunk_count) + 4 + 4 */
    return (5 * chunk_count) + 8;
}

static enum HapHeaderLength hap_section_header_length(size_t section_length)
{
    return section_length > HAP_UINT24_MAX ? HAP_HDR_LONG : HAP_HDR_SHORT;
}

static size_t hap_texture_section_length(int chunk_count, size_t payload_size)
{
    size_t length = payload_size;

    if (chunk_count > 1)
        length += HAP_HDR_SHORT + hap_decode_instructions_length(chunk_count);

    return length;
}

static int hap_texture_section_header_length(int chunk_count,
                                             enum HapHeaderLength header_length)
{
    int length = header_length;

    if (chunk_count > 1)
        length += HAP_HDR_SHORT + hap_decode_instructions_length(chunk_count);

    return length;
}

static void hap_write_texture_header(HapContext *ctx, uint8_t *dst,
                                     enum HapTextureFormat tex_fmt,
                                     int chunk_count, int frame_length,
                                     enum HapHeaderLength header_length)
{
    PutByteContext pbc;
    int i;

    bytestream2_init_writer(&pbc, dst, frame_length);

    if (chunk_count == 1) {
        /* Write a simple header */
        hap_write_section_header(&pbc, header_length, frame_length - header_length,
                                 ctx->chunks[0].compressor | tex_fmt);
    } else {
        /* Write a complex header with Decode Instructions Container */
        hap_write_section_header(&pbc, header_length, frame_length - header_length,
                                 HAP_COMP_COMPLEX | tex_fmt);
        hap_write_section_header(&pbc, HAP_HDR_SHORT, hap_decode_instructions_length(chunk_count),
                                 HAP_ST_DECODE_INSTRUCTIONS);
        hap_write_section_header(&pbc, HAP_HDR_SHORT, chunk_count,
                                 HAP_ST_COMPRESSOR_TABLE);

        for (i = 0; i < chunk_count; i++) {
            bytestream2_put_byte(&pbc, ctx->chunks[i].compressor >> 4);
        }

        hap_write_section_header(&pbc, HAP_HDR_SHORT, chunk_count * 4,
                                 HAP_ST_SIZE_TABLE);

        for (i = 0; i < chunk_count; i++) {
            bytestream2_put_le32(&pbc, ctx->chunks[i].compressed_size);
        }
    }
}

static int hap_encode(AVCodecContext *avctx, AVPacket *pkt,
                      const AVFrame *frame, int *got_packet)
{
    HapContext *ctx = avctx->priv_data;
    int ret;

    if (ctx->texture_count == 1) {
        size_t max_payload;
        size_t section_length;
        enum HapHeaderLength header_length;
        int tex_header_len;
        int final_data_size;
        int pktsize;

        if (ctx->opt_compressor == HAP_COMP_SNAPPY)
            max_payload = ctx->max_snappy * ctx->chunk_count;
        else
            max_payload = ctx->tex_size;

        section_length = hap_texture_section_length(ctx->chunk_count, max_payload);
        header_length = hap_section_header_length(section_length);
        tex_header_len = hap_texture_section_header_length(ctx->chunk_count, header_length);
        pktsize = (int)(max_payload + tex_header_len);

        /* Allocate maximum size packet, shrink later. */
        ret = ff_alloc_packet(avctx, pkt, pktsize);
        if (ret < 0)
            return ret;

        if (ctx->opt_compressor == HAP_COMP_NONE) {
            /* DXTC compression directly to the packet buffer. */
            ret = compress_texture(avctx, pkt->data + tex_header_len, pkt->size - tex_header_len, frame);
            if (ret < 0)
                return ret;

            ctx->chunks[0].compressor = HAP_COMP_NONE;
            ctx->chunks[0].compressed_offset = 0;
            ctx->chunks[0].compressed_size = ctx->tex_size;
            final_data_size = ctx->tex_size;
        } else {
            /* DXTC compression. */
            ret = compress_texture(avctx, ctx->tex_buf, ctx->tex_size, frame);
            if (ret < 0)
                return ret;

            /* Compress (using Snappy) the frame */
            final_data_size = hap_compress_frame(avctx, pkt->data + tex_header_len);
            if (final_data_size < 0)
                return final_data_size;
        }

        /* Write header at the start. */
        hap_write_texture_header(ctx, pkt->data, ctx->opt_tex_fmt, ctx->chunk_count,
                                 final_data_size + tex_header_len, header_length);

        av_shrink_packet(pkt, final_data_size + tex_header_len);
        *got_packet = 1;
        return 0;
    } else {
        int chunk_count = ctx->chunk_count;
        size_t max_payload[2];
        size_t section_length[2];
        enum HapHeaderLength tex_header_type[2];
        int tex_header_len[2];
        enum HapHeaderLength top_header_type;
        int top_header_len;
        int compressed_size[2];
        size_t top_section_length = 0;
        size_t pktsize;
        int offset;
        size_t tex_size_main = ctx->tex_size;
        size_t tex_size_alpha = ctx->tex_size_alpha;
        size_t max_snappy_main = ctx->max_snappy;
        size_t max_snappy_alpha = ctx->max_snappy_alpha;
        uint8_t *tex_buf_main = ctx->tex_buf;
        PutByteContext pbc;
        enum HapTextureFormat tex_formats[2] = { HAP_FMT_YCOCGDXT5, HAP_FMT_RGTC1 };

        if (ctx->opt_compressor == HAP_COMP_SNAPPY) {
            max_payload[0] = ctx->max_snappy * chunk_count;
            max_payload[1] = ctx->max_snappy_alpha * chunk_count;
        } else {
            max_payload[0] = ctx->tex_size;
            max_payload[1] = ctx->tex_size_alpha;
        }

        for (int t = 0; t < ctx->texture_count; t++) {
            section_length[t] = hap_texture_section_length(chunk_count, max_payload[t]);
            tex_header_type[t] = hap_section_header_length(section_length[t]);
            tex_header_len[t] = hap_texture_section_header_length(chunk_count, tex_header_type[t]);
            top_section_length += tex_header_len[t] + max_payload[t];
        }

        top_header_type = hap_section_header_length(top_section_length);
        top_header_len = top_header_type;
        pktsize = top_header_len + top_section_length;

        ret = ff_alloc_packet(avctx, pkt, (int)pktsize);
        if (ret < 0)
            return ret;

        offset = top_header_len;
        for (int t = 0; t < ctx->texture_count; t++) {
            TextureDSPThreadContext *enc = &ctx->enc[t];
            int header_offset = offset;
            int data_offset = header_offset + tex_header_len[t];
            uint8_t *texture_dst = pkt->data + data_offset;
            size_t tex_size = t == 0 ? tex_size_main : tex_size_alpha;

            enc->tex_data.out = (ctx->opt_compressor == HAP_COMP_NONE) ?
                                texture_dst :
                                (t == 0 ? tex_buf_main : ctx->tex_buf_alpha);
            enc->frame_data.in = frame->data[0];
            enc->stride = frame->linesize[0];
            enc->width  = avctx->width;
            enc->height = avctx->height;
            ff_texturedsp_exec_compress_threads(avctx, enc);

            if (ctx->opt_compressor == HAP_COMP_NONE) {
                ctx->chunks[0].compressor = HAP_COMP_NONE;
                ctx->chunks[0].compressed_offset = 0;
                ctx->chunks[0].compressed_size = tex_size;
                compressed_size[t] = (int)tex_size;
            } else {
                ctx->tex_size = tex_size;
                ctx->max_snappy = t == 0 ? max_snappy_main : max_snappy_alpha;
                ctx->tex_buf = (t == 0) ? tex_buf_main : ctx->tex_buf_alpha;

                compressed_size[t] = hap_compress_frame(avctx, texture_dst);
                if (compressed_size[t] < 0)
                    return compressed_size[t];
            }

            if (tex_header_type[t] == HAP_HDR_SHORT &&
                hap_texture_section_length(chunk_count, (size_t)compressed_size[t]) > HAP_UINT24_MAX) {
                av_log(avctx, AV_LOG_ERROR, "HapM texture section too large for short header.\n");
                return AVERROR_INVALIDDATA;
            }

            hap_write_texture_header(ctx,
                                     pkt->data + header_offset,
                                     tex_formats[t],
                                     chunk_count,
                                     compressed_size[t] + tex_header_len[t],
                                     tex_header_type[t]);

            offset = data_offset + compressed_size[t];
        }

        ctx->tex_size = tex_size_main;
        ctx->max_snappy = max_snappy_main;
        ctx->tex_buf = tex_buf_main;

        if (top_header_type == HAP_HDR_SHORT &&
            (size_t)offset - top_header_len > HAP_UINT24_MAX) {
            av_log(avctx, AV_LOG_ERROR, "HapM frame too large for short header.\n");
            return AVERROR_INVALIDDATA;
        }

        bytestream2_init_writer(&pbc, pkt->data, offset);
        hap_write_section_header(&pbc, top_header_type,
                                 offset - top_header_len,
                                 HAP_FMT_HAPM);

        av_shrink_packet(pkt, offset);
        *got_packet = 1;
        return 0;
    }
}

static av_cold int hap_init(AVCodecContext *avctx)
{
    HapContext *ctx = avctx->priv_data;
    TextureDSPEncContext dxtc;
    int corrected_chunk_count;
    int block_count;
    int ret = av_image_check_size(avctx->width, avctx->height, 0, avctx);

    if (ret < 0) {
        av_log(avctx, AV_LOG_ERROR, "Invalid video size %dx%d.\n",
               avctx->width, avctx->height);
        return ret;
    }

    if (avctx->width % 4 || avctx->height % 4) {
        av_log(avctx, AV_LOG_ERROR, "Video size %dx%d is not multiple of 4.\n",
               avctx->width, avctx->height);
        return AVERROR_INVALIDDATA;
    }

    if (ctx->opt_tex_fmt == HAP_FMT_BPTC_UF) {
        switch (avctx->pix_fmt) {
        case AV_PIX_FMT_GBRPF32LE:  case AV_PIX_FMT_GBRPF32BE:
        case AV_PIX_FMT_GBRAPF32LE: case AV_PIX_FMT_GBRAPF32BE:
        case AV_PIX_FMT_GBRPF16LE:  case AV_PIX_FMT_GBRPF16BE:
        case AV_PIX_FMT_GBRAPF16LE: case AV_PIX_FMT_GBRAPF16BE:
        case AV_PIX_FMT_RGBF16LE:   case AV_PIX_FMT_RGBF16BE:
            break;
        default:
            /* RGBA64 is refused on purpose : normalized to [0,1], it
             * cannot carry HDR (see pix_fmts_haph). */
            av_log(avctx, AV_LOG_ERROR,
                   "HapH requires float input (gbrpf32, gbrapf32, gbrpf16, "
                   "gbrapf16 or rgbf16), got %s.\n",
                   av_get_pix_fmt_name(avctx->pix_fmt));
            return AVERROR(EINVAL);
        }
    }

    ff_texturedspenc_init(&dxtc);

    ctx->texture_count = 1;  /* Default to single texture */
    ctx->enc[0].raw_ratio = 16;

    switch (ctx->opt_tex_fmt) {
    case HAP_FMT_RGBDXT1:
        ctx->enc[0].tex_ratio = 8;
        avctx->codec_tag = MKTAG('H', 'a', 'p', '1');
        avctx->bits_per_coded_sample = 24;
        ctx->enc[0].tex_funct = dxtc.dxt1_block;
        break;
    case HAP_FMT_BPTC: {
        basisu_init();
        basisu_bc7_set_quality(ctx->opt_bc7_quality);
        ctx->enc[0].tex_ratio = 16;
        avctx->codec_tag = MKTAG('H', 'a', 'p', '7');
        avctx->bits_per_coded_sample = 32;
        ctx->enc[0].tex_funct = hap_bc7_encode_block;
        break;
    }
    case HAP_FMT_BPTC_UF: {
        basisu_init();
        basisu_bc6h_set_quality(ctx->opt_bc6_quality);
        av_log(avctx, AV_LOG_INFO, "Hap H profile: %s (basis_universal bc6hf)\n",
               hap_bc6h_profile_name(ctx->opt_bc6_quality));

        ctx->enc[0].tex_ratio = 16;
        ctx->enc[0].raw_ratio = 32; /* RGBA half-float = 4 x uint16 = 8 bytes/pixel, 4 pixels wide = 32 */
        avctx->codec_tag = MKTAG('H', 'a', 'p', 'H');
        avctx->bits_per_coded_sample = 48;
        ctx->enc[0].tex_funct = basisu_bc6h_encode_block;
        break;
    }
    case HAP_FMT_RGBADXT5:
        ctx->enc[0].tex_ratio = 16;
        avctx->codec_tag = MKTAG('H', 'a', 'p', '5');
        avctx->bits_per_coded_sample = 32;
        ctx->enc[0].tex_funct = dxtc.dxt5_block;
        break;
    case HAP_FMT_YCOCGDXT5:
        ctx->enc[0].tex_ratio = 16;
        avctx->codec_tag = MKTAG('H', 'a', 'p', 'Y');
        avctx->bits_per_coded_sample = 24;
        ctx->enc[0].tex_funct = dxtc.dxt5ys_block;
        break;
    case HAP_FMT_RGTC1:
        ctx->enc[0].tex_ratio = 8;
        avctx->codec_tag = MKTAG('H', 'a', 'p', 'A');
        avctx->bits_per_coded_sample = 8;
        if (avctx->pix_fmt == AV_PIX_FMT_GRAY8) {
            ctx->enc[0].raw_ratio = TEXTURE_BLOCK_W;
            ctx->enc[0].tex_funct = dxtc.rgtc1u_gray_block;
        } else {
            ctx->enc[0].tex_funct = dxtc.rgtc1u_alpha_block;
        }
        break;
    case HAP_FMT_HAPM:
        /* HapM uses two textures: DXT5-YCoCg (16 bytes) + RGTC1 alpha (8 bytes) */
        ctx->texture_count = 2;
        ctx->enc[0].tex_ratio = 16;
        ctx->enc[1].tex_ratio = 8;
        avctx->codec_tag = MKTAG('H', 'a', 'p', 'M');
        avctx->bits_per_coded_sample = 32;
        ctx->enc[0].tex_funct = dxtc.dxt5ys_block;
        ctx->enc[1].tex_funct = dxtc.rgtc1u_alpha_block;
        ctx->enc[1].raw_ratio = 16;
        ctx->enc[1].slice_count = av_clip(avctx->thread_count, 1, avctx->height / TEXTURE_BLOCK_H);
        break;
    default:
        av_log(avctx, AV_LOG_ERROR, "Invalid format %02X\n", ctx->opt_tex_fmt);
        return AVERROR_INVALIDDATA;
    }
    ctx->enc[0].slice_count = av_clip(avctx->thread_count, 1, avctx->height / TEXTURE_BLOCK_H);

    block_count = (avctx->width  / TEXTURE_BLOCK_W) *
                  (avctx->height / TEXTURE_BLOCK_H);

    /* Texture compression ratio is constant, so can we computer
     * beforehand the final size of the uncompressed buffer. */
    ctx->tex_size = block_count * ctx->enc[0].tex_ratio;
    if (ctx->texture_count == 2)
        ctx->tex_size_alpha = block_count * ctx->enc[1].tex_ratio;
    else
        ctx->tex_size_alpha = 0;

    switch (ctx->opt_compressor) {
    case HAP_COMP_NONE:
        /* No benefit chunking uncompressed data */
        corrected_chunk_count = 1;

        ctx->max_snappy = ctx->tex_size;
        ctx->max_snappy_alpha = ctx->tex_size_alpha;
        ctx->tex_buf = NULL;
        ctx->tex_buf_alpha = NULL;
        break;
    case HAP_COMP_SNAPPY:
        /* Round the chunk count to divide evenly on DXT block edges */
        corrected_chunk_count = av_clip(ctx->opt_chunk_count, 1, HAP_MAX_CHUNKS);
        while (block_count % corrected_chunk_count != 0) {
            corrected_chunk_count--;
        }

        ctx->max_snappy = snappy_max_compressed_length(ctx->tex_size / corrected_chunk_count);
        ctx->tex_buf = av_malloc(ctx->tex_size);
        if (!ctx->tex_buf) {
            return AVERROR(ENOMEM);
        }
        if (ctx->texture_count == 2) {
            ctx->max_snappy_alpha = snappy_max_compressed_length(ctx->tex_size_alpha / corrected_chunk_count);
            ctx->tex_buf_alpha = av_malloc(ctx->tex_size_alpha);
            if (!ctx->tex_buf_alpha) {
                av_freep(&ctx->tex_buf);
                return AVERROR(ENOMEM);
            }
        }
        break;
    default:
        av_log(avctx, AV_LOG_ERROR, "Invalid compressor %02X\n", ctx->opt_compressor);
        return AVERROR_INVALIDDATA;
    }
    if (corrected_chunk_count != ctx->opt_chunk_count) {
        av_log(avctx, AV_LOG_INFO, "%d chunks requested but %d used.\n",
                                    ctx->opt_chunk_count, corrected_chunk_count);
    }
    ret = ff_hap_set_chunk_count(ctx, corrected_chunk_count, 1);
    if (ret != 0)
        return ret;

    return 0;
}

static av_cold int hap_close(AVCodecContext *avctx)
{
    HapContext *ctx = avctx->priv_data;

    ff_hap_free_context(ctx);

    return 0;
}

#define OFFSET(x) offsetof(HapContext, x)
#define FLAGS     AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_ENCODING_PARAM
static const AVOption options[] = {
    { "format", NULL, OFFSET(opt_tex_fmt), AV_OPT_TYPE_INT, { .i64 = HAP_FMT_RGBDXT1 }, HAP_FMT_RGTC1, HAP_FMT_YCOCGDXT5, FLAGS, .unit = "format" },
        { "hap",       "Hap 1 (DXT1 textures)", 0, AV_OPT_TYPE_CONST, { .i64 = HAP_FMT_RGBDXT1   }, 0, 0, FLAGS, .unit = "format" },
        { "hap_r",     "Hap R (BC7 textures)", 0, AV_OPT_TYPE_CONST, { .i64 = HAP_FMT_BPTC }, 0, 0, FLAGS, .unit = "format" },
        { "hap_h",     "Hap HDR (BC6U textures)", 0, AV_OPT_TYPE_CONST, { .i64 = HAP_FMT_BPTC_UF }, 0, 0, FLAGS, .unit = "format" },
        { "hap_alpha", "Hap Alpha (DXT5 textures)", 0, AV_OPT_TYPE_CONST, { .i64 = HAP_FMT_RGBADXT5  }, 0, 0, FLAGS, .unit = "format" },
        { "hap_q",     "Hap Q (DXT5-YCoCg textures)", 0, AV_OPT_TYPE_CONST, { .i64 = HAP_FMT_YCOCGDXT5 }, 0, 0, FLAGS, .unit = "format" },
        { "hap_a",     "Hap Alpha-Only (RGTC1 textures)", 0, AV_OPT_TYPE_CONST, { .i64 = HAP_FMT_RGTC1 }, 0, 0, FLAGS, .unit = "format" },
        { "hap_m",     "Hap M (DXT5-YCoCg + RGTC1 alpha)", 0, AV_OPT_TYPE_CONST, { .i64 = HAP_FMT_HAPM }, 0, 0, FLAGS, .unit = "format" },
    { "bc7_quality", "BC7 quality level (Hap R only)", OFFSET(opt_bc7_quality), AV_OPT_TYPE_INT, { .i64 = 3 }, 0, BASISU_BC7_QUALITY_MAX, FLAGS },
    { "bc6_quality", "BC6 quality level (Hap H only, 0-4)", OFFSET(opt_bc6_quality), AV_OPT_TYPE_INT, { .i64 = 2 }, 0, 4, FLAGS },
    { "chunks", "chunk count", OFFSET(opt_chunk_count), AV_OPT_TYPE_INT, {.i64 = 1 }, 1, HAP_MAX_CHUNKS, FLAGS, },
    { "compressor", "second-stage compressor", OFFSET(opt_compressor), AV_OPT_TYPE_INT, { .i64 = HAP_COMP_SNAPPY }, HAP_COMP_NONE, HAP_COMP_SNAPPY, FLAGS, .unit = "compressor" },
        { "none",       "None", 0, AV_OPT_TYPE_CONST, { .i64 = HAP_COMP_NONE }, 0, 0, FLAGS, .unit = "compressor" },
        { "snappy",     "Snappy", 0, AV_OPT_TYPE_CONST, { .i64 = HAP_COMP_SNAPPY }, 0, 0, FLAGS, .unit = "compressor" },
    { NULL },
};

static const AVClass hapenc_class = {
    .class_name = "Hap encoder",
    .item_name  = av_default_item_name,
    .option     = options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFCodec ff_hap_encoder = {
    .p.name         = "hap",
    CODEC_LONG_NAME("Vidvox Hap"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_HAP,
    .p.capabilities = AV_CODEC_CAP_DR1 | AV_CODEC_CAP_SLICE_THREADS |
                      AV_CODEC_CAP_ENCODER_REORDERED_OPAQUE,
    .priv_data_size = sizeof(HapContext),
    .p.priv_class   = &hapenc_class,
    .init           = hap_init,
    FF_CODEC_ENCODE_CB(hap_encode),
    .close          = hap_close,
    /* Union of hap_get_supported_config's lists (what -h encoder=hap shows). */
    CODEC_PIXFMTS(AV_PIX_FMT_RGBA, AV_PIX_FMT_GRAY8,
                  AV_PIX_FMT_GBRPF32LE, AV_PIX_FMT_GBRAPF32LE,
                  AV_PIX_FMT_GBRPF16LE, AV_PIX_FMT_GBRAPF16LE,
                  AV_PIX_FMT_RGBF16),
    .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP,
    .get_supported_config = hap_get_supported_config,
};
