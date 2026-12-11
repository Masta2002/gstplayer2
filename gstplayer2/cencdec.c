/*
 * CENC decryptor with the keys of --key kid:key (ClearKey: the host knows
 * the content keys), as exteplayer3's --key: an element of this process
 * ("gst2cencdec", registered only when keys are given) that decodebin /
 * parsebin plug behind qtdemux for application/x-cenc / x-cbcs streams.
 *
 * Common Encryption (ISO/IEC 23001-7): 'cenc' AES-128-CTR, the keystream
 * runs on over the encrypted parts of a sample; 'cbcs' AES-128-CBC with a
 * crypt / skip block pattern, the IV starts again in every subsample, a
 * partial block at the end stays clear. The sample's IV, KID and subsample
 * map come with the buffer as GstProtectionMeta (qtdemux); for an MP4
 * without fragments from its moov (cencmoov.c).
 */
#include <stdio.h>
#include <string.h>
#include <gst/base/gstbasetransform.h>

#include "backend-internal.h"
#include "aes128.h"

#define CENC_MAX_KEYS 16

typedef struct
{
    guint8 kid[16];
    gboolean anyKid;          /* "key" without a KID: for every KID */
    Aes128_t aes;
} CencKey_t;

static CencKey_t g_keys[CENC_MAX_KEYS];
static gint g_nkeys = 0;          /* atomic: a slot is filled before it counts */
static gboolean g_keys_full_said;

/* the systems whose PSSH a ClearKey stream may carry (ClearKey, W3C common,
 * Widevine, PlayReady): the keys come from --key, whatever system the
 * stream names. One structure each: gst_protection_select_system reads the
 * field as one string, a list is not looked into */
#define CENC_ONE(name, id) name ", protection-system = (string) " id "; "
#define CENC_ALL(name) CENC_ONE(name, "e2719d58-a985-b3c9-781a-b030af78d30e") \
                       CENC_ONE(name, "1077efec-c0b2-4d02-ace3-3c1e52e2fb4b") \
                       CENC_ONE(name, "edef8ba9-79d6-4ace-a3c8-27dcd51d21ed") \
                       CENC_ONE(name, "9a04f079-9840-4286-ab92-e65be0885f95")

/* with the system field for streams with a pssh; without it for streams
 * that have none (qtdemux then sets no protection-system) */
static GstStaticPadTemplate sink_template = GST_STATIC_PAD_TEMPLATE("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
    GST_STATIC_CAPS(CENC_ALL("application/x-cenc") CENC_ALL("application/x-cbcs") "application/x-cenc; application/x-cbcs"));
static GstStaticPadTemplate src_template = GST_STATIC_PAD_TEMPLATE("src", GST_PAD_SRC, GST_PAD_ALWAYS, GST_STATIC_CAPS_ANY);

typedef struct
{
    GstBaseTransform parent;
    gboolean noKeyReported;
    gboolean noInfoReported;
    int debugLeft;            /* GSTPLAYER2_CENC_DEBUG: samples still to show */
    guint trackId;            /* MP4 track (the stream-id ends in it), 0 none */
    gchar *upstream;          /* the stream-id before "/<track>", NULL none */
    guint moovHint;           /* cencmoov.c: index after the last sample */
} Gst2CencDec;

typedef struct
{
    GstBaseTransformClass parent_class;
} Gst2CencDecClass;

GType gst2_cenc_dec_get_type(void);
G_DEFINE_TYPE(Gst2CencDec, gst2_cenc_dec, GST_TYPE_BASE_TRANSFORM)

static int HexNibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* 32 hex digits (dashes allowed, as in a KID written as UUID) */
static gboolean Hex16(const char *s, size_t len, guint8 out[16])
{
    int n = 0;
    size_t i;
    for (i = 0; i < len; ++i)
    {
        int hi, lo;
        if ('-' == s[i])
        {
            continue;
        }
        if (n >= 16 || i + 1 >= len || (hi = HexNibble(s[i])) < 0 || (lo = HexNibble(s[i + 1])) < 0)
        {
            return FALSE;
        }
        out[n++] = (guint8)((hi << 4) | lo);
        ++i;
    }
    return 16 == n;
}

/*
 * A KID or key as exteplayer3 takes it: 32 hex digits (a "0x" in front and
 * UUID dashes allowed) or 16 bytes in base64 / base64url, with or without
 * the "=" padding
 */
static gboolean Key16(const char *s, size_t len, guint8 out[16])
{
    char b64[25];
    size_t i, n = 0;
    gsize outLen = 0;
    g_autofree guchar *dec = NULL;
    if (len > 2 && '0' == s[0] && ('x' == s[1] || 'X' == s[1]))
    {
        return Hex16(s + 2, len - 2, out);
    }
    if (Hex16(s, len, out))
    {
        return TRUE;
    }
    /* base64: 22 characters of data, "==" at most */
    while (len > 0 && '=' == s[len - 1])
    {
        --len;
    }
    if (22 != len)
    {
        return FALSE;
    }
    for (i = 0; i < len; ++i)
    {
        char c = s[i];
        if ('-' == c) c = '+';
        else if ('_' == c) c = '/';
        else if (!g_ascii_isalnum(c) && '+' != c && '/' != c) return FALSE;
        b64[n++] = c;
    }
    b64[n++] = '=';
    b64[n++] = '=';
    b64[n] = '\0';
    dec = g_base64_decode(b64, &outLen);
    if (!dec || 16 != outLen)
    {
        return FALSE;
    }
    memcpy(out, dec, 16);
    return TRUE;
}

/* --key "kid:key" (or only "key"): FALSE when it is none */
gboolean CencAddKey(const char *arg)
{
    const char *colon = arg ? strchr(arg, ':') : NULL;
    guint8 key[16];
    CencKey_t *k;
    gint n = g_atomic_int_get(&g_nkeys);
    if (!arg)
    {
        return FALSE;
    }
    if (n >= CENC_MAX_KEYS)
    {
        if (!g_keys_full_said)
        {
            g_keys_full_said = TRUE;
            fprintf(stderr, "{\"GST_WARNING\":{\"msg\":\"CENC: %d keys already, more are not taken\"}}\n", CENC_MAX_KEYS);
        }
        return FALSE;
    }
    k = &g_keys[n];
    memset(k, 0, sizeof(*k));
    if (colon)
    {
        if (!Key16(arg, (size_t)(colon - arg), k->kid) || !Key16(colon + 1, strlen(colon + 1), key))
        {
            return FALSE;
        }
    }
    else
    {
        if (!Key16(arg, strlen(arg), key))
        {
            return FALSE;
        }
        k->anyKid = TRUE;
    }
    aes128_init(&k->aes, key);
    /* the streaming threads read the table without a lock */
    g_atomic_int_set(&g_nkeys, n + 1);
    return TRUE;
}

static const Aes128_t *FindKey(const guint8 *kid)
{
    gint i, n = g_atomic_int_get(&g_nkeys);
    for (i = 0; i < n; ++i)
    {
        if ((kid && !memcmp(g_keys[i].kid, kid, 16)) || g_keys[i].anyKid)
        {
            return &g_keys[i].aes;
        }
    }
    /* one key and the stream names another KID (or none): try it */
    return (1 == n) ? &g_keys[0].aes : NULL;
}

static void CtrIncrement(guint8 ctr[16])
{
    int i;
    /* the block counter: the low 64 bits */
    for (i = 15; i >= 8; --i)
    {
        if (++ctr[i])
        {
            break;
        }
    }
}

/* cenc: XOR with the keystream; *pos is the offset in the current block */
static void CtrRun(const Aes128_t *aes, guint8 ctr[16], guint8 ks[16], guint *pos, guint8 *data, gsize len)
{
    gsize i;
    for (i = 0; i < len; ++i)
    {
        if (0 == *pos)
        {
            aes128_encrypt(aes, ctr, ks);
            CtrIncrement(ctr);
        }
        data[i] ^= ks[*pos];
        *pos = (*pos + 1) & 15;
    }
}

/* cbcs: CBC over the crypt blocks of the pattern, the IV from the start */
static void CbcsRun(const Aes128_t *aes, const guint8 iv[16], guint crypt, guint skip, guint8 *data, gsize len)
{
    guint8 chain[16], prev[16];
    gsize off = 0;
    guint b;
    memcpy(chain, iv, 16);
    if (0 == crypt && 0 == skip)
    {
        crypt = 1; /* no pattern: every full block */
    }
    while (off + 16 <= len)
    {
        for (b = 0; b < crypt && off + 16 <= len; ++b, off += 16)
        {
            guint8 out[16];
            int i;
            memcpy(prev, data + off, 16);
            aes128_decrypt(aes, data + off, out);
            for (i = 0; i < 16; ++i)
            {
                data[off + i] = out[i] ^ chain[i];
            }
            memcpy(chain, prev, 16);
        }
        off += (gsize)skip * 16;
    }
}

/* one sample: SUBS (NSUB entries of 6 bytes: clear 16 bit, encrypted 32
 * bit) or, without them, the whole sample encrypted */
static void Decrypt(const Aes128_t *aes, gboolean cbcs, const guint8 iv[16], guint crypt, guint skip,
                    const guint8 *subs, gsize subsLen, guint nsub, guint8 *data, gsize size)
{
    guint8 ctr[16], ks[16];
    guint pos = 0;
    memcpy(ctr, iv, 16);
    if (subs && nsub)
    {
        guint n;
        gsize off = 0;
        for (n = 0; n < nsub && (gsize)(n + 1) * 6 <= subsLen; ++n)
        {
            const guint8 *e = subs + n * 6;
            gsize clear = ((gsize)e[0] << 8) | e[1];
            gsize enc = ((gsize)e[2] << 24) | ((gsize)e[3] << 16) | ((gsize)e[4] << 8) | e[5];
            off += clear;
            if (off > size || enc > size - off)
            {
                break;
            }
            if (cbcs)
            {
                CbcsRun(aes, iv, crypt, skip, data + off, enc);
            }
            else
            {
                CtrRun(aes, ctr, ks, &pos, data + off, enc);
            }
            off += enc;
        }
    }
    else if (cbcs)
    {
        CbcsRun(aes, iv, crypt, skip, data, size);
    }
    else
    {
        CtrRun(aes, ctr, ks, &pos, data, size);
    }
}

/*
 * A sample without protection meta: of an MP4 without fragments, the info
 * from its moov (cencmoov.c); else said once and played as it is (a clear
 * sample, or the demuxer gave none)
 */
static GstFlowReturn MoovDecrypt(Gst2CencDec *self, GstBuffer *buf)
{
    CencMoovSample_t s;
    const Aes128_t *aes;
    GstMapInfo map;
    if (!self->trackId || !CencMoovSample(self->upstream, self->trackId, GST_BUFFER_DTS_OR_PTS(buf), gst_buffer_get_size(buf),
                                          &self->moovHint, &s))
    {
        if (!self->noInfoReported)
        {
            self->noInfoReported = TRUE;
            fprintf(stderr, "{\"GST_WARNING\":{\"msg\":\"CENC: a sample without encryption info (%s), played as it is\"}}\n",
                    GST_OBJECT_NAME(self));
        }
        return GST_FLOW_OK;
    }
    aes = FindKey(s.kid);
    if (!aes)
    {
        g_free(s.subs);
        if (!self->noKeyReported)
        {
            self->noKeyReported = TRUE;
            GST_ELEMENT_ERROR(self, STREAM, DECRYPT_NOKEY, ("no key for the KID of the stream"), (NULL));
        }
        return GST_FLOW_ERROR;
    }
    if (gst_buffer_map(buf, &map, GST_MAP_READWRITE))
    {
        Decrypt(aes, s.cbcs, s.iv, s.crypt, s.skip, s.subs, (gsize)s.nsub * 6, s.nsub, map.data, map.size);
        gst_buffer_unmap(buf, &map);
    }
    g_free(s.subs);
    return GST_FLOW_OK;
}

/* a GstBuffer field of the protection info (no reference taken) */
static GstBuffer *InfoBuffer(const GstStructure *info, const char *field)
{
    return gst_structure_has_field_typed(info, field, GST_TYPE_BUFFER)
               ? (GstBuffer *)g_value_get_boxed(gst_structure_get_value(info, field))
               : NULL;
}

static GstFlowReturn gst2_cenc_dec_transform_ip(GstBaseTransform *base, GstBuffer *buf)
{
    Gst2CencDec *self = (Gst2CencDec *)base;
    GstProtectionMeta *meta = gst_buffer_get_protection_meta(buf);
    const GstStructure *info = meta ? meta->info : NULL;
    gboolean encrypted = TRUE;
    guint iv_size = 0, subsample_count = 0, crypt = 0, skip = 0;
    GstBuffer *kidBuf = NULL, *ivBuf = NULL, *subBuf = NULL;
    guint8 kid[16], iv[16];
    gboolean haveKid = FALSE;
    const gchar *mode = NULL;
    const Aes128_t *aes;
    GstMapInfo map, sub;
    gboolean cbcs;

    if (!info)
    {
        /* qtdemux has the CENC info only from moof / senc */
        return MoovDecrypt(self, buf);
    }
    gst_structure_get_boolean(info, "encrypted", &encrypted);
    if (!encrypted)
    {
        gst_buffer_remove_meta(buf, (GstMeta *)meta);
        return GST_FLOW_OK;
    }
    if ((kidBuf = InfoBuffer(info, "kid")) && 16 == gst_buffer_extract(kidBuf, 0, kid, 16))
    {
        haveKid = TRUE;
    }
    aes = FindKey(haveKid ? kid : NULL);
    if (!aes)
    {
        if (!self->noKeyReported)
        {
            self->noKeyReported = TRUE;
            GST_ELEMENT_ERROR(self, STREAM, DECRYPT_NOKEY, ("no key for the KID of the stream"), (NULL));
        }
        return GST_FLOW_ERROR;
    }
    if (self->debugLeft > 0)
    {
        /* GSTPLAYER2_CENC_DEBUG=1: what the demuxer gave for the first samples */
        gchar *s = gst_structure_to_string(info);
        --self->debugLeft;
        fprintf(stderr, "{\"GST_WARNING\":{\"msg\":\"CENC debug %s: size %u, info %.400s\"}}\n", GST_OBJECT_NAME(self),
                (unsigned)gst_buffer_get_size(buf), s);
        g_free(s);
    }
    mode = gst_structure_get_string(info, "cipher-mode");
    cbcs = mode && !strcmp(mode, "cbcs");
    gst_structure_get_uint(info, "iv_size", &iv_size);
    gst_structure_get_uint(info, "subsample_count", &subsample_count);
    gst_structure_get_uint(info, "crypt_byte_block", &crypt);
    gst_structure_get_uint(info, "skip_byte_block", &skip);
    memset(iv, 0, sizeof(iv));
    if (iv_size && (ivBuf = InfoBuffer(info, "iv")))
    {
        gst_buffer_extract(ivBuf, 0, iv, MIN(iv_size, 16U));
    }
    else if ((ivBuf = InfoBuffer(info, "constant_iv")))
    {
        guint civ = 16;
        gst_structure_get_uint(info, "constant_iv_size", &civ);
        gst_buffer_extract(ivBuf, 0, iv, MIN(civ, 16U));
    }
    if (!gst_buffer_map(buf, &map, GST_MAP_READWRITE))
    {
        return GST_FLOW_ERROR;
    }
    if (subsample_count && (subBuf = InfoBuffer(info, "subsamples")) && gst_buffer_map(subBuf, &sub, GST_MAP_READ))
    {
        Decrypt(aes, cbcs, iv, crypt, skip, sub.data, sub.size, subsample_count, map.data, map.size);
        gst_buffer_unmap(subBuf, &sub);
    }
    else
    {
        Decrypt(aes, cbcs, iv, crypt, skip, NULL, 0, 0, map.data, map.size);
    }
    gst_buffer_unmap(buf, &map);
    gst_buffer_remove_meta(buf, (GstMeta *)meta);
    return GST_FLOW_OK;
}

/* sink application/x-cenc ⇄ src the original media type */
static GstCaps *gst2_cenc_dec_transform_caps(G_GNUC_UNUSED GstBaseTransform *base, GstPadDirection direction,
                                             GstCaps *caps, GstCaps *filter)
{
    GstCaps *out = gst_caps_new_empty();
    guint i;
    for (i = 0; i < gst_caps_get_size(caps); ++i)
    {
        const GstStructure *in = gst_caps_get_structure(caps, i);
        if (GST_PAD_SINK == direction)
        {
            const gchar *orig = gst_structure_get_string(in, "original-media-type");
            GstStructure *s;
            if (!orig)
            {
                continue;
            }
            s = gst_structure_copy(in);
            gst_structure_set_name(s, orig);
            gst_structure_remove_fields(s, "protection-system", "original-media-type", "encryption-algorithm",
                                        "encoding-scope", "cipher-mode", NULL);
            gst_caps_append_structure(out, s);
        }
        else
        {
            const char *names[2] = { "application/x-cenc", "application/x-cbcs" };
            int k;
            for (k = 0; k < 2; ++k)
            {
                GstStructure *s = gst_structure_copy(in);
                gst_structure_set(s, "original-media-type", G_TYPE_STRING, gst_structure_get_name(in), NULL);
                gst_structure_set_name(s, names[k]);
                gst_caps_append_structure(out, s);
            }
        }
    }
    if (filter)
    {
        GstCaps *tmp = gst_caps_intersect_full(filter, out, GST_CAPS_INTERSECT_FIRST);
        gst_caps_unref(out);
        out = tmp;
    }
    return out;
}

/* the protection events of the demuxer are not for the sinks */
static gboolean gst2_cenc_dec_sink_event(GstBaseTransform *base, GstEvent *event)
{
    if (GST_EVENT_PROTECTION == GST_EVENT_TYPE(event))
    {
        gst_event_unref(event);
        return TRUE;
    }
    if (GST_EVENT_STREAM_START == GST_EVENT_TYPE(event))
    {
        /* qtdemux: "<upstream id>/<track id, 3 digits>" */
        Gst2CencDec *self = (Gst2CencDec *)base;
        const gchar *id = NULL, *slash;
        gst_event_parse_stream_start(event, &id);
        slash = id ? strrchr(id, '/') : NULL;
        self->trackId = 0;
        self->moovHint = 0;
        g_clear_pointer(&self->upstream, g_free);
        if (slash && g_ascii_isdigit(slash[1]))
        {
            guint64 v = g_ascii_strtoull(slash + 1, NULL, 10);
            self->trackId = v <= G_MAXUINT ? (guint)v : 0;
            self->upstream = g_strndup(id, (gsize)(slash - id));
        }
    }
    return GST_BASE_TRANSFORM_CLASS(gst2_cenc_dec_parent_class)->sink_event(base, event);
}

static void gst2_cenc_dec_finalize(GObject *object)
{
    g_free(((Gst2CencDec *)object)->upstream);
    G_OBJECT_CLASS(gst2_cenc_dec_parent_class)->finalize(object);
}

static void gst2_cenc_dec_class_init(Gst2CencDecClass *klass)
{
    GstElementClass *element_class = GST_ELEMENT_CLASS(klass);
    GstBaseTransformClass *bt = GST_BASE_TRANSFORM_CLASS(klass);
    G_OBJECT_CLASS(klass)->finalize = gst2_cenc_dec_finalize;
    gst_element_class_add_static_pad_template(element_class, &sink_template);
    gst_element_class_add_static_pad_template(element_class, &src_template);
    gst_element_class_set_static_metadata(element_class, "gstplayer2 CENC decryptor", GST_ELEMENT_FACTORY_KLASS_DECRYPTOR,
                                          "Common Encryption (cenc / cbcs) with the keys given to the player", "gstplayer2");
    bt->transform_ip = gst2_cenc_dec_transform_ip;
    bt->transform_caps = gst2_cenc_dec_transform_caps;
    bt->sink_event = gst2_cenc_dec_sink_event;
    bt->passthrough_on_same_caps = FALSE;
}

static void gst2_cenc_dec_init(Gst2CencDec *self)
{
    gst_base_transform_set_in_place(GST_BASE_TRANSFORM(self), TRUE);
    gst_base_transform_set_passthrough(GST_BASE_TRANSFORM(self), FALSE);
    self->noKeyReported = FALSE;
    self->noInfoReported = FALSE;
    self->debugLeft = (g_getenv("GSTPLAYER2_CENC_DEBUG") && *g_getenv("GSTPLAYER2_CENC_DEBUG")) ? 6 : 0;
}

gboolean CencHaveKeys(void)
{
    return g_atomic_int_get(&g_nkeys) > 0;
}

/* after gst_init, only with keys: decodebin then plugs it for CENC */
gboolean CencRegister(void)
{
    g_autoptr(GstElementFactory) known = NULL;
    if (0 == g_atomic_int_get(&g_nkeys))
    {
        return FALSE;
    }
    /* also later, for keys a playlist brings: once */
    known = gst_element_factory_find("gst2cencdec");
    if (known)
    {
        return TRUE;
    }
    return gst_element_register(NULL, "gst2cencdec", GST_RANK_PRIMARY + 100, gst2_cenc_dec_get_type());
}
