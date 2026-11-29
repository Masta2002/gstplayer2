/*
 * Minimal CEA-608 closed caption decoder (CC1), C port of openATV enigma2
 * lib/service/cea608.cpp (commit c6a3017f3). See cea608.h.
 */
#include <string.h>

#include "cea608.h"

/* basic character set (0x20 - 0x7f) with the CEA-608 substitutions */
static const char *const basic_chars[0x60] = {
    " ", "!", "\"", "#", "$", "%", "&", "'", "(", ")", "\xc3\xa1", "+", ",", "-", ".", "/",
    "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", ":", ";", "<", "=", ">", "?",
    "@", "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O",
    "P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y", "Z", "[", "\xc3\xa9", "]", "\xc3\xad", "\xc3\xb3",
    "\xc3\xba", "a", "b", "c", "d", "e", "f", "g", "h", "i", "j", "k", "l", "m", "n", "o",
    "p", "q", "r", "s", "t", "u", "v", "w", "x", "y", "z", "\xc3\xa7", "\xc3\xb7", "\xc3\x91", "\xc3\xb1", "\xe2\x96\xa0",
};

/* special characters, 0x11 0x30 - 0x11 0x3f */
static const char *const special_chars[16] = {
    "\xc2\xae", "\xc2\xb0", "\xc2\xbd", "\xc2\xbf", "\xe2\x84\xa2", "\xc2\xa2", "\xc2\xa3", "\xe2\x99\xaa",
    "\xc3\xa0", " ", "\xc3\xa8", "\xc3\xa2", "\xc3\xaa", "\xc3\xae", "\xc3\xb4", "\xc3\xbb",
};

/* extended characters, 0x12 0x20 - 0x12 0x3f (Spanish / misc) */
static const char *const extended_chars_12[32] = {
    "\xc3\x81", "\xc3\x89", "\xc3\x93", "\xc3\x9a", "\xc3\x9c", "\xc3\xbc", "\xe2\x80\x98", "\xc2\xa1",
    "*", "'", "\xe2\x80\x94", "\xc2\xa9", "\xe2\x84\xa0", "\xe2\x80\xa2", "\xe2\x80\x9c", "\xe2\x80\x9d",
    "\xc3\x80", "\xc3\x82", "\xc3\x87", "\xc3\x88", "\xc3\x8a", "\xc3\x8b", "\xc3\xab", "\xc3\x8e",
    "\xc3\x8f", "\xc3\xaf", "\xc3\x94", "\xc3\x99", "\xc3\xb9", "\xc3\x9b", "\xc2\xab", "\xc2\xbb",
};

/* extended characters, 0x13 0x20 - 0x13 0x3f (French / Portuguese / German) */
static const char *const extended_chars_13[32] = {
    "\xc3\x83", "\xc3\xa3", "\xc3\x8d", "\xc3\x8c", "\xc3\xac", "\xc3\x92", "\xc3\xb2", "\xc3\x95",
    "\xc3\xb5", "{", "}", "\\", "^", "_", "\xc2\xa6", "~",
    "\xc3\x84", "\xc3\xa4", "\xc3\x96", "\xc3\xb6", "\xc3\x9f", "\xc2\xa5", "\xc2\xa4", "|",
    "\xc3\x85", "\xc3\xa5", "\xc3\x98", "\xc3\xb8", "\xe2\x94\x8c", "\xe2\x94\x90", "\xe2\x94\x94", "\xe2\x94\x98",
};

/* preamble address code row table, index = ((b1 & 7) << 1) | ((b2 >> 5) & 1) */
static const int pac_rows[16] = { 10, 10, 0, 1, 2, 3, 11, 12, 13, 14, 4, 5, 6, 7, 8, 9 };

typedef char Cea608Buf[CEA608_ROWS][CEA608_COLS][CEA608_CELL];

static void clearBuf(Cea608Buf buf)
{
    memset(buf, 0, sizeof(Cea608Buf));
}

static char (*captionBuf(Cea608Decoder *d))[CEA608_COLS][CEA608_CELL]
{
    return (CEA608_POP_ON == d->mode) ? d->back : d->disp;
}

static void setCell(char *cell, const char *utf8)
{
    size_t n = strlen(utf8);
    if (n >= CEA608_CELL)
    {
        n = CEA608_CELL - 1;
    }
    memcpy(cell, utf8, n);
    cell[n] = '\0';
}

void cea608_reset(Cea608Decoder *d)
{
    clearBuf(d->disp);
    clearBuf(d->back);
    d->mode = CEA608_POP_ON;
    d->rollupRows = 2;
    d->row = CEA608_ROWS - 1;
    d->col = 0;
    d->channel = 1;
    d->textMode = 0;
    d->lastControl = 0;
    /* a caption left on screen gets hidden after a flush */
    d->changed = 1;
}

static void putChar(Cea608Decoder *d, const char *utf8)
{
    if (d->col >= CEA608_COLS)
    {
        d->col = CEA608_COLS - 1; /* overwrite the last cell instead of wrapping */
    }
    setCell(captionBuf(d)[d->row][d->col], utf8);
    d->col++;
    if (CEA608_POP_ON != d->mode)
    {
        d->changed = 1;
    }
}

static void backspace(Cea608Decoder *d)
{
    if (d->col > 0)
    {
        d->col--;
    }
    captionBuf(d)[d->row][d->col][0] = '\0';
    if (CEA608_POP_ON != d->mode)
    {
        d->changed = 1;
    }
}

static void carriageReturn(Cea608Decoder *d)
{
    int top;
    if (CEA608_ROLL_UP != d->mode)
    {
        return;
    }
    top = d->row - (d->rollupRows - 1);
    if (top < 0)
    {
        top = 0;
    }
    if (d->row > top)
    {
        memmove(d->disp[top], d->disp[top + 1], (size_t)(d->row - top) * sizeof(d->disp[0]));
    }
    memset(d->disp[d->row], 0, sizeof(d->disp[0]));
    d->col = 0;
    d->changed = 1;
}

static void pac(Cea608Decoder *d, uint8_t b1, uint8_t b2)
{
    int row = pac_rows[((b1 & 0x07) << 1) | ((b2 >> 5) & 0x01)];
    if (CEA608_ROLL_UP == d->mode && row != d->row)
    {
        /* the PAC moves the base row of the roll-up window with its content */
        Cea608Buf tmp;
        int delta = row - d->row;
        int r;
        clearBuf(tmp);
        for (r = 0; r < CEA608_ROWS; r++)
        {
            int nr = r + delta;
            if (nr >= 0 && nr < CEA608_ROWS)
            {
                memcpy(tmp[nr], d->disp[r], sizeof(d->disp[0]));
            }
        }
        memcpy(d->disp, tmp, sizeof(tmp));
        d->changed = 1;
    }
    d->row = row;
    d->col = 0;
    if (b2 & 0x10)
    {
        d->col = ((b2 >> 1) & 0x07) * 4; /* indent PAC */
    }
}

static void control(Cea608Decoder *d, uint8_t b2)
{
    int c;
    switch (b2)
    {
    case 0x20: /* RCL - resume caption loading (pop-on) */
        d->mode = CEA608_POP_ON;
        d->textMode = 0;
        break;
    case 0x21: /* BS */
        backspace(d);
        break;
    case 0x24: /* DER - delete to end of row */
        for (c = d->col; c < CEA608_COLS; c++)
        {
            captionBuf(d)[d->row][c][0] = '\0';
        }
        if (CEA608_POP_ON != d->mode)
        {
            d->changed = 1;
        }
        break;
    case 0x25: /* RU2 */
    case 0x26: /* RU3 */
    case 0x27: /* RU4 */
        if (CEA608_ROLL_UP != d->mode)
        {
            clearBuf(d->disp);
            d->row = CEA608_ROWS - 1;
            d->col = 0;
            d->changed = 1;
        }
        d->mode = CEA608_ROLL_UP;
        d->rollupRows = b2 - 0x23;
        d->textMode = 0;
        break;
    case 0x29: /* RDC - resume direct captioning (paint-on) */
        d->mode = CEA608_PAINT_ON;
        d->textMode = 0;
        break;
    case 0x2A: /* TR - text restart */
    case 0x2B: /* RTD - resume text display */
        d->textMode = 1; /* text service, not captions - ignore its data */
        break;
    case 0x2C: /* EDM - erase displayed memory */
        clearBuf(d->disp);
        d->changed = 1;
        break;
    case 0x2D: /* CR */
        carriageReturn(d);
        break;
    case 0x2E: /* ENM - erase non-displayed memory */
        clearBuf(d->back);
        break;
    case 0x2F: /* EOC - end of caption: swap memories */
    {
        Cea608Buf tmp;
        memcpy(tmp, d->disp, sizeof(tmp));
        memcpy(d->disp, d->back, sizeof(tmp));
        memcpy(d->back, tmp, sizeof(tmp));
        d->mode = CEA608_POP_ON;
        d->textMode = 0;
        d->changed = 1;
        break;
    }
    default: /* AOF/AON/FON - nothing to do */
        break;
    }
}

void cea608_process_pair(Cea608Decoder *d, uint8_t b1, uint8_t b2)
{
    uint16_t code;
    uint8_t b1nc;

    b1 &= 0x7F; /* strip odd parity */
    b2 &= 0x7F;

    if (0 == b1 && 0 == b2)
    {
        return; /* padding */
    }

    if (b1 >= 0x20)
    {
        /* printable characters */
        d->lastControl = 0;
        if (1 != d->channel || d->textMode)
        {
            return;
        }
        putChar(d, basic_chars[b1 - 0x20]);
        if (b2 >= 0x20)
        {
            putChar(d, basic_chars[b2 - 0x20]);
        }
        return;
    }

    if (b1 < 0x10)
    {
        return; /* XDS - field 2 only, not ours */
    }

    /* control codes are transmitted twice, execute once */
    code = (uint16_t)((b1 << 8) | b2);
    if (code == d->lastControl)
    {
        d->lastControl = 0;
        return;
    }
    d->lastControl = code;

    d->channel = (b1 & 0x08) ? 2 : 1;
    b1nc = b1 & 0xF7; /* strip the channel bit */
    if (1 != d->channel)
    {
        return;
    }

    if (d->textMode && !(0x14 == b1nc && b2 >= 0x20 && b2 <= 0x2F))
    {
        return; /* while in text mode only the misc control set matters */
    }

    if (b2 >= 0x40)
    {
        pac(d, b1nc, b2);
        return;
    }

    switch (b1nc)
    {
    case 0x11:
        if (b2 >= 0x30)
        {
            putChar(d, special_chars[b2 - 0x30]);
        }
        else if (b2 >= 0x20)
        {
            putChar(d, " "); /* mid-row style code occupies one cell */
        }
        break;
    case 0x12:
        if (b2 >= 0x20)
        {
            backspace(d); /* extended characters replace the preceding one */
            putChar(d, extended_chars_12[b2 - 0x20]);
        }
        break;
    case 0x13:
        if (b2 >= 0x20)
        {
            backspace(d);
            putChar(d, extended_chars_13[b2 - 0x20]);
        }
        break;
    case 0x14:
        if (b2 >= 0x20 && b2 <= 0x2F)
        {
            control(d, b2);
        }
        break;
    case 0x17:
        if (b2 >= 0x21 && b2 <= 0x23)
        {
            d->col += b2 - 0x20; /* tab offset */
            if (d->col >= CEA608_COLS)
            {
                d->col = CEA608_COLS - 1;
            }
        }
        break;
    default: /* 0x15/0x16 misc controls belong to field 2 - ignore */
        break;
    }
}

void cea608_build_text(const Cea608Decoder *d, char *out, size_t size)
{
    size_t len = 0;
    int r, c;

    if (!out || 0 == size)
    {
        return;
    }
    out[0] = '\0';
    for (r = 0; r < CEA608_ROWS; r++)
    {
        int pending = 0;
        int haveRow = 0;
        for (c = 0; c < CEA608_COLS; c++)
        {
            const char *cell = d->disp[r][c];
            size_t n;
            if ('\0' == cell[0] || !strcmp(cell, " "))
            {
                if (haveRow)
                {
                    pending++;
                }
                continue;
            }
            if (!haveRow && len > 0)
            {
                /* a row after an earlier one */
                if (len + 1 >= size)
                {
                    return;
                }
                out[len++] = '\n';
            }
            haveRow = 1;
            for (; pending > 0; pending--)
            {
                if (len + 1 >= size)
                {
                    out[len] = '\0';
                    return;
                }
                out[len++] = ' ';
            }
            n = strlen(cell);
            if (len + n >= size)
            {
                out[len] = '\0';
                return;
            }
            memcpy(out + len, cell, n);
            len += n;
        }
        out[len] = '\0';
    }
}

size_t cea608_extract_field1(int payloadType, const uint8_t *data, size_t size, uint16_t *pairs, size_t max)
{
    size_t n = 0;
    size_t i;

    if (!data || 0 == size || !pairs)
    {
        return 0;
    }
    switch (payloadType)
    {
    case CEA608_PAYLOAD_608_RAW:
        for (i = 0; i + 2 <= size && n < max; i += 2)
        {
            pairs[n++] = (uint16_t)((data[i] << 8) | data[i + 1]);
        }
        break;
    case CEA608_PAYLOAD_608_S334_1A:
        for (i = 0; i + 3 <= size && n < max; i += 3)
        {
            if (data[i] & 0x80) /* field 1 */
            {
                pairs[n++] = (uint16_t)((data[i + 1] << 8) | data[i + 2]);
            }
        }
        break;
    case CEA608_PAYLOAD_708_RAW:
        for (i = 0; i + 3 <= size && n < max; i += 3)
        {
            uint8_t hdr = data[i];
            if ((hdr & 0x04) && 0 == (hdr & 0x03)) /* cc_valid && cc_type == 608 field 1 */
            {
                pairs[n++] = (uint16_t)((data[i + 1] << 8) | data[i + 2]);
            }
        }
        break;
    case CEA608_PAYLOAD_708_CDP:
    {
        if (size < 8 || 0x96 != data[0] || 0x69 != data[1])
        {
            return 0;
        }
        i = 7; /* cdp_identifier(2) length(1) frame_rate(1) flags(1) sequence(2) */
        while (i < size)
        {
            uint8_t section = data[i];
            if (0x71 == section) /* time code section */
            {
                i += 5;
            }
            else if (0x72 == section) /* cc data section */
            {
                size_t count;
                size_t k;
                if (i + 2 > size)
                {
                    return n;
                }
                count = data[i + 1] & 0x1F;
                i += 2;
                for (k = 0; k < count && i + 3 <= size; k++, i += 3)
                {
                    uint8_t hdr = data[i];
                    if ((hdr & 0x04) && 0 == (hdr & 0x03) && n < max)
                    {
                        pairs[n++] = (uint16_t)((data[i + 1] << 8) | data[i + 2]);
                    }
                }
            }
            else if (0x73 == section) /* service info section */
            {
                if (i + 2 > size)
                {
                    return n;
                }
                i += 2 + (size_t)(data[i + 1] & 0x0F) * 7;
            }
            else /* footer (0x74) or unknown - stop */
            {
                break;
            }
        }
        break;
    }
    default:
        break;
    }
    return n;
}
