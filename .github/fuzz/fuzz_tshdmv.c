/*
 * libFuzzer harness: the Blu-ray (HDMV) PMT rewrite of gst-backend.c.
 *
 * TsHdmv_t, Crc32Mpeg, TsHdmvPmtFix and TsFirstPacket are static in
 * gst-backend.c: the workflow cuts them out of the source unchanged (from
 * "#define TS_HDMV_MAX_PMT" up to TsHdmvProbe) into ts_hdmv_extract.c.
 * TsHdmvRun below is a COPY of the body of TsHdmvProbe with the GstBuffer
 * map replaced by a plain writable buffer of the same size - keep it in
 * step with gst-backend.c.
 *
 * Input: [number of buffers - 1 (% 4)] then TS / M2TS data; it is cut into
 * that many buffers (the PMT PIDs of a PAT stay known for the next ones,
 * as the probe's state does).
 */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <glib.h>

#include "ts_hdmv_extract.c"

/* copy of TsHdmvProbe (gst-backend.c), data / size = the mapped buffer */
static void TsHdmvRun(TsHdmv_t *st, guint8 *data, gsize size)
{
    gboolean want = FALSE;
    guint ps = 188;
    gssize first;
    gsize pos;
    guint i;
    first = TsFirstPacket(data, size, &ps);
    for (pos = (gsize)first; first >= 0 && pos + 188 <= size; pos += ps)
    {
        const guint8 *p = data + pos;
        guint pid = ((p[1] & 0x1F) << 8) | p[2];
        if (0x47 != p[0] || !(p[1] & 0x40))
        {
            continue;
        }
        if (0 == pid)
        {
            want = TRUE;
        }
        for (i = 0; i < st->nPmt; i++)
        {
            if (st->pmtPid[i] == pid)
            {
                want = TRUE;
            }
        }
    }
    if (!want)
    {
        return;
    }
    for (pos = (gsize)first; pos + 188 <= size; pos += ps)
    {
        guint8 *p = data + pos;
        guint pid = ((p[1] & 0x1F) << 8) | p[2];
        guint afc = (p[3] >> 4) & 3;
        gsize off = 4;
        guint8 *s;
        if (0x47 != p[0] || !(p[1] & 0x40) || !(afc & 1))
        {
            continue;
        }
        if (afc & 2)
        {
            off += 1 + p[4];
        }
        if (off + 1 >= 188 || off + 1 + p[off] >= 188)
        {
            continue;
        }
        s = p + off + 1 + p[off];
        if (0 == pid && 0x00 == s[0])
        {
            /* PAT: the PMT PIDs */
            guint secLen = ((s[1] & 0x0F) << 8) | s[2];
            guint k;
            if ((gsize)(s - p) + 3 + secLen > 188 || secLen < 9)
            {
                continue;
            }
            for (k = 8; k + 4 <= 3 + secLen - 4; k += 4)
            {
                guint prog = (s[k] << 8) | s[k + 1];
                guint pmt = ((s[k + 2] & 0x1F) << 8) | s[k + 3];
                gboolean known = FALSE;
                if (!prog)
                {
                    continue;
                }
                for (i = 0; i < st->nPmt; i++)
                {
                    known = known || st->pmtPid[i] == pmt;
                }
                if (!known && st->nPmt < TS_HDMV_MAX_PMT)
                {
                    st->pmtPid[st->nPmt++] = (guint16)pmt;
                }
            }
            continue;
        }
        for (i = 0; i < st->nPmt; i++)
        {
            if (st->pmtPid[i] == pid)
            {
                TsHdmvPmtFix(s, 188 - (gsize)(s - p));
                break;
            }
        }
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    TsHdmv_t st;
    size_t parts, k, pos = 0;
    if (size < 1)
    {
        return 0;
    }
    memset(&st, 0, sizeof(st));
    parts = (size_t)(data[0] % 4) + 1;
    ++data;
    --size;
    for (k = 0; k < parts; ++k)
    {
        size_t n = (k + 1 == parts) ? size - pos : size / parts;
        guint8 *buf = malloc(n ? n : 1);
        memcpy(buf, data + pos, n);
        TsHdmvRun(&st, buf, n);
        free(buf);
        pos += n;
    }
    if (st.nPmt > TS_HDMV_MAX_PMT)
    {
        __builtin_trap();
    }
    return 0;
}
