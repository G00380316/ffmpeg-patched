/*
 * raw ADTS AAC demuxer
 * Copyright (c) 2008 Michael Niedermayer <michaelni@gmx.at>
 * Copyright (c) 2009 Robert Swain ( rob opendot cl )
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

#include "libavutil/avassert.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "avformat.h"
#include "avio_internal.h"
#include "demux.h"
#include "internal.h"
#include "id3v1.h"
#include "id3v2.h"
#include "apetag.h"

#define ADTS_HEADER_SIZE 7

/* A tag between frames is held whole to be read, and one stating more than
 * the first bound is passed over unread. One that is not held -- stating more
 * than the second bound where the input's size is not known, as a station's
 * stream that never ends, or more than is left of an input whose size is
 * known -- is walked: its frames of up to the third bound are read, the
 * others -- a cover -- passed over, to the end it states, or the input's, or
 * to the first header that is not a frame's, from where the next frame is
 * looked for. A cover is so searched for frames only where a size before it
 * is misread: a v2.4 frame of more than the third bound whose size is plain
 * bytes that read as syncsafe. Ordinary tags, a title or a timestamp, are a
 * few hundred bytes. */
#define ADTS_MAX_ID3_SIZE         (16 << 20)
#define ADTS_MAX_UNSIZED_ID3_SIZE (1 << 20)
#define ADTS_MAX_WALKED_FRAME     (64 << 10)
/* What the tags between frames set in the context's metadata: no value of
 * more than the third bound; new keys and longer values while it holds
 * fewer than the first two; and, past them, a value of up to the fourth,
 * a title, replacing the one its key names. */
#define ADTS_MAX_ID3_ENTRIES      256
#define ADTS_MAX_ID3_METADATA     (1 << 20)
#define ADTS_MAX_ID3_VALUE        (64 << 10)
#define ADTS_SHORT_ID3_VALUE      256

static int adts_aac_probe(const AVProbeData *p)
{
    int max_frames = 0, first_frames = 0;
    int fsize, frames;
    const uint8_t *buf0 = p->buf;
    const uint8_t *buf2;
    const uint8_t *buf;
    const uint8_t *end = buf0 + p->buf_size - 7;

    buf = buf0;

    for (; buf < end; buf = buf2 + 1) {
        buf2 = buf;

        for (frames = 0; buf2 < end; frames++) {
            uint32_t header = AV_RB16(buf2);
            if ((header & 0xFFF6) != 0xFFF0) {
                if (buf != buf0) {
                    // Found something that isn't an ADTS header, starting
                    // from a position other than the start of the buffer.
                    // Discard the count we've accumulated so far since it
                    // probably was a false positive.
                    frames = 0;
                }
                break;
            }
            fsize = (AV_RB32(buf2 + 3) >> 13) & 0x1FFF;
            if (fsize < 7)
                break;
            fsize = FFMIN(fsize, end - buf2);
            buf2 += fsize;
        }
        max_frames = FFMAX(max_frames, frames);
        if (buf == buf0)
            first_frames = frames;
    }

    if (first_frames >= 3)
        return AVPROBE_SCORE_EXTENSION + 1;
    else if (max_frames > 100)
        return AVPROBE_SCORE_EXTENSION;
    else if (max_frames >= 3)
        return AVPROBE_SCORE_EXTENSION / 2;
    else if (first_frames >= 1)
        return 1;
    else
        return 0;
}

static int adts_aac_resync(AVFormatContext *s)
{
    uint16_t state;
    int64_t start_pos = avio_tell(s->pb);

    // skip data until an ADTS frame is found
    state = avio_r8(s->pb);
    while (!avio_feof(s->pb) &&
           (avio_tell(s->pb) - start_pos) < s->probesize) {
        state = (state << 8) | avio_r8(s->pb);
        if ((state >> 4) != 0xFFF)
            continue;
        avio_seek(s->pb, -2, SEEK_CUR);
        break;
    }
    if (s->pb->eof_reached)
        return AVERROR_EOF;
    if ((state >> 4) != 0xFFF)
        return AVERROR_INVALIDDATA;

    return 0;
}

static int adts_aac_read_header(AVFormatContext *s)
{
    AVStream *st;
    int ret;

    st = avformat_new_stream(s, NULL);
    if (!st)
        return AVERROR(ENOMEM);

    st->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    st->codecpar->codec_id   = AV_CODEC_ID_AAC;
    ffstream(st)->need_parsing = AVSTREAM_PARSE_FULL_RAW;

    ff_id3v1_read(s);
    if ((s->pb->seekable & AVIO_SEEKABLE_NORMAL) &&
        !av_dict_count(s->metadata)) {
        int64_t cur = avio_tell(s->pb);
        ff_ape_parse_tag(s);
        avio_seek(s->pb, cur, SEEK_SET);
    }

    ret = adts_aac_resync(s);
    if (ret < 0)
        return ret;

    // LCM of all possible ADTS sample rates
    avpriv_set_pts_info(st, 64, 1, 28224000);

    return 0;
}


/**
 * Merge src into *dst as av_dict_copy() does, within bounds counted over
 * *dst and what others already hold (entries, and bytes of keys and values):
 * a value of more than max_value bytes is left out; a new key is added while
 * fewer than max_entries entries are held and the bytes stay within
 * max_size; a longer value replaces the one its key names while the bytes
 * stay within max_size; and a value of up to short_value bytes, or one no
 * longer than it replaces, always replaces it, so a title goes on changing.
 * Past max_size, what is held grows so by at most short_value bytes for
 * each entry.
 */
static int merge_metadata_bounded(AVDictionary **dst, const AVDictionary *src,
                                  int others_entries, int64_t others_size,
                                  int max_entries, int64_t max_size,
                                  int64_t max_value, int64_t short_value)
{
    const AVDictionaryEntry *e = NULL, *old;
    int64_t size = others_size;
    int ret;

    while ((e = av_dict_iterate(*dst, e)))
        size += strlen(e->key) + strlen(e->value);
    e = NULL;
    while ((e = av_dict_iterate(src, e))) {
        int64_t length = strlen(e->value), grows;

        if (length > max_value)
            continue;
        if ((old = av_dict_get(*dst, e->key, NULL, 0))) {
            grows = length - (int64_t)strlen(old->value);
            if (length > short_value && grows > 0 && size + grows > max_size)
                continue;
        } else {
            grows = strlen(e->key) + length;
            if (others_entries + av_dict_count(*dst) >= max_entries ||
                size + grows > max_size)
                continue;
        }
        if ((ret = av_dict_set(dst, e->key, e->value, 0)) < 0)
            return ret;
        size += grows;
    }
    return 0;
}

/**
 * Read a tag held in memory into the context's metadata.
 */
static int read_held_id3(AVFormatContext *s, const uint8_t *data, int size)
{
    AVDictionary *metadata = NULL;
    FFIOContext pb;
    ID3v2ExtraMeta *id3v2_extra_meta;
    int ret;

    ffio_init_read_context(&pb, data, size);
    ff_id3v2_read_dict(&pb.pub, &metadata, ID3v2_DEFAULT_MAGIC, &id3v2_extra_meta);
    if ((ret = ff_id3v2_parse_priv_dict(&metadata, id3v2_extra_meta)) < 0)
        goto end;

    if (metadata) {
        if ((ret = merge_metadata_bounded(&s->metadata, metadata, 0, 0,
                                          ADTS_MAX_ID3_ENTRIES,
                                          ADTS_MAX_ID3_METADATA,
                                          ADTS_MAX_ID3_VALUE,
                                          ADTS_SHORT_ID3_VALUE)) < 0)
            goto end;
        s->event_flags |= AVFMT_EVENT_FLAG_METADATA_UPDATED;
    }

end:
    ff_id3v2_free_extra_meta(&id3v2_extra_meta);
    av_dict_free(&metadata);
    return ret;
}

/**
 * Return 1 if id, of n bytes, is a frame's: capitals and digits.
 */
static int is_frame_id(const uint8_t *id, int n)
{
    for (int i = 0; i < n; i++)
        if ((id[i] < 'A' || id[i] > 'Z') && (id[i] < '0' || id[i] > '9'))
            return 0;
    return 1;
}

/**
 * Return 1 if a frame of a walked v2.4 tag can end end bytes into data, of
 * which got were read, with left bytes of the tag from data's start: at the
 * tag's end, or at a frame's header or padding, as check_tag() in id3v2.c
 * takes one.
 */
static int frame_can_end(const uint8_t *data, int64_t got, int64_t end, int64_t left)
{
    if (end == left)
        return 1;
    if (end + 4 > got || end + 4 > left)
        return 0;
    return !AV_RB32(data + end) || is_frame_id(data + end, 4);
}

/**
 * Read a tag between frames without holding it: walk its frames, read those
 * of up to ADTS_MAX_WALKED_FRAME bytes into a tag of their own and pass over
 * the others, to the end the tag states, or the input's, or to the first
 * header that is not a frame's, from where the next frame is looked for.
 * The walk goes by the tag's sizes, not by the size an input states, so a
 * frame running past an input that states less than it holds is passed over
 * as the tag states, not searched for frames.
 * header is the tag's, already read. An extended header is passed over; an
 * unsynchronised tag's frames are kept as they are, its reversal left to the
 * reader, which reads them as it reads any unsynchronised tag.
 */
static int walk_id3(AVFormatContext *s, const uint8_t *header)
{
    AVIOContext *pb = s->pb, *kept;
    int version = header[3], flags = header[5];
    int header_size = version == 2 ? 6 : 10;
    int64_t left = ff_id3v2_tag_len(header) - ID3v2_HEADER_SIZE -
                   (flags & 0x10 ? ID3v2_HEADER_SIZE : 0);
    uint8_t frame[10], *frames = NULL;
    int ret = 0, size, stray = 0;

    if (version < 2 || version > 4)
        return adts_aac_resync(s);
    if ((ret = avio_open_dyn_buf(&kept)) < 0)
        return ret;
    avio_write(kept, header, ID3v2_HEADER_SIZE);

    if (version > 2 && flags & 0x40) {
        /* The extended header, passed over by its stated size, as the
         * reader passes over it. */
        uint8_t length[4];
        int64_t extended;

        if (left < 4 || avio_read(pb, length, 4) != 4) {
            stray = 1;
            left = 0;
        } else {
            extended = (length[0] & 0x7F) << 21 | (length[1] & 0x7F) << 14 |
                       (length[2] & 0x7F) << 7  | (length[3] & 0x7F);
            if (version == 4)
                extended -= 4;
            left -= 4;
            if (extended < 0 || extended > left) {
                stray = 1;
                left = 0;
            } else {
                avio_skip(pb, extended);
                left -= extended;
            }
        }
    }

    while (left >= header_size) {
        int64_t frame_size;

        /* The header can be sought back over, and a small v2.4 frame and the
         * next header read ahead, on an input that cannot seek. */
        ffio_ensure_seekback(pb, header_size +
                                 (version == 4 ? ADTS_MAX_WALKED_FRAME + 4 : 0));
        if (avio_read(pb, frame, header_size) != header_size)
            break;
        left -= header_size;
        if (!frame[0]) {
            /* Padding, to the end the tag states. */
            if (left > ADTS_MAX_ID3_SIZE) {
                stray = 1;
                break;
            }
            avio_skip(pb, left);
            left = 0;
            break;
        }
        if (!is_frame_id(frame, version == 2 ? 3 : 4)) {
            /* Not a frame: it may be the next frame's start. */
            avio_seek(pb, -header_size, SEEK_CUR);
            stray = 1;
            break;
        }
        if (version == 2)
            frame_size = AV_RB24(frame + 3);
        else if (version == 3 || (frame[4] | frame[5] | frame[6] | frame[7]) & 0x80)
            frame_size = AV_RB32(frame + 4);
        else {
            /* A v2.4 size is syncsafe, but some writers put plain bytes:
             * for a small frame, the reading is taken whose end is a frame's
             * header, padding or the tag's end, syncsafe first. */
            int64_t safe  = frame[4] << 21 | frame[5] << 14 | frame[6] << 7 | frame[7];
            int64_t plain = AV_RB32(frame + 4);

            frame_size = safe;
            if (plain != safe && plain <= ADTS_MAX_WALKED_FRAME && plain <= left) {
                int64_t want = FFMIN(plain + 4, left);
                uint8_t *ahead = av_malloc(want);
                int got;

                if (!ahead) {
                    ret = AVERROR(ENOMEM);
                    break;
                }
                got = avio_read(pb, ahead, want);
                if (got > 0) {
                    if (!frame_can_end(ahead, got, safe, left) &&
                        frame_can_end(ahead, got, plain, left))
                        frame_size = plain;
                    avio_seek(pb, -got, SEEK_CUR);
                }
                av_free(ahead);
            }
        }
        if (frame_size > left || frame_size > ADTS_MAX_ID3_SIZE) {
            avio_seek(pb, -header_size, SEEK_CUR);
            stray = 1;
            break;
        }
        if (frame_size <= ADTS_MAX_WALKED_FRAME &&
            avio_tell(kept) + header_size + frame_size <= ADTS_MAX_UNSIZED_ID3_SIZE) {
            uint8_t buffer[4096];
            int64_t copied = 0;

            if (version == 4) {
                /* Kept with its size as the walk read it, syncsafe, so the
                 * reader does not have to tell the two apart again with the
                 * frames passed over missing. */
                frame[4] = frame_size >> 21 & 0x7F;
                frame[5] = frame_size >> 14 & 0x7F;
                frame[6] = frame_size >>  7 & 0x7F;
                frame[7] = frame_size       & 0x7F;
            }
            avio_write(kept, frame, header_size);
            while (copied < frame_size) {
                int n = avio_read(pb, buffer, FFMIN(sizeof(buffer), frame_size - copied));
                if (n <= 0)
                    break;
                avio_write(kept, buffer, n);
                copied += n;
            }
            if (copied < frame_size)
                break;
        } else if (avio_skip(pb, frame_size) < 0) {
            /* A frame running past the input's end, which a seek cannot
             * pass: what is left of it is read and let go, so that its bytes
             * are not searched for frames. */
            uint8_t buffer[4096];
            int64_t passed = 0;
            int n;

            while (passed < frame_size &&
                   (n = avio_read(pb, buffer, FFMIN(sizeof(buffer), frame_size - passed))) > 0)
                passed += n;
            if (passed < frame_size)
                break;
        }
        left -= frame_size;
    }
    if (!stray && !left && flags & 0x10)
        avio_skip(pb, ID3v2_HEADER_SIZE); /* the footer */

    size = avio_close_dyn_buf(kept, &frames);
    if (ret >= 0 && size > ID3v2_HEADER_SIZE) {
        /* The frames read, as a tag of their own: unsynchronised as the
         * tag was, without its extended header or footer -- and, for v2.2,
         * compressed as the tag was, which the reader refuses. */
        int body = size - ID3v2_HEADER_SIZE;

        frames[5] = flags & (version == 2 ? 0xC0 : 0x80);
        frames[6] = body >> 21 & 0x7F;
        frames[7] = body >> 14 & 0x7F;
        frames[8] = body >>  7 & 0x7F;
        frames[9] = body       & 0x7F;
        ret = read_held_id3(s, frames, size);
    }
    av_free(frames);
    if (ret < 0)
        return ret;
    if (stray) {
        av_log(s, AV_LOG_WARNING,
               "ID3v2 tag between frames ends early; looking for the next frame.\n");
        return adts_aac_resync(s);
    }
    return 0;
}

static int handle_id3(AVFormatContext *s, AVPacket *pkt)
{
    uint8_t header[ID3v2_HEADER_SIZE];
    int ret, len = ff_id3v2_tag_len(pkt->data);
    int64_t size = avio_size(s->pb), pos;

    if (size > 0 ? len - pkt->size > size - avio_tell(s->pb)
                 : len > ADTS_MAX_UNSIZED_ID3_SIZE) {
        /* No tag runs past the end of its input, and one on an input of
         * unknown size may take long to arrive: walked, not held. */
        memcpy(header, pkt->data, ID3v2_HEADER_SIZE);
        av_packet_unref(pkt);
        return walk_id3(s, header);
    }
    if (len > ADTS_MAX_ID3_SIZE) {
        av_log(s, AV_LOG_WARNING,
               "ID3v2 tag of %d bytes between frames skipped unread.\n", len);
        pos = avio_skip(s->pb, len - pkt->size);
        av_packet_unref(pkt);
        return pos < 0 ? (int)pos : 0;
    }

    ret = av_append_packet(s->pb, pkt, len - pkt->size);
    if (ret < 0)
        return ret;

    ret = read_held_id3(s, pkt->data, pkt->size);
    av_packet_unref(pkt);
    return ret;
}

static int adts_aac_read_packet(AVFormatContext *s, AVPacket *pkt)
{
    int ret, fsize;

retry:
    ret = av_get_packet(s->pb, pkt, ADTS_HEADER_SIZE);
    if (ret < 0)
        return ret;

    if (ret < ADTS_HEADER_SIZE)
        return AVERROR_INVALIDDATA;

    if ((AV_RB16(pkt->data) >> 4) != 0xfff) {
        // Parse all the ID3 headers between frames
        int append = ID3v2_HEADER_SIZE - ADTS_HEADER_SIZE;

        av_assert2(append > 0);
        ret = av_append_packet(s->pb, pkt, append);
        if (ret != append)
            return AVERROR_INVALIDDATA;
        if (!ff_id3v2_match(pkt->data, ID3v2_DEFAULT_MAGIC)) {
            av_packet_unref(pkt);
            ret = adts_aac_resync(s);
        } else
            ret = handle_id3(s, pkt);
        if (ret < 0)
            return ret;

        goto retry;
    }

    fsize = (AV_RB32(pkt->data + 3) >> 13) & 0x1FFF;
    if (fsize < ADTS_HEADER_SIZE)
        return AVERROR_INVALIDDATA;

    ret = av_append_packet(s->pb, pkt, fsize - pkt->size);

    return ret;
}

const FFInputFormat ff_aac_demuxer = {
    .p.name       = "aac",
    .p.long_name  = NULL_IF_CONFIG_SMALL("raw ADTS AAC (Advanced Audio Coding)"),
    .p.flags      = AVFMT_GENERIC_INDEX,
    .p.extensions = "aac",
    .p.mime_type  = "audio/aac,audio/aacp,audio/x-aac",
    .flags_internal = FF_INFMT_FLAG_ID3V2_AUTO,
    .read_probe   = adts_aac_probe,
    .read_header  = adts_aac_read_header,
    .read_packet  = adts_aac_read_packet,
    .raw_codec_id = AV_CODEC_ID_AAC,
};
