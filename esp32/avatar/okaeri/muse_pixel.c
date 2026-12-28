/*
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * OKAERI's house-sitting dog: an original character, drawn for this project.
 * A sitting, caramel-coloured dog with a white muzzle and chest, no nose, a
 * cat-like mouth, a curled tail and a teal collar with a gold house-shaped
 * tag. It waits at home and is happiest when you come back.
 */
#include "muse_pixel.h"
#include "muse_speaking.h"

#include <math.h>
#include <string.h>

#define W MUSE_PX_W
#define H MUSE_PX_H
#define CX 32               /* the face's centre column */

/* Palette: 0xRRGGBB, index 0 is transparent (black on the screen). */
enum {
    C_NONE,
    C_OUT,
    C_FD,
    C_FM,
    C_FL,
    C_FH,
    C_WD,
    C_WM,
    C_WHITE,
    C_TAILIN,
    C_EARD,
    C_EARL,
    C_BROW,
    C_BLUSH,
    C_EYE,
    C_GLINT,
    C_LIP,
    C_MOUTH,
    C_TONGUE,
    C_COLD,
    C_COLM,
    C_COLL,
    C_TAGD,
    C_TAGM,
    C_TAGL,
    C_DOOR,
    C_HEART,
    C_HEARTL,
    C_ZZZ,
    C_THINK,
    C_ALERT,
    C_KEYB,
    C_KEY,
    C_COUNT,
};

static const uint32_t PALETTE[C_COUNT] = {
    [C_NONE] = 0x000000,
    [C_OUT] = 0x2b1b3d,
    [C_FD] = 0xb8703a,
    [C_FM] = 0xd98f4c,
    [C_FL] = 0xf0ae63,
    [C_FH] = 0xffcb85,
    [C_WD] = 0xe3cdbb,
    [C_WM] = 0xf6e8da,
    [C_WHITE] = 0xfffaf2,
    [C_TAILIN] = 0x8a4f2b,
    [C_EARD] = 0xe58b86,
    [C_EARL] = 0xffb3a7,
    [C_BROW] = 0xfff3e0,
    [C_BLUSH] = 0xff8fa3,
    [C_EYE] = 0x2b1b3d,
    [C_GLINT] = 0x8d7bb5,
    [C_LIP] = 0x3a2338,
    [C_MOUTH] = 0x8f2f4a,
    [C_TONGUE] = 0xff8fa0,
    [C_COLD] = 0x1f7f8c,
    [C_COLM] = 0x35a9ad,
    [C_COLL] = 0x63d2c6,
    [C_TAGD] = 0xf0a92e,
    [C_TAGM] = 0xffd84f,
    [C_TAGL] = 0xfff2a0,
    [C_DOOR] = 0x9a5a20,
    [C_HEART] = 0xff6f91,
    [C_HEARTL] = 0xffd0dc,
    [C_ZZZ] = 0xa9b8ff,
    [C_THINK] = 0xc9a8ff,
    [C_ALERT] = 0xff5c5c,
    [C_KEYB] = 0x59648c,
    [C_KEY] = 0xc3cbe6,
};

/* The dog, in parts: palette indices, each at its place in the 64x64 frame. */
typedef struct { int8_t x, y, w, h; const uint8_t *px; } part_t;

static const uint8_t TAIL_PX[17 * 15] = {
    0,0,0,0,0,1,1,1,1,1,0,0,0,0,0,
    0,0,0,0,1,5,4,4,4,4,1,0,0,0,0,
    0,0,0,1,5,4,5,4,4,3,3,1,0,0,0,
    0,0,1,5,5,5,5,5,4,4,3,3,1,0,0,
    0,1,5,5,5,5,5,4,4,4,4,3,3,1,0,
    0,1,4,5,5,5,9,9,9,9,3,3,3,1,0,
    1,4,4,5,5,9,8,8,8,8,9,3,3,2,1,
    1,4,4,5,5,9,8,8,8,8,9,3,3,2,1,
    1,4,4,4,9,7,7,7,7,7,7,9,3,2,1,
    1,4,4,4,9,7,7,7,7,7,7,9,2,2,1,
    1,3,3,3,4,9,6,6,6,6,9,2,2,2,1,
    0,1,3,4,3,9,6,6,6,6,9,2,2,1,0,
    0,1,3,3,3,3,9,9,9,9,2,2,2,1,0,
    0,0,1,3,3,3,3,3,2,2,2,2,1,0,0,
    0,0,0,1,2,2,2,2,2,2,2,1,0,0,0,
    0,0,0,0,1,2,2,2,2,2,1,0,0,0,0,
    0,0,0,0,0,1,1,1,1,1,0,0,0,0,0,
};
static const part_t TAIL = { 43, 34, 15, 17, TAIL_PX };

static const uint8_t BODY_PX[25 * 31] = {
    0,0,0,0,0,0,0,0,0,0,0,1,1,1,1,1,1,1,1,1,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,1,1,1,5,5,4,5,4,4,4,4,4,1,1,1,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,1,1,5,5,5,5,5,5,5,5,4,4,4,4,4,4,3,1,1,0,0,0,0,0,0,
    0,0,0,0,0,1,5,5,5,5,5,5,5,5,5,4,4,4,4,4,4,3,3,3,3,1,0,0,0,0,0,
    0,0,0,0,1,5,5,5,5,5,5,5,5,5,5,8,4,5,4,4,4,4,3,3,3,3,1,0,0,0,0,
    0,0,0,1,5,4,5,5,5,5,5,5,8,8,8,8,8,8,8,4,4,3,3,3,3,3,3,1,0,0,0,
    0,0,1,4,4,5,5,5,5,5,5,8,8,8,8,8,8,8,8,8,4,4,3,3,3,3,3,3,1,0,0,
    0,1,4,4,4,4,5,5,5,5,8,8,8,8,8,8,8,8,8,8,8,3,3,3,3,3,3,2,2,1,0,
    0,1,4,4,4,5,4,5,5,8,8,8,8,8,8,8,8,8,8,8,8,8,3,3,3,3,3,3,2,1,0,
    0,1,4,4,4,4,4,4,5,8,8,8,8,8,8,8,8,8,8,8,8,8,3,3,3,2,3,2,2,1,0,
    1,4,4,4,4,4,4,5,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,3,3,3,2,3,2,2,1,
    1,3,4,3,4,4,4,4,8,7,8,7,8,7,8,7,8,7,8,7,8,7,8,3,3,2,2,2,2,2,1,
    1,3,3,4,4,4,4,4,7,8,7,7,7,8,7,7,7,8,7,7,7,8,7,3,2,3,2,2,2,2,1,
    1,3,3,3,4,3,4,4,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,2,3,2,2,2,2,2,1,
    1,3,3,3,3,4,3,4,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,3,2,2,2,2,2,2,1,
    0,1,3,3,3,3,3,3,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,2,2,2,2,2,2,1,0,
    0,1,3,3,3,3,3,3,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,2,2,2,2,2,2,1,0,
    0,1,3,2,3,3,3,3,3,6,7,6,7,6,7,6,7,6,7,6,7,6,2,2,2,2,2,2,2,1,0,
    0,0,1,3,2,3,3,3,3,7,6,7,6,7,6,7,6,7,6,7,6,7,2,2,2,2,2,2,1,0,0,
    0,0,0,1,2,2,2,2,2,2,6,6,6,6,6,6,6,6,6,6,6,2,2,2,2,2,2,1,0,0,0,
    0,0,0,0,1,2,2,2,2,2,2,6,6,6,6,6,6,6,6,6,2,2,2,2,2,2,1,0,0,0,0,
    0,0,0,0,0,1,2,2,2,2,2,2,6,6,6,6,6,6,6,2,2,2,2,2,2,1,0,0,0,0,0,
    0,0,0,0,0,0,1,1,2,2,2,2,2,2,2,6,2,2,2,2,2,2,2,1,1,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,1,1,1,2,2,2,2,2,2,2,2,2,1,1,1,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,1,1,1,1,1,1,1,1,1,0,0,0,0,0,0,0,0,0,0,0,
};
static const part_t BODY = { 17, 37, 31, 25, BODY_PX };

static const uint8_t PAW_PX[10 * 11] = {
    0,0,0,0,1,1,1,0,0,0,0,
    0,0,1,1,8,8,8,1,1,0,0,
    0,1,8,8,8,8,8,8,8,1,0,
    1,8,8,8,8,8,8,8,8,8,1,
    1,8,8,8,8,8,8,8,8,8,1,
    1,7,7,7,7,7,7,7,7,7,1,
    1,7,7,7,7,7,7,7,7,7,1,
    0,1,6,6,6,6,6,6,6,1,0,
    0,0,1,1,6,6,6,1,1,0,0,
    0,0,0,0,1,1,1,0,0,0,0,
};
static const part_t PAW = { 20, 53, 11, 10, PAW_PX };

static const uint8_t EAR_L_PX[22 * 18] = {
    0,0,0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,1,5,1,1,1,0,0,0,0,0,0,0,0,0,0,
    0,0,1,5,5,5,5,5,1,0,0,0,0,0,0,0,0,0,
    0,1,5,5,5,5,5,5,5,1,0,0,0,0,0,0,0,0,
    1,5,5,5,5,5,5,5,5,5,1,0,0,0,0,0,0,0,
    1,5,5,5,5,5,5,5,5,5,5,1,0,0,0,0,0,0,
    1,5,4,5,4,11,4,5,4,5,4,5,1,0,0,0,0,0,
    1,4,5,4,5,11,11,4,5,4,5,4,5,1,0,0,0,0,
    1,4,4,4,4,11,11,11,4,4,4,4,4,4,1,0,0,0,
    1,4,4,4,4,11,11,11,11,11,4,4,4,4,4,1,0,0,
    1,4,4,4,4,11,11,11,11,11,11,4,4,4,4,4,1,0,
    1,4,4,4,11,11,11,11,11,11,11,11,4,4,4,4,4,1,
    0,1,3,4,10,10,10,10,10,10,3,4,3,4,3,1,1,0,
    0,1,4,3,10,10,10,10,4,3,4,3,4,3,1,0,0,0,
    0,1,3,3,10,10,10,3,3,3,3,3,1,1,0,0,0,0,
    0,1,3,3,10,3,3,3,3,3,3,1,0,0,0,0,0,0,
    0,1,3,3,3,3,3,3,3,1,1,0,0,0,0,0,0,0,
    0,1,3,3,3,3,3,3,1,0,0,0,0,0,0,0,0,0,
    0,1,2,3,2,3,1,1,0,0,0,0,0,0,0,0,0,0,
    0,1,3,2,3,1,0,0,0,0,0,0,0,0,0,0,0,0,
    0,1,2,1,1,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const part_t EAR_L = { 10, 4, 18, 22, EAR_L_PX };

static const uint8_t EAR_R_PX[22 * 18] = {
    0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,1,1,1,5,1,0,0,0,
    0,0,0,0,0,0,0,0,0,1,5,5,5,5,5,1,0,0,
    0,0,0,0,0,0,0,0,1,5,5,5,5,5,5,5,1,0,
    0,0,0,0,0,0,0,1,5,5,5,5,5,5,5,5,5,1,
    0,0,0,0,0,0,1,5,5,5,5,5,5,5,5,5,5,1,
    0,0,0,0,0,1,5,4,5,4,5,4,11,4,5,4,5,1,
    0,0,0,0,1,5,4,5,4,5,4,11,11,5,4,5,4,1,
    0,0,0,1,4,4,4,4,4,4,11,11,11,4,4,4,4,1,
    0,0,1,4,4,4,4,4,11,11,11,11,11,4,4,4,4,1,
    0,1,4,4,4,4,4,11,11,11,11,11,11,4,4,4,4,1,
    1,4,4,4,4,4,11,11,11,11,11,11,11,11,4,4,4,1,
    0,1,1,3,4,3,4,3,10,10,10,10,10,10,4,3,1,0,
    0,0,0,1,3,4,3,4,3,4,10,10,10,10,3,4,1,0,
    0,0,0,0,1,1,3,3,3,3,3,10,10,10,3,3,1,0,
    0,0,0,0,0,0,1,3,3,3,3,3,3,10,3,3,1,0,
    0,0,0,0,0,0,0,1,1,3,3,3,3,3,3,3,1,0,
    0,0,0,0,0,0,0,0,0,1,3,3,3,3,3,3,1,0,
    0,0,0,0,0,0,0,0,0,0,1,1,3,2,3,2,1,0,
    0,0,0,0,0,0,0,0,0,0,0,0,1,3,2,3,1,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,1,1,2,1,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,0,
};
static const part_t EAR_R = { 37, 4, 18, 22, EAR_R_PX };

static const uint8_t HEAD_PX[33 * 43] = {
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,1,1,1,1,1,1,1,1,1,1,1,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,1,1,1,1,4,4,4,4,4,4,4,4,4,4,3,4,3,1,1,1,1,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,1,1,5,4,5,4,5,4,5,4,5,4,4,4,4,4,4,4,4,3,4,3,3,1,1,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,1,1,4,5,4,5,4,5,4,5,4,5,4,4,4,4,4,4,4,4,3,4,3,3,3,3,3,1,1,0,0,0,0,0,0,0,
    0,0,0,0,0,0,1,5,4,5,5,5,5,5,5,5,5,5,5,5,4,5,4,4,4,4,4,4,4,4,3,3,3,3,3,3,1,0,0,0,0,0,0,
    0,0,0,0,0,1,4,4,5,4,5,5,5,5,5,5,5,5,5,5,5,4,4,4,4,4,4,4,4,3,3,3,3,3,3,3,3,1,0,0,0,0,0,
    0,0,0,0,1,4,4,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,4,5,4,4,4,4,4,4,3,4,3,3,3,3,3,3,1,0,0,0,0,
    0,0,0,1,4,4,5,4,5,5,5,5,12,12,12,5,5,5,5,5,5,4,5,4,4,4,4,4,12,12,12,3,3,3,3,3,3,2,3,1,0,0,0,
    0,0,1,4,4,5,5,5,5,5,5,5,12,12,12,5,5,5,5,5,5,5,5,5,4,4,4,4,12,12,12,4,3,3,3,3,3,3,2,3,1,0,0,
    0,0,1,4,4,4,5,4,5,5,5,5,5,5,5,5,5,5,5,5,5,4,5,4,4,4,4,4,4,3,4,3,3,3,3,3,3,2,2,2,1,0,0,
    0,1,4,4,4,5,4,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,4,5,4,4,4,4,4,4,3,4,3,3,3,3,3,3,2,3,2,1,0,
    0,1,4,4,4,4,5,4,5,5,5,5,5,5,5,5,5,5,5,5,5,4,5,4,4,4,4,4,4,3,4,3,3,3,3,3,3,2,3,2,2,1,0,
    1,4,4,4,4,5,4,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,4,4,4,4,4,4,4,4,3,4,3,3,3,3,3,3,2,3,2,2,1,
    1,4,4,4,4,4,4,4,5,4,5,5,5,5,5,5,5,5,5,4,5,4,4,4,4,4,4,4,4,3,3,3,3,3,3,3,3,2,2,2,2,2,1,
    1,4,4,4,4,4,4,5,4,5,4,5,5,5,5,5,5,5,4,5,4,5,4,4,4,4,4,4,4,4,3,3,3,3,3,3,3,3,2,2,2,2,1,
    1,3,4,4,4,4,4,4,4,4,5,4,5,4,5,4,5,4,5,4,4,4,4,4,4,4,4,3,4,3,3,3,3,3,3,2,3,2,2,2,2,2,1,
    1,4,4,4,4,4,4,4,4,8,8,8,8,8,8,8,4,5,4,4,4,8,4,4,4,4,4,8,8,8,8,8,8,8,3,3,2,3,2,2,2,2,1,
    1,3,4,3,4,4,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,2,2,2,2,2,1,
    1,3,3,4,4,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,2,2,2,2,1,
    1,3,3,3,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,2,2,2,1,
    1,3,3,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,2,2,1,
    0,1,3,8,8,7,8,8,8,7,8,8,8,7,8,8,8,7,8,8,8,7,8,8,8,7,8,8,8,7,8,8,8,7,8,8,8,7,8,8,2,1,0,
    0,1,3,8,7,8,7,8,7,8,7,8,7,8,7,8,7,8,7,8,7,8,7,8,7,8,7,8,7,8,7,8,7,8,7,8,7,8,7,8,2,1,0,
    0,0,1,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,1,0,0,
    0,0,1,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,1,0,0,
    0,0,0,1,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,1,0,0,0,
    0,0,0,0,1,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,1,0,0,0,0,
    0,0,0,0,0,1,7,6,7,6,7,6,7,6,7,6,7,6,7,6,7,6,7,6,7,6,7,6,7,6,7,6,7,6,7,6,7,1,0,0,0,0,0,
    0,0,0,0,0,0,1,6,6,7,6,6,6,7,6,6,6,7,6,6,6,7,6,6,6,7,6,6,6,7,6,6,6,7,6,6,1,0,0,0,0,0,0,
    0,0,0,0,0,0,0,1,1,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,1,1,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,1,1,6,6,6,6,6,2,2,2,2,2,6,2,2,2,2,2,6,6,6,6,6,1,1,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,2,2,2,2,2,2,2,2,2,1,1,1,1,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,1,1,1,1,1,1,1,1,1,1,1,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const part_t HEAD = { 11, 11, 43, 33, HEAD_PX };

static const uint8_t COLLAR_PX[11 * 29] = {
    0,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,0,
    1,21,21,21,21,21,21,21,21,21,21,21,21,1,24,1,21,21,21,21,21,21,21,21,21,21,21,21,1,
    0,1,1,20,20,20,20,20,20,20,20,20,1,24,24,24,1,20,20,20,20,20,20,20,20,20,1,1,0,
    0,0,0,1,1,1,1,1,20,20,20,1,24,24,24,24,24,1,20,20,20,1,1,1,1,1,0,0,0,
    0,0,0,0,0,0,0,0,1,1,1,24,23,24,23,24,23,24,1,1,1,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,1,23,23,23,23,23,23,23,23,23,1,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,1,23,23,23,23,23,23,23,1,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,1,22,23,22,25,22,23,22,1,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,1,22,22,22,25,22,22,22,1,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,1,22,22,22,22,22,22,22,1,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,1,1,1,1,1,1,1,0,0,0,0,0,0,0,0,0,0,0,
};
static const part_t COLLAR = { 18, 40, 29, 11, COLLAR_PX };

static const uint8_t ARM_PX[20 * 11] = {
    0,0,0,0,1,1,1,0,0,0,0,
    0,0,1,1,8,8,8,1,1,0,0,
    0,1,8,8,8,8,8,8,8,1,0,
    1,8,8,8,8,8,8,8,8,8,1,
    1,8,8,8,8,8,8,8,8,8,1,
    1,7,7,7,7,7,7,7,7,7,1,
    1,7,7,7,7,7,7,7,7,7,1,
    0,1,6,6,6,6,6,6,6,1,0,
    0,1,1,1,6,6,6,1,1,1,0,
    0,1,5,5,1,1,1,3,3,1,0,
    0,1,4,5,4,4,4,4,3,1,0,
    0,1,4,4,4,4,4,3,3,1,0,
    0,1,4,4,4,4,3,3,2,1,0,
    0,1,3,3,4,3,3,3,2,1,0,
    0,1,3,3,3,3,3,3,2,1,0,
    0,0,1,3,3,3,3,2,1,0,0,
    0,0,1,3,3,3,2,2,1,0,0,
    0,0,0,1,2,2,2,1,0,0,0,
    0,0,0,0,1,2,1,0,0,0,0,
    0,0,0,0,0,1,0,0,0,0,0,
};
static const part_t ARM = { 27, 31, 11, 20, ARM_PX };

#define ARM_CX 32   /* the paw of ARM */
#define ARM_CY 35

static uint8_t s_fb[W * H];     /* the frame, as palette indices */
static uint8_t s_head[W * H];   /* head, ears and face, drawn apart so they move as one */
static uint16_t s_pal[C_COUNT], s_pal_dim[C_COUNT];

static const uint32_t ACCENT[MUSE_MODE_COUNT] = {
    [MUSE_MODE_BOOT] = 0xffe0a8,     [MUSE_MODE_IDLE] = 0xffb866,
    [MUSE_MODE_LISTENING] = 0x63d2c6, [MUSE_MODE_THINKING] = 0xc9a8ff,
    [MUSE_MODE_SPEAKING] = 0xffd84f, [MUSE_MODE_ERROR] = 0xff6464,
    [MUSE_MODE_OFF] = 0x8f9ae0,
};

uint32_t muse_pixel_accent(muse_mode_t mode)
{
    return ACCENT[(unsigned)mode < MUSE_MODE_COUNT ? mode : MUSE_MODE_IDLE];
}

uint32_t muse_pixel_working_accent(void)
{
    return 0xff9f5c;
}

/* ---- Drawing ---- */

static float clampf(float x, float lo, float hi)
{
    return x < lo ? lo : x > hi ? hi : x;
}

static int iround(float x)
{
    return (int)floorf(x + 0.5f);
}

static void px(uint8_t *fb, int x, int y, uint8_t c)
{
    if (x >= 0 && x < W && y >= 0 && y < H) {
        fb[y * W + x] = c;
    }
}

static void hline(uint8_t *fb, int x0, int x1, int y, uint8_t c)
{
    for (int x = x0; x <= x1; x++) {
        px(fb, x, y, c);
    }
}

/* The same pixel on both sides of the face, `d` columns from its centre. */
static void pair(int d, int y, uint8_t c)
{
    px(s_head, CX - d, y, c);
    px(s_head, CX + d, y, c);
}

/* Half of a symmetric line: (distance from the centre, y) points. */
static void pairs(const int8_t (*pt)[2], int n, int dy, uint8_t c)
{
    for (int i = 0; i < n; i++) {
        pair(pt[i][0], pt[i][1] + dy, c);
    }
}
#define PAIRS(pts, dy, c) pairs(pts, (int)(sizeof(pts) / sizeof(pts[0])), dy, c)

/* A part of the dog at its own place, moved by (dx, dy); rows below `floor` are cut off. */
static void blit(uint8_t *fb, const part_t *p, int dx, int dy, int floor)
{
    const uint8_t *s = p->px;
    for (int y = p->y + dy; y < p->y + dy + p->h; y++) {
        for (int x = p->x + dx; x < p->x + dx + p->w; x++, s++) {
            if (*s && y <= floor) {
                px(fb, x, y, *s);
            }
        }
    }
}

static void stamp(int x, int y, const char *const *rows, int n, uint8_t c)
{
    for (int j = 0; j < n; j++) {
        for (int i = 0; rows[j][i]; i++) {
            if (rows[j][i] == '#') {
                px(s_fb, x + i, y + j, c);
            }
        }
    }
}

/* ---- Face ---- */

typedef enum { EYES_OPEN, EYES_WIDE, EYES_JOY, EYES_SLEEP, EYES_X } eyes_t;
typedef enum { MOUTH_CAT, MOUTH_HALF, MOUTH_TALK, MOUTH_GRIN, MOUTH_SAD } mouth_t;

static void draw_open_eye(int x, int y, float open, bool wide, int look)
{
    if (open < 0.3f) {      /* mid-blink */
        hline(s_head, x, x + 3, y + 3, C_EYE);
        px(s_head, x - 1, y + 2, C_EYE);
        px(s_head, x + 4, y + 2, C_EYE);
        return;
    }
    int top = open < 0.75f ? 2 : wide ? -1 : 0;
    for (int j = top; j < 5; j++) {
        bool cut = j == top || j == 4;
        hline(s_head, x + cut, x + 3 - cut, y + j, C_EYE);
    }
    /* The eyes stay put, so the face never looks lopsided: only the light in them moves. */
    int light = look > 0 ? 2 : 1;
    px(s_head, x + light, y + top, C_WHITE);
    px(s_head, x + light, y + top + 1, C_WHITE);
    px(s_head, x + 3 - light, y + 3, C_GLINT);
}

static void draw_eyes(eyes_t eyes, float open, int gx, int gy)
{
    /* Closed eyes: long, gentle arcs whose outer corners sit lower than the inner ones. */
    static const int8_t JOY[][2] = { {6, 25}, {7, 24}, {8, 24}, {9, 23}, {10, 23}, {11, 23}, {12, 23}, {13, 24}, {14, 25}, {15, 26} };
    static const int8_t SLEEP[][2] = { {6, 25}, {7, 26}, {8, 26}, {9, 27}, {10, 27}, {11, 27}, {12, 27}, {13, 27}, {14, 27}, {15, 26} };
    static const int8_t X[][2] = { {7, 24}, {8, 25}, {9, 26}, {10, 27}, {11, 28}, {11, 24}, {10, 25}, {8, 27}, {7, 28} };
    switch (eyes) {
    case EYES_JOY:
        PAIRS(JOY, 0, C_EYE);
        break;
    case EYES_SLEEP:
        PAIRS(SLEEP, 0, C_EYE);
        break;
    case EYES_X:
        PAIRS(X, 0, C_EYE);
        break;
    default:
        draw_open_eye(CX - 11, 24 + gy, open, eyes == EYES_WIDE, gx);
        draw_open_eye(CX + 8, 24 + gy, open, eyes == EYES_WIDE, gx);
        break;
    }
}

/* Rows of an open mouth: half width of the outline, of the inside and of the tongue (-1: none). */
typedef struct { int8_t y, edge, in, tongue; } mouth_row_t;

static void draw_mouth(mouth_t mouth)
{
    /* Every upper lip is the same cat-like "w". */
    static const int8_t LIP_S[][2] = { {3, 30}, {2, 31}, {1, 31}, {0, 30} };
    static const int8_t LIP_M[][2] = { {4, 30}, {3, 31}, {2, 31}, {1, 31}, {0, 30} };
    static const int8_t LIP_L[][2] = { {6, 30}, {5, 31}, {4, 31}, {3, 31}, {2, 31}, {1, 31}, {0, 30} };
    static const int8_t SAD[][2] = { {4, 32}, {3, 31}, {2, 31}, {1, 32}, {0, 32} };
    static const mouth_row_t HALF[] = { {31, -1, 0, -1}, {32, 2, 1, -1}, {33, 1, -1, 0} };
    static const mouth_row_t TALK[] = { {31, -1, 0, -1}, {32, 3, 2, -1}, {33, 3, 2, 1}, {34, 2, -1, 1}, {35, 1, -1, -1} };
    static const mouth_row_t GRIN[] = { {31, -1, 0, -1}, {32, 5, 4, -1}, {33, 5, 4, 2}, {34, 4, -1, 3}, {35, 3, -1, 1}, {36, 1, -1, -1} };
    const mouth_row_t *rows = NULL;
    int n = 0;
    switch (mouth) {
    case MOUTH_HALF: rows = HALF; n = 3; break;
    case MOUTH_TALK: rows = TALK; n = 5; break;
    case MOUTH_GRIN: rows = GRIN; n = 6; break;
    default: break;
    }
    for (int i = 0; i < n; i++) {
        const mouth_row_t *r = &rows[i];
        hline(s_head, CX - r->edge, CX + r->edge, r->y, C_LIP);
        hline(s_head, CX - r->in, CX + r->in, r->y, C_MOUTH);
        hline(s_head, CX - r->tongue, CX + r->tongue, r->y, C_TONGUE);
    }
    if (mouth == MOUTH_SAD) {
        PAIRS(SAD, 0, C_LIP);
    } else if (mouth == MOUTH_GRIN) {
        PAIRS(LIP_L, 0, C_LIP);
    } else if (mouth == MOUTH_TALK) {
        PAIRS(LIP_M, 0, C_LIP);
    } else {
        PAIRS(LIP_S, 0, C_LIP);
    }
}

/* Copies the head layer into the frame. */
static void place_head(int dx, int dy)
{
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            uint8_t c = s_head[y * W + x];
            if (c) {
                px(s_fb, x + dx, y + dy, c);
            }
        }
    }
}

/* ---- Things around the dog ---- */

static void draw_heart(int x, int y)
{
    static const char *const HEART[] = { ".#.#.", "#####", "#####", ".###.", "..#.." };
    stamp(x, y, HEART, 5, C_HEART);
    px(s_fb, x + 1, y + 1, C_HEARTL);
}

static void draw_z(int x, int y, int n)
{
    hline(s_fb, x, x + n - 1, y, C_ZZZ);
    hline(s_fb, x, x + n - 1, y + n - 1, C_ZZZ);
    for (int i = 0; i < n; i++) {
        px(s_fb, x + n - 1 - i, y + i, C_ZZZ);
    }
}

/* Dotted arcs on both sides of the head, more and brighter as the voice gets louder. */
static void draw_waves(float t, float level, uint8_t near, uint8_t far)
{
    int n = 1 + (int)(level * 2.6f);
    int phase = (int)(t * 6) % 3;
    for (int i = 0; i < n && i < 3; i++) {
        float r = 25.0f + i * 3.0f;
        for (int k = -3; k <= 3; k++) {
            float a = k * 0.13f;
            int x = iround(r * cosf(a)), y = 27 + iround(r * sinf(a));
            uint8_t c = i == phase ? near : far;
            px(s_fb, CX + x, y, c);
            px(s_fb, CX - x, y, c);
        }
    }
}

static void draw_twinkle(int x, int y, float phase)
{
    float v = sinf(phase);
    if (v < -0.2f) {
        return;
    }
    px(s_fb, x, y, C_TAGL);
    if (v > 0.5f) {
        px(s_fb, x - 1, y, C_TAGM);
        px(s_fb, x + 1, y, C_TAGM);
        px(s_fb, x, y - 1, C_TAGM);
        px(s_fb, x, y + 1, C_TAGM);
    }
}

static void draw_keyboard(int ox, float t)
{
    for (int y = 56; y <= 62; y++) {
        hline(s_fb, 17 + ox + (y == 56 || y == 62), 47 + ox - (y == 56 || y == 62), y, y == 56 || y == 62 ? C_OUT : C_KEYB);
        px(s_fb, 17 + ox, y, y == 56 || y == 62 ? 0 : C_OUT);
        px(s_fb, 47 + ox, y, y == 56 || y == 62 ? 0 : C_OUT);
    }
    int lit = (int)(t * 7) * 5 % 18;
    for (int i = 0; i < 18; i++) {
        int x = 19 + ox + i % 9 * 3, y = 58 + i / 9 * 2;
        hline(s_fb, x, x + 1, y, i == lit ? C_TAGM : C_KEY);
    }
}

static void draw_spinner(int x, int y, float t)
{
    static const int8_t P[8][2] = { {0, -4}, {3, -3}, {4, 0}, {3, 3}, {0, 4}, {-3, 3}, {-4, 0}, {-3, -3} };
    int head = (int)(t * 9) % 8;
    for (int i = 0; i < 8; i++) {
        int age = (head - i + 8) % 8;
        uint8_t c = age == 0 ? C_TAGL : age < 3 ? C_TAGM : age < 5 ? C_TAGD : C_FD;
        px(s_fb, x + P[i][0], y + P[i][1], c);
        px(s_fb, x + P[i][0] + 1, y + P[i][1], c);
    }
}

/* ---- One frame ---- */

/* A raised front leg with its paw centred at (x, y); `slant` leans it back to the body. */
static void draw_arm(int x, int y, int oy, float slant)
{
    const uint8_t *s = ARM.px;
    for (int j = 0; j < ARM.h; j++) {
        int below = ARM.y + j - ARM_CY - 2;
        int dx = below > 0 ? iround(below * slant) : 0;
        for (int i = 0; i < ARM.w; i++, s++) {
            if (*s && (below <= 2 || y + ARM.y + j - ARM_CY <= 56)) {
                px(s_fb, x + ARM.x + i - ARM_CX + dx, y + ARM.y + j - ARM_CY + oy, *s);
            }
        }
    }
}

static void update_life(float dt, float t, float *open, int *gx, int *gy, int *twitch)
{
    static uint32_t seed = 0x6d2b79f5;
    static float blink_at, blink_t = 9, gaze_at, twitch_at;
    static int look_x, look_y;
    static bool again;
#define RANDOM() ((seed = seed * 1664525u + 1013904223u) >> 16)
    blink_t += dt;
    if (t >= blink_at || blink_at > t + 10) {
        blink_t = 0;
        again = !again && RANDOM() % 5 == 0;
        blink_at = t + (again ? 0.28f : 2.2f + RANDOM() % 300 * 0.01f);
    }
    if (t >= gaze_at || gaze_at > t + 10) {
        look_x = (int)(RANDOM() % 3) - 1;
        look_y = RANDOM() % 4 == 0 ? -1 : 0;
        gaze_at = t + 1.2f + RANDOM() % 240 * 0.01f;
    }
    if (t >= twitch_at || twitch_at > t + 20) {
        twitch_at = t + 3.5f + RANDOM() % 400 * 0.01f;
    }
#undef RANDOM
    float left = twitch_at - t;
    *twitch = left < 0.12f || (left > 0.22f && left < 0.32f);
    *open = blink_t < 0.18f ? fabsf(blink_t - 0.09f) / 0.09f : 1.0f;
    *gx = look_x;
    *gy = look_y;
}

static void update_palette(float bright)
{
    for (int i = 0; i < C_COUNT; i++) {
        int f = (int)(bright * 256);
        int r = (int)(PALETTE[i] >> 16) * f >> 8, g = (int)(PALETTE[i] >> 8 & 255) * f >> 8, b = (int)(PALETTE[i] & 255) * f >> 8;
        s_pal[i] = (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | b >> 3);
        r = r * 184 >> 8;
        g = g * 184 >> 8;
        b = b * 184 >> 8;
        s_pal_dim[i] = (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | b >> 3);
    }
}

#define DOZE_AFTER 120.0f   /* seconds of IDLE before the dog falls asleep */

void muse_pixel_render(const muse_pose_t *p)
{
    static muse_speaking_t speech;
    static float last_t, wag, lift[2];
    float t = p->t, dt = last_t > 0 && t > last_t ? clampf(t - last_t, 0, 0.2f) : 0.04f;   /* t may start over */
    last_t = t;

    muse_mode_t mode = p->mode;
    bool joy = p->happy > 0.2f && mode != MUSE_MODE_ERROR && mode != MUSE_MODE_OFF;
    bool working = mode == MUSE_MODE_THINKING && p->working > 0.5f;
    bool doze = !joy && mode == MUSE_MODE_IDLE && p->mode_t > DOZE_AFTER;
    muse_speaking_update(&speech, mode == MUSE_MODE_SPEAKING, dt, p->mode_t, p->level);

    float open;
    int gx, gy, twitch;
    update_life(dt, t, &open, &gx, &gy, &twitch);

    /* What each state does with the body, the head and the face. */
    eyes_t eyes = EYES_OPEN;
    mouth_t mouth = MOUTH_CAT;
    int ox = 0, oy = 0, ear = 0;
    float nod = sinf(t * 1.9f) > 0.25f ? -1.0f : 0.0f;    /* breathing */
    float wag_rate = 3.0f, wag_size = 1.2f;
    float up[2] = { 0, 0 };                              /* front paws: 0 on the floor, 1 raised */
    float bright = 1;

    switch (mode) {
    case MUSE_MODE_BOOT: {
        /* Jumps up into view, then opens its eyes. */
        float a = clampf(p->mode_t / 0.55f, 0, 1);
        oy = iround((1 - a) * (1 - a) * 46 - sinf(a * 3.1416f) * 4);
        open = clampf((p->mode_t - 0.9f) / 0.25f, 0, 1);
        gx = gy = 0;
        wag_rate = 9;
        wag_size = p->mode_t > 0.9f ? 2 : 0;
        break;
    }
    case MUSE_MODE_LISTENING:
        eyes = EYES_WIDE;
        gx = gy = 0;
        ear = -1 - (p->level > 0.35f);
        wag_rate = 5;
        break;
    case MUSE_MODE_THINKING:
        if (working) {
            gx = 0;
            gy = 1;
            nod = 1;
            wag_rate = 6;
        } else {
            gx = sinf(t * 1.3f) > 0 ? 1 : -1;
            gy = -1;
            up[1] = 1;
            wag_rate = 1.6f;
        }
        break;
    case MUSE_MODE_SPEAKING:
        mouth = speech.mouth > 0.45f ? MOUTH_TALK : speech.mouth > 0.12f ? MOUTH_HALF : MOUTH_CAT;
        gx = iround(clampf(speech.gaze * 1.4f, -1, 1));
        gy = 0;
        nod = speech.nod > 0.25f ? 1 : -iround(clampf(speech.energy * 1.6f, 0, 1));
        if (speech.eye_wide > 0.4f) {
            eyes = EYES_WIDE;
        }
        up[0] = speech.lift[0];
        up[1] = speech.lift[1];
        wag_rate = 7;
        wag_size = 1.6f;
        break;
    case MUSE_MODE_ERROR:
        eyes = EYES_X;
        mouth = MOUTH_SAD;
        ear = 3;
        nod = 1;
        ox = p->mode_t < 0.6f ? iround(sinf(t * 24) * 1.6f) : 0;
        wag_size = 0;
        break;
    case MUSE_MODE_OFF:
        /* Waves goodbye, falls asleep, fades out. */
        up[1] = clampf(p->mode_t / 0.15f, 0, 1) * clampf((0.95f - p->mode_t) / 0.15f, 0, 1);
        if (p->mode_t > 0.75f) {
            eyes = EYES_SLEEP;
        }
        bright = clampf((1.5f - p->mode_t) / 0.4f, 0, 1);
        gx = gy = 0;
        break;
    default:
        ear = twitch;
        if (doze) {
            eyes = EYES_SLEEP;
            nod = sinf(t * 1.1f) > 0 ? 1 : 0;
            ear = 1;
            wag_size = 0;
        }
        break;
    }
    if (joy) {
        eyes = EYES_JOY;
        mouth = MOUTH_GRIN;
        oy -= iround(fabsf(sinf(t * 8.5f)) * 3.0f * p->happy);
        nod = 0;
        ear = oy < -1 ? 1 : 0;
        wag_rate = 22;
        wag_size = 3;
        up[0] = up[1] = 0;
    }
    update_palette(bright);
    memset(s_fb, C_NONE, sizeof(s_fb));
    memset(s_head, C_NONE, sizeof(s_head));

    /* Body. */
    wag += dt * wag_rate;
    if (wag > 6.2831853f) {
        wag -= 6.2831853f;
    }
    float swing = sinf(wag) * wag_size;
    blit(s_fb, &TAIL, ox + iround(swing + (joy ? 2 : 0)), oy - iround(fabsf(swing) * 0.4f), H);
    blit(s_fb, &BODY, ox, oy, H);
    for (int i = 0; i < 2; i++) {
        lift[i] += (up[i] - lift[i]) * clampf(dt * 14, 0, 1);
        if (lift[i] < 0.12f && !working) {
            blit(s_fb, &PAW, ox + (i ? 14 : 0), oy, H);
        }
    }

    /* Head. */
    blit(s_head, &EAR_L, 0, ear, H);
    blit(s_head, &EAR_R, 0, mode == MUSE_MODE_IDLE && !joy && !doze ? 0 : ear, H);
    blit(s_head, &HEAD, 0, 0, H);
    for (int d = 11; d <= 13; d++) {
        pair(d, 29, C_BLUSH);
        pair(d, 30, C_BLUSH);
    }
    draw_eyes(eyes, open, gx, gy);
    draw_mouth(mouth);
    place_head(ox, oy + iround(nod));
    blit(s_fb, &COLLAR, ox, oy, H);

    /* Paws in front. */
    if (working) {
        draw_keyboard(ox, t);
        blit(s_fb, &PAW, ox, oy - (sinf(t * 13) > 0.2f ? 5 : 3), H);
        blit(s_fb, &PAW, ox + 14, oy - (sinf(t * 13) < -0.2f ? 5 : 3), H);
    } else {
        for (int i = 0; i < 2; i++) {
            if (lift[i] < 0.12f) {
                continue;
            }
            int side = i ? 1 : -1;
            float x = CX + side * (7 + 8 * lift[i]), y = 57 - 14 * lift[i], slant = -0.7f * side;
            if (mode == MUSE_MODE_THINKING) {       /* to the chin */
                x = CX + side * (7 + 1 * lift[i]);
                y = 57 - 16 * lift[i];
                slant = 0.1f * side;
            } else if (mode == MUSE_MODE_OFF) {     /* waving */
                x += sinf(t * 17) * 2 * lift[i];
                y -= 2 * lift[i];
            }
            draw_arm(iround(x) + ox, iround(y), oy, slant);
        }
    }

    /* Around the dog. */
    if (joy) {
        float rise = t * 0.9f - floorf(t * 0.9f);
        draw_heart(55, 24 - iround(rise * 16));
        rise = t * 0.9f + 0.5f - floorf(t * 0.9f + 0.5f);
        draw_heart(3, 32 - iround(rise * 16));
    } else if (mode == MUSE_MODE_BOOT) {
        static const int8_t AT[5][2] = { {6, 12}, {58, 14}, {5, 40}, {60, 34}, {32, 5} };
        for (int i = 0; i < 5; i++) {
            if (p->mode_t > 0.5f + i * 0.18f) {
                draw_twinkle(AT[i][0], AT[i][1], p->mode_t * 5 - i);
            }
        }
    } else if (mode == MUSE_MODE_LISTENING) {
        draw_waves(t, p->level, C_COLL, C_COLD);
    } else if (mode == MUSE_MODE_SPEAKING) {
        if (speech.mouth > 0.12f) {
            draw_waves(t, speech.mouth * 0.6f, C_TAGM, C_TAGD);
        }
    } else if (working) {
        draw_spinner(58, 7, t);
    } else if (mode == MUSE_MODE_THINKING) {
        int n = (int)(p->mode_t * 2.5f) % 4;
        for (int i = 0; i < 3; i++) {
            int x = 54 + i * 3, y = 13 - i * 4, s = i == 0 ? 1 : 2;
            for (int j = 0; j < s && i < n; j++) {
                hline(s_fb, x, x + s - 1, y + j, C_THINK);
            }
        }
    } else if (mode == MUSE_MODE_ERROR) {
        static const char *const BANG[] = { "###", "###", "###", ".#.", ".#.", "...", ".#.", ".#." };
        if (p->mode_t < 0.6f || (int)(t * 2) % 4) {
            stamp(57, 4, BANG, 8, C_ALERT);
        }
    } else if (doze || (mode == MUSE_MODE_OFF && eyes == EYES_SLEEP)) {
        int n = doze ? (int)(t * 1.2f) % 4 : 3;
        if (n > 0) {
            draw_z(53, 16, 3);
        }
        if (n > 1) {
            draw_z(58, 10, 4);
        }
    }
}

/* ---- To the screen ---- */

#define MAX_PX 512
#define LAST 0x80           /* the last pixel of a cell: drawn dim, for a faint pixel grid */

static uint8_t s_cell[MAX_PX];

void muse_pixel_set_size(int size)
{
    size = size > MAX_PX ? MAX_PX : size < 1 ? 1 : size;
    for (int i = 0; i < size; i++) {
        int cell = i * W / size;
        bool last = size >= 3 * W && (i + 1) * W / size > cell;
        s_cell[i] = (uint8_t)(cell | (last ? LAST : 0));
    }
}

void muse_pixel_scale(uint16_t *dst, int stride_px, int x0, int x1, int y0, int y1)
{
    size_t n = (size_t)(x1 - x0 + 1);
    for (int y = y0; y <= y1; y++, dst += stride_px) {
        if (y > y0 && s_cell[y] == s_cell[y - 1]) {
            memcpy(dst, dst - stride_px, n * sizeof(*dst));
            continue;
        }
        const uint8_t *row = &s_fb[(s_cell[y] & ~LAST) * W];
        bool dim = s_cell[y] & LAST;
        for (size_t i = 0; i < n; i++) {
            uint8_t cell = s_cell[(size_t)x0 + i];
            uint8_t c = row[cell & ~LAST];
            dst[i] = dim || (cell & LAST) ? s_pal_dim[c] : s_pal[c];
        }
    }
}
