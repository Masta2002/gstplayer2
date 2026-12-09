/*
 * What the caps do not say about an audio track, read from its frames: E-AC-3
 * with Atmos (JOC), the DTS profile (DTS-HD MA, DTS:X, HRA, Express, ES,
 * 96/24) and the real channel count of DTS-HD MA / HRA (GStreamer gives the
 * core's 5.1) and of E-AC-3 / AAC when the caps have none. C port of the
 * parsers in OpenBh's servicemp3 (BlackHole/enigma2 022c8c39c, a2e44e24d,
 * d7e9f930c, cc49d84d2), which follow FFmpeg (eac3, dca_xll, dca_exss).
 *
 * A probe on each playbin audio pad (they all get data, also the inactive
 * ones) looks at the first frames and takes itself off; a result makes the
 * track lists go out again with it.
 */
#include <string.h>

#include "backend-internal.h"

#define AI_MAX 16
#define AI_EAC3_FRAMES 200
#define AI_DTS_FRAMES 64

typedef struct
{
    const guint8 *data;
    gsize size;
    gsize bitpos;
    gboolean swap16;
    gboolean ok;
} BitReader_t;

static guint BrRead(BitReader_t *br, guint bits)
{
    guint value = 0;
    guint i;
    if (!br->ok || bits > 32 || br->bitpos + bits > br->size * 8)
    {
        br->ok = FALSE;
        return 0;
    }
    for (i = 0; i < bits; ++i)
    {
        gsize bytepos = br->bitpos >> 3;
        if (br->swap16)
        {
            bytepos ^= 1;
            if (bytepos >= br->size)
            {
                br->ok = FALSE;
                return 0;
            }
        }
        value = (value << 1) | ((br->data[bytepos] >> (7 - (br->bitpos & 7))) & 1);
        ++br->bitpos;
    }
    return value;
}

static void BrSkip(BitReader_t *br, guint bits)
{
    if (!br->ok || br->bitpos + bits > br->size * 8)
    {
        br->ok = FALSE;
    }
    else
    {
        br->bitpos += bits;
    }
}

static BitReader_t BrInit(const guint8 *data, gsize size, gboolean swap16)
{
    BitReader_t br = { data, size, 0, swap16, TRUE };
    return br;
}

/* ---- E-AC-3 ---- */

/* one E-AC-3 syncframe: its size and the Atmos (JOC) flag of the
 * additional bitstream info (FFmpeg flag_ec3_extension_type_a) */
static gboolean Eac3Frame(const guint8 *data, gsize size, gboolean swap16, guint *frame_size, gboolean *atmos)
{
    BitReader_t br = BrInit(data, size, swap16);
    guint frame_type, substreamid, sr_code, num_blocks = 6, channel_mode, bitstream_id, i;
    gboolean lfe_on;
    static const guint blocks[4] = { 1, 2, 3, 6 };

    *frame_size = 0;
    *atmos = FALSE;
    if (!data || size < 7 || 0x0b77 != BrRead(&br, 16))
    {
        return FALSE;
    }
    frame_type = BrRead(&br, 2);
    substreamid = BrRead(&br, 3);
    *frame_size = (BrRead(&br, 11) + 1) << 1;
    sr_code = BrRead(&br, 2);
    if (3 == sr_code)
    {
        if (3 == BrRead(&br, 2))
        {
            return FALSE;
        }
    }
    else
    {
        num_blocks = blocks[BrRead(&br, 2)];
    }
    channel_mode = BrRead(&br, 3);
    lfe_on = 0 != BrRead(&br, 1);
    if (!br.ok || 3 == frame_type || 0 != substreamid || *frame_size < 7 || *frame_size > size)
    {
        return FALSE;
    }
    bitstream_id = BrRead(&br, 5);
    if (!br.ok || bitstream_id <= 10 || bitstream_id > 16)
    {
        return FALSE;
    }
    /* volume control */
    for (i = 0; i < (channel_mode ? 1U : 2U); ++i)
    {
        BrSkip(&br, 5);
        if (BrRead(&br, 1))
        {
            BrSkip(&br, 8);
        }
    }
    /* dependent stream channel map */
    if (1 == frame_type && BrRead(&br, 1))
    {
        BrSkip(&br, 16);
    }
    /* mixing metadata */
    if (BrRead(&br, 1))
    {
        if (channel_mode > 2)
        {
            BrSkip(&br, 2);
            if (channel_mode & 1)
            {
                BrSkip(&br, 6);
            }
            if (channel_mode & 4)
            {
                BrSkip(&br, 6);
            }
        }
        if (lfe_on && BrRead(&br, 1))
        {
            BrSkip(&br, 5);
        }
        if (0 == frame_type)
        {
            for (i = 0; i < (channel_mode ? 1U : 2U); ++i)
            {
                if (BrRead(&br, 1))
                {
                    BrSkip(&br, 6);
                }
            }
            if (BrRead(&br, 1))
            {
                BrSkip(&br, 6);
            }
            switch (BrRead(&br, 2))
            {
            case 1:
                BrSkip(&br, 5);
                break;
            case 2:
                BrSkip(&br, 12);
                break;
            case 3:
                BrSkip(&br, (BrRead(&br, 5) + 2) << 3);
                break;
            default:
                break;
            }
            if (channel_mode < 2)
            {
                for (i = 0; i < (channel_mode ? 1U : 2U); ++i)
                {
                    if (BrRead(&br, 1))
                    {
                        BrSkip(&br, 14);
                    }
                }
            }
            if (BrRead(&br, 1))
            {
                for (i = 0; i < num_blocks; ++i)
                {
                    if (1 == num_blocks || BrRead(&br, 1))
                    {
                        BrSkip(&br, 5);
                    }
                }
            }
        }
    }
    /* informational metadata */
    if (BrRead(&br, 1))
    {
        BrSkip(&br, 5);
        if (2 == channel_mode)
        {
            BrSkip(&br, 4);
        }
        if (channel_mode >= 6)
        {
            BrSkip(&br, 2);
        }
        for (i = 0; i < (channel_mode ? 1U : 2U); ++i)
        {
            if (BrRead(&br, 1))
            {
                BrSkip(&br, 8);
            }
        }
        if (3 != sr_code)
        {
            BrSkip(&br, 1);
        }
    }
    if (0 == frame_type && 6 != num_blocks)
    {
        BrSkip(&br, 1);
    }
    if (2 == frame_type)
    {
        gboolean have = (6 == num_blocks) || BrRead(&br, 1);
        if (have)
        {
            BrSkip(&br, 6);
        }
    }
    if (!br.ok)
    {
        return FALSE;
    }
    /* additional bitstream info */
    if (BrRead(&br, 1))
    {
        guint addbsil = BrRead(&br, 6);
        if (!br.ok || addbsil > 63)
        {
            return FALSE;
        }
        BrSkip(&br, 7);
        *atmos = br.ok && 0 != BrRead(&br, 1);
    }
    return br.ok;
}

static guint8 Ac3Byte(const guint8 *data, gsize pos, gboolean swap16)
{
    return swap16 ? data[pos ^ 1] : data[pos];
}

/* the size of an AC-3 core syncframe in front of the E-AC-3 extension */
static guint Ac3CoreFrameSize(const guint8 *data, gsize size, gboolean swap16)
{
    static const guint bitrates[19] = { 32, 40, 48, 56, 64, 80, 96, 112, 128, 160,
                                        192, 224, 256, 320, 384, 448, 512, 576, 640 };
    guint fscod, frame_size_code, bitstream_id, bitrate;
    if (!data || size < 7 || 0x0b != Ac3Byte(data, 0, swap16) || 0x77 != Ac3Byte(data, 1, swap16))
    {
        return 0;
    }
    fscod = Ac3Byte(data, 4, swap16) >> 6;
    frame_size_code = Ac3Byte(data, 4, swap16) & 0x3f;
    bitstream_id = Ac3Byte(data, 5, swap16) >> 3;
    if (bitstream_id > 10 || 3 == fscod || frame_size_code > 37)
    {
        return 0;
    }
    bitrate = bitrates[frame_size_code >> 1];
    switch (fscod)
    {
    case 0:
        return bitrate * 4;
    case 1:
        return (((bitrate * 320) / 147) + (frame_size_code & 1)) * 2;
    default:
        return bitrate * 6;
    }
}

static gboolean Eac3SetAtmos(const guint8 *data, gsize size, gboolean swap16)
{
    gsize offset = 0;
    guint frame;
    for (frame = 0; frame < 8 && offset + 7 <= size; ++frame)
    {
        guint frame_size = 0;
        gboolean atmos = FALSE;
        if ((Ac3Byte(data + offset, 5, swap16) >> 3) <= 10)
        {
            /* an AC-3 core first: skipped by its own size */
            frame_size = Ac3CoreFrameSize(data + offset, size - offset, swap16);
            if (!frame_size || frame_size > size - offset)
            {
                break;
            }
            offset += frame_size;
            continue;
        }
        if (!Eac3Frame(data + offset, size - offset, swap16, &frame_size, &atmos))
        {
            break;
        }
        if (atmos)
        {
            return TRUE;
        }
        if (!frame_size || frame_size > size - offset)
        {
            break;
        }
        offset += frame_size;
    }
    return FALSE;
}

/* a buffer beginning with an E-AC-3 frame (or an IEC 61937 burst of one) */
static gboolean Eac3HasAtmos(const guint8 *data, gsize size)
{
    if (!data || size < 7)
    {
        return FALSE;
    }
    if (0x0b == data[0] && 0x77 == data[1])
    {
        return Eac3SetAtmos(data, size, FALSE);
    }
    if (0x77 == data[0] && 0x0b == data[1])
    {
        return Eac3SetAtmos(data, size, TRUE);
    }
    if (size > 15 && 0x72 == data[0] && 0xf8 == data[1] && 0x1f == data[2] && 0x4e == data[3] && 0x77 == data[8] &&
        0x0b == data[9])
    {
        return Eac3SetAtmos(data + 8, size - 8, TRUE);
    }
    if (size > 15 && 0xf8 == data[0] && 0x72 == data[1] && 0x4e == data[2] && 0x1f == data[3] && 0x0b == data[8] &&
        0x77 == data[9])
    {
        return Eac3SetAtmos(data + 8, size - 8, FALSE);
    }
    return FALSE;
}

/* acmod + lfeon: the encoded speaker channels */
static guint Eac3Channels(const guint8 *data, gsize size)
{
    static const guint channels_for_acmod[8] = { 2, 1, 2, 3, 3, 4, 4, 5 };
    gboolean swap16 = FALSE;
    BitReader_t br;
    guint frame_type, substream_id, frame_size, sr_code, rate_or_blocks, acmod, lfeon, bsid;
    if (!data || size < 7)
    {
        return 0;
    }
    if (size > 15 && 0x72 == data[0] && 0xf8 == data[1] && 0x1f == data[2] && 0x4e == data[3])
    {
        data += 8;
        size -= 8;
        swap16 = TRUE;
    }
    else if (size > 15 && 0xf8 == data[0] && 0x72 == data[1] && 0x4e == data[2] && 0x1f == data[3])
    {
        data += 8;
        size -= 8;
    }
    else if (0x77 == data[0] && 0x0b == data[1])
    {
        swap16 = TRUE;
    }
    br = BrInit(data, size, swap16);
    if (0x0b77 != BrRead(&br, 16))
    {
        return 0;
    }
    frame_type = BrRead(&br, 2);
    substream_id = BrRead(&br, 3);
    frame_size = (BrRead(&br, 11) + 1) << 1;
    sr_code = BrRead(&br, 2);
    rate_or_blocks = BrRead(&br, 2);
    acmod = BrRead(&br, 3);
    lfeon = BrRead(&br, 1);
    bsid = BrRead(&br, 5);
    if (!br.ok || 3 == frame_type || 0 != substream_id || frame_size > size || bsid <= 10 || bsid > 16 ||
        (3 == sr_code && 3 == rate_or_blocks))
    {
        return 0;
    }
    return channels_for_acmod[acmod] + lfeon;
}

/* an AC-3 frame (bsid <= 8): acmod + lfeon, 0 for anything else */
static guint Ac3CoreChannels(const guint8 *data, gsize size)
{
    static const guint channels_for_acmod[8] = { 2, 1, 2, 3, 3, 4, 4, 5 };
    BitReader_t br;
    guint bsid, acmod;
    if (!data || size < 8 || 0x0b != data[0] || 0x77 != data[1])
    {
        return 0;
    }
    br = BrInit(data, size, FALSE);
    BrRead(&br, 16 + 16);         /* sync, crc1 (BrRead: 32 bits at most) */
    BrRead(&br, 2 + 6);           /* fscod, frmsizecod */
    bsid = BrRead(&br, 5);
    BrRead(&br, 3);               /* bsmod */
    acmod = BrRead(&br, 3);
    if ((acmod & 1) && 1 != acmod)
    {
        BrRead(&br, 2);           /* cmixlev */
    }
    if (acmod & 4)
    {
        BrRead(&br, 2);           /* surmixlev */
    }
    if (2 == acmod)
    {
        BrRead(&br, 2);           /* dsurmod */
    }
    if (!br.ok || bsid > 8)
    {
        return 0;
    }
    return channels_for_acmod[acmod] + BrRead(&br, 1);
}

/* an E-AC-3 dependent frame (7.1 / Atmos behind an AC-3 core or an
 * independent frame): the channels its chanmap adds - FFmpeg
 * ff_eac3_custom_channel_map_locations, the first five are the 5.1 ones
 * already there, pairs count two. 0 for any other frame */
static guint Eac3DependentChannels(const guint8 *data, gsize size)
{
    /* new channels per chanmap bit, bit 15 (MSB) = location 0 */
    static const guint added[16] = { 0, 0, 0, 0, 0, 2, 2, 1, 1, 2, 2, 2, 1, 2, 1, 0 };
    BitReader_t br;
    guint frame_type, acmod, bsid, chanmap, extra = 0, i;
    if (!data || size < 12 || 0x0b != data[0] || 0x77 != data[1])
    {
        return 0;
    }
    br = BrInit(data, size, FALSE);
    BrRead(&br, 16);
    frame_type = BrRead(&br, 2);
    BrRead(&br, 3 + 11 + 2 + 2); /* substream id, frame size, sample rate, blocks */
    acmod = BrRead(&br, 3);
    BrRead(&br, 1);              /* lfeon */
    bsid = BrRead(&br, 5);
    if (!br.ok || 1 != frame_type || bsid <= 10 || bsid > 16)
    {
        return 0;
    }
    BrRead(&br, 5);              /* dialnorm */
    if (BrRead(&br, 1))
    {
        BrRead(&br, 8);          /* compr */
    }
    if (0 == acmod)
    {
        BrRead(&br, 5);          /* dialnorm2 */
        if (BrRead(&br, 1))
        {
            BrRead(&br, 8);
        }
    }
    if (!BrRead(&br, 1))         /* chanmape */
    {
        return 0;
    }
    chanmap = BrRead(&br, 16);
    if (!br.ok)
    {
        return 0;
    }
    for (i = 0; i < 16; ++i)
    {
        if (chanmap & (1u << (15 - i)))
        {
            extra += added[i];
        }
    }
    return extra;
}

/* ---- DTS ---- */

static guint32 Be32(const guint8 *d)
{
    return ((guint32)d[0] << 24) | ((guint32)d[1] << 16) | ((guint32)d[2] << 8) | (guint32)d[3];
}

/* DTS-HD MA: the channels of the XLL channel sets (FFmpeg dca_xll) */
static guint DtsXllChannels(const guint8 *data, gsize size)
{
    gsize n;
    if (!data || size < 8)
    {
        return 0;
    }
    for (n = 0; n + 7 < size; ++n)
    {
        BitReader_t br;
        guint stream_version, common_header_size, frame_size_nbits, frame_size, channel_sets, set, total = 0;
        gsize sub_offset;
        gboolean valid = TRUE;
        if (0x41a29547 != Be32(data + n))
        {
            continue;
        }
        br = BrInit(data + n, size - n, FALSE);
        BrSkip(&br, 32);
        stream_version = BrRead(&br, 4) + 1;
        common_header_size = BrRead(&br, 8) + 1;
        frame_size_nbits = BrRead(&br, 5) + 1;
        if (!br.ok || 1 != stream_version || frame_size_nbits > 32)
        {
            continue;
        }
        frame_size = BrRead(&br, frame_size_nbits) + 1;
        channel_sets = BrRead(&br, 4) + 1;
        if (!br.ok || channel_sets > 3 || common_header_size > size - n || frame_size < common_header_size ||
            frame_size > (240U << 10))
        {
            continue;
        }
        sub_offset = common_header_size;
        for (set = 0; set < channel_sets; ++set)
        {
            BitReader_t ch;
            guint header_size, channels, freq_modifier, replacement;
            gsize sub_size;
            if (sub_offset >= size - n || size - n - sub_offset < 2)
            {
                valid = FALSE;
                break;
            }
            sub_size = size - n - sub_offset;
            ch = BrInit(data + n + sub_offset, sub_size, FALSE);
            header_size = BrRead(&ch, 10) + 1;
            channels = BrRead(&ch, 4) + 1;
            if (!ch.ok || header_size > sub_size || channels > 8 || total + channels > 8)
            {
                valid = FALSE;
                break;
            }
            BrSkip(&ch, channels + 5 + 5 + 4); /* residual_encode, pcm / storage bit res, frequency */
            freq_modifier = BrRead(&ch, 2);
            replacement = BrRead(&ch, 2);
            if (!ch.ok || 0 != freq_modifier || 0 != replacement)
            {
                valid = FALSE;
                break;
            }
            if (channel_sets > 1)
            {
                gboolean primary = 0 != BrRead(&ch, 1);
                if (BrRead(&ch, 1)) /* dmix_present */
                {
                    BrRead(&ch, 1);
                    if (primary)
                    {
                        BrSkip(&ch, 3);
                    }
                }
                if (!BrRead(&ch, 1) || !ch.ok || primary != (0 == set)) /* hierarchy */
                {
                    valid = FALSE;
                    break;
                }
            }
            total += channels;
            sub_offset += header_size;
        }
        if (valid && total >= 1 && total <= 8)
        {
            return total;
        }
    }
    return 0;
}

/* DTS-HD HRA: the channels of the EXSS audio asset descriptor (FFmpeg dca_exss) */
static guint DtsExssChannels(const guint8 *data, gsize size)
{
    gsize n;
    if (!data || size < 16)
    {
        return 0;
    }
    for (n = 0; n + 7 < size; ++n)
    {
        BitReader_t br;
        guint exss_index, wide, header_size, exss_size_nbits, exss_size, nassets = 1, asset_size, descriptor_size,
              channels;
        gboolean static_fields;
        gsize descriptor_pos;
        if (0x64582025 != Be32(data + n))
        {
            continue;
        }
        br = BrInit(data + n, size - n, FALSE);
        BrSkip(&br, 32 + 8);
        exss_index = BrRead(&br, 2);
        wide = BrRead(&br, 1);
        header_size = BrRead(&br, 8 + 4 * wide) + 1;
        exss_size_nbits = 16 + 4 * wide;
        exss_size = BrRead(&br, exss_size_nbits) + 1;
        if (!br.ok || exss_index > 3 || header_size > size - n || exss_size > size - n || exss_size < header_size)
        {
            continue;
        }
        static_fields = 0 != BrRead(&br, 1);
        if (!br.ok || !static_fields)
        {
            continue;
        }
        BrSkip(&br, 2 + 3);
        if (BrRead(&br, 1))
        {
            BrSkip(&br, 36);
        }
        if (1 != BrRead(&br, 3) + 1)
        {
            continue;
        }
        nassets = BrRead(&br, 3) + 1;
        if (!br.ok || 1 != nassets)
        {
            continue;
        }
        BrSkip(&br, (guint)__builtin_popcount(BrRead(&br, exss_index + 1)) * 8);
        if (BrRead(&br, 1))
        {
            guint spkr_mask_nbits, nmixout;
            BrSkip(&br, 2);
            spkr_mask_nbits = (BrRead(&br, 2) + 1) << 2;
            nmixout = BrRead(&br, 2) + 1;
            BrSkip(&br, nmixout * spkr_mask_nbits);
        }
        if (!br.ok)
        {
            continue;
        }
        asset_size = BrRead(&br, exss_size_nbits) + 1;
        if (!br.ok || header_size + asset_size > exss_size)
        {
            continue;
        }
        descriptor_pos = br.bitpos;
        descriptor_size = BrRead(&br, 9) + 1;
        BrSkip(&br, 3);
        if (!br.ok || descriptor_size * 8 > exss_size * 8 - descriptor_pos)
        {
            continue;
        }
        if (BrRead(&br, 1))
        {
            BrSkip(&br, 4);
        }
        if (BrRead(&br, 1))
        {
            BrSkip(&br, 24);
        }
        if (BrRead(&br, 1))
        {
            BrSkip(&br, (BrRead(&br, 10) + 1) * 8);
        }
        BrSkip(&br, 5 + 4);
        channels = BrRead(&br, 8) + 1;
        if (br.ok && channels <= 16)
        {
            return channels;
        }
    }
    return 0;
}

/* the DTS profile by the extension sync words (FFmpeg's profile rules) */
static const char *DtsProfile(const guint8 *data, gsize size)
{
    gboolean exss = FALSE, xll = FALSE, xbr = FALSE, xch = FALSE, xxch = FALSE, x96 = FALSE, lbr = FALSE, dtsx = FALSE,
             imax = FALSE;
    gsize n;
    for (n = 0; n + 3 < size; ++n)
    {
        guint32 w = Be32(data + n);
        switch (w)
        {
        case 0x64582025: exss = TRUE; break;
        case 0x41a29547: xll = TRUE; break;
        case 0x655e315e: xbr = TRUE; break;
        case 0x5a5a5a5a: xch = TRUE; break;
        case 0x47004a03: xxch = TRUE; break;
        case 0x1d95f262: x96 = TRUE; break;
        case 0x0a801921: lbr = TRUE; break;
        case 0x02000850: dtsx = TRUE; break;
        default:
            if ((w >> 1) == (0xf14000d0U >> 1))
            {
                imax = TRUE;
            }
            break;
        }
    }
    if (xll && imax) return "DTS-HD MA + DTS:X IMAX";
    if (xll && dtsx) return "DTS-HD MA + DTS:X";
    if (xll) return "DTS-HD MA";
    if (exss && (xbr || xxch || x96)) return "DTS-HD HRA";
    if (exss && lbr) return "DTS Express";
    if (!exss && (xch || xxch)) return "DTS-ES";
    if (!exss && x96) return "DTS 96/24";
    return NULL;
}

/* ---- the probes ---- */

typedef struct
{
    int kind;                 /* 1 E-AC-3, 2 DTS, 3 DVD LPCM */
    guint frames;
    const char *desc;         /* a better description, NULL none */
    guint channels;           /* the real channels, 0 unknown */
    guint rate;               /* LPCM: from its header, 0 unknown */
    guint bits;
    gboolean done;            /* nothing more to learn */
    gboolean dependent;       /* E-AC-3: a dependent frame's channels added */
    guint core;               /* E-AC-3: the channels of an AC-3 core, 0 none */
    gint64 since;             /* ms, when the probe was set */
} AudioInfo_t;

/* a track list waits this long for the probes (the first one is the one a
 * front end shows): DTS-HD needs a few frames */
#define AI_WAIT_MS 2000

static GMutex g_ai_lock;
static AudioInfo_t g_ai[AI_MAX];
static GQuark g_ai_quark;

void AudioInfoReset(void)
{
    g_mutex_lock(&g_ai_lock);
    memset(g_ai, 0, sizeof(g_ai));
    g_mutex_unlock(&g_ai_lock);
}

static GstPadProbeReturn AudioInfoProbe(G_GNUC_UNUSED GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
    int idx = GPOINTER_TO_INT(data);
    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
    AudioInfo_t *ai = &g_ai[idx];
    GstMapInfo map;
    gboolean changed = FALSE, done = FALSE;
    if (!buf || !gst_buffer_map(buf, &map, GST_MAP_READ))
    {
        return GST_PAD_PROBE_OK;
    }
    g_mutex_lock(&g_ai_lock);
    ++ai->frames;
    if (1 == ai->kind)
    {
        guint dep = ai->dependent ? 0 : Eac3DependentChannels(map.data, map.size);
        guint ch = ai->channels;
        if (!ch && !dep)
        {
            ch = Eac3Channels(map.data, map.size);
            if (!ch && !ai->core)
            {
                /* an AC-3 core in front of the E-AC-3 frames */
                ai->core = Ac3CoreChannels(map.data, map.size);
            }
        }
        if (dep)
        {
            /* 7.1: the 5.1 in front plus the dependent frame's (exteplayer3 8) */
            guint base = ch ? ch : ai->core;
            if (base)
            {
                /* the probe may start at a dependent frame: only once the
                 * frame in front of it is known */
                ai->dependent = TRUE;
                ch = (base <= 6) ? base + dep : base;
            }
        }
        if (ch && ch != ai->channels)
        {
            ai->channels = ch;
            changed = TRUE;
        }
        if (Eac3HasAtmos(map.data, map.size))
        {
            if (!ai->desc)
            {
                ai->desc = "Dolby Digital + Atmos";
                changed = TRUE;
            }
            /* Atmos rides on a dependent frame: its channels counted first
             * (a few frames more when the frame in front is not known yet) */
            done = ai->dependent || ai->frames >= 8;
        }
        done = done || ai->frames >= AI_EAC3_FRAMES;
    }
    else if (2 == ai->kind)
    {
        const char *p = DtsProfile(map.data, map.size);
        guint ch = 0;
        gboolean hd;
        if (p && (!ai->desc || strcmp(p, ai->desc)))
        {
            ai->desc = p;
            changed = TRUE;
        }
        hd = ai->desc && (!strncmp(ai->desc, "DTS-HD MA", 9) || !strcmp(ai->desc, "DTS-HD HRA"));
        if (hd)
        {
            ch = !strncmp(ai->desc, "DTS-HD MA", 9) ? DtsXllChannels(map.data, map.size)
                                                   : DtsExssChannels(map.data, map.size);
            if (ch && ch != ai->channels)
            {
                ai->channels = ch;
                changed = TRUE;
            }
        }
        done = (ai->desc && (!hd || ai->channels)) || ai->frames >= AI_DTS_FRAMES;
    }
    else if (3 == ai->kind && map.size >= 5)
    {
        /* DVD LPCM: first_access (2 bytes), then the header; its second byte
         * holds bits (7-6), rate (5-4) and channels - 1 (2-0) - the caps
         * have none of it (layout of dvdlpcmdec's parse_header) */
        static const guint rates[4] = { 48000, 96000, 44100, 32000 };
        static const guint bits[4] = { 16, 20, 24, 0 };
        guint8 b = map.data[3];
        ai->channels = (b & 7) + 1;
        ai->rate = rates[(b >> 4) & 3];
        ai->bits = bits[(b >> 6) & 3];
        changed = done = TRUE;
    }
    else
    {
        done = TRUE;
    }
    if (done && !ai->done)
    {
        ai->done = TRUE;
        changed = TRUE; /* the held track list may go now */
    }
    g_mutex_unlock(&g_ai_lock);
    gst_buffer_unmap(buf, &map);
    if (changed)
    {
        TracksMarkDirty();
    }
    return done ? GST_PAD_PROBE_REMOVE : GST_PAD_PROBE_OK;
}

/* a playbin audio pad of stream idx with its caps: probe once */
void AudioInfoWatch(GstPad *pad, int idx, const GstCaps *caps)
{
    const gchar *name = (caps && gst_caps_get_size(caps) > 0) ? gst_structure_get_name(gst_caps_get_structure(caps, 0)) : NULL;
    int kind = 0;
    if (!pad || idx < 0 || idx >= AI_MAX || !name)
    {
        return;
    }
    if (!g_ai_quark)
    {
        g_ai_quark = g_quark_from_static_string("gstplayer2-audioinfo");
    }
    if (g_object_get_qdata(G_OBJECT(pad), g_ai_quark))
    {
        return;
    }
    if (!strcmp(name, "audio/x-eac3"))
    {
        kind = 1;
    }
    else if (!strcmp(name, "audio/x-dts"))
    {
        kind = 2;
    }
    else if (!strcmp(name, "audio/x-private1-lpcm"))
    {
        kind = 3;
    }
    if (!kind)
    {
        return;
    }
    g_object_set_qdata(G_OBJECT(pad), g_ai_quark, GINT_TO_POINTER(1));
    g_mutex_lock(&g_ai_lock);
    g_ai[idx].kind = kind;
    g_ai[idx].done = FALSE;
    g_ai[idx].since = g_get_monotonic_time() / 1000;
    g_mutex_unlock(&g_ai_lock);
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, AudioInfoProbe, GINT_TO_POINTER(idx), NULL);
}

/* what the frames said about stream idx: *desc (NULL keep), *channels,
 * *rate, *bits (0 keep) */
void AudioInfoGet(int idx, const char **desc, guint *channels, guint *rate, guint *bits)
{
    *desc = NULL;
    *channels = *rate = *bits = 0;
    if (idx < 0 || idx >= AI_MAX)
    {
        return;
    }
    g_mutex_lock(&g_ai_lock);
    *desc = g_ai[idx].desc;
    *channels = g_ai[idx].channels;
    *rate = g_ai[idx].rate;
    *bits = g_ai[idx].bits;
    g_mutex_unlock(&g_ai_lock);
}

/* a probe has not finished yet (and waits less than AI_WAIT_MS): the track
 * list is held, so the first one has the real values */
gboolean AudioInfoPending(void)
{
    gint64 now = g_get_monotonic_time() / 1000;
    gboolean pending = FALSE;
    int i;
    g_mutex_lock(&g_ai_lock);
    for (i = 0; i < AI_MAX; ++i)
    {
        if (g_ai[i].kind && !g_ai[i].done && now - g_ai[i].since < AI_WAIT_MS)
        {
            pending = TRUE;
        }
    }
    g_mutex_unlock(&g_ai_lock);
    return pending;
}

/* AAC AudioSpecificConfig channelConfiguration from the codec_data (MP4 /
 * DASH caps without "channels"); 0 = a program config element, unknown */
guint AudioInfoAacChannels(const GstStructure *s)
{
    GstBuffer *buf = NULL;
    GstMapInfo map;
    guint channels = 0;
    if (!s || !gst_structure_get(s, "codec_data", GST_TYPE_BUFFER, &buf, NULL) || !buf)
    {
        return 0;
    }
    if (gst_buffer_map(buf, &map, GST_MAP_READ))
    {
        if (map.size >= 2)
        {
            guint config = (map.data[1] >> 3) & 0x0f;
            channels = (config >= 1 && config <= 6) ? config : (7 == config) ? 8 : 0;
        }
        gst_buffer_unmap(buf, &map);
    }
    gst_buffer_unref(buf);
    return channels;
}
