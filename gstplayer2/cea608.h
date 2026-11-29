/*
 * Minimal CEA-608 closed caption decoder (data channel 1 / CC1), C port of
 * the decoder in openATV enigma2 (lib/service/cea608.cpp, commit c6a3017f3,
 * GPLv2 like this player).
 *
 * Input are the byte pairs carried in CEA-708 cc_data / A53 user data /
 * SMPTE S334-1A payloads (parity bits still set); output is the caption
 * display as UTF-8 text, rows joined with newlines. CEA-708 DTVCC service
 * data is not decoded: only streams with a CEA-608 compatibility feed.
 */
#ifndef GSTPLAYER2_CEA608_H
#define GSTPLAYER2_CEA608_H

#include <stddef.h>
#include <stdint.h>

#define CEA608_ROWS 15
#define CEA608_COLS 32
/* one cell: a UTF-8 character (up to 3 bytes here) and its end */
#define CEA608_CELL 5

enum
{
    CEA608_PAYLOAD_608_RAW = 0,     /* plain byte pairs */
    CEA608_PAYLOAD_608_S334_1A = 1, /* SMPTE S334-1A triplets */
    CEA608_PAYLOAD_708_RAW = 2,     /* CEA-708 cc_data triplets */
    CEA608_PAYLOAD_708_CDP = 3,     /* SMPTE 334-2 CDP packets */
};

typedef enum
{
    CEA608_POP_ON,
    CEA608_ROLL_UP,
    CEA608_PAINT_ON
} Cea608Mode;

/* plain data: a copy (struct assignment) is a complete decoder state */
typedef struct
{
    char disp[CEA608_ROWS][CEA608_COLS][CEA608_CELL]; /* displayed memory */
    char back[CEA608_ROWS][CEA608_COLS][CEA608_CELL]; /* non-displayed (pop-on) memory */
    Cea608Mode mode;
    int rollupRows;
    int row;
    int col;
    int channel;
    int textMode;
    int changed;
    uint16_t lastControl;
} Cea608Decoder;

void cea608_reset(Cea608Decoder *d);
/* one pair as broadcast (parity bits included) */
void cea608_process_pair(Cea608Decoder *d, uint8_t b1, uint8_t b2);
/* the display as text into out (rows joined with '\n', "" = nothing shown) */
void cea608_build_text(const Cea608Decoder *d, char *out, size_t size);
/* the field 1 pairs of a caption payload: up to max pairs into pairs,
 * returns their number */
size_t cea608_extract_field1(int payloadType, const uint8_t *data, size_t size, uint16_t *pairs, size_t max);

/* enough for 15 rows of 32 cells of 3 bytes and the newlines */
#define CEA608_TEXT_MAX (CEA608_ROWS * (CEA608_COLS * 3 + 1) + 1)

#endif
