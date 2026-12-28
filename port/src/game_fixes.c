/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The table of the game fixes (game_fixes.h) and the code that puts them in. The pieces are in game_fixes_code.S. */
#include <stdio.h>
#include <string.h>
#include "game_fixes.h"
#include "gpu/native/native_game_fixes.h"

extern const unsigned char tlg_game_fixes_code[], tlg_game_fixes_data[], tlg_game_fixes_end[];
extern const uint32_t tlg_game_fixes_relocs[], tlg_game_fixes_relocs_end[];
extern const unsigned char tlg_fix_aim_pitch[], tlg_fix_bird_gaze_xz[], tlg_fix_bird_gaze_y[],
    tlg_fix_body_ik_blend[], tlg_fix_body_ik_blend_b[], tlg_fix_call_hands_read[], tlg_fix_call_hands_write[],
    tlg_fix_circle_way[], tlg_fix_colour_alpha[], tlg_fix_contact_second[], tlg_fix_curve_check[],
    tlg_fix_fade_key[], tlg_fix_fish_radius[], tlg_fix_foot_ground[], tlg_fix_fork_distance[], tlg_fix_fork_walk[],
    tlg_fix_gaze_ease[], tlg_fix_gaze_point_a[], tlg_fix_gaze_point_b[], tlg_fix_generator_release[],
    tlg_fix_height_lerp[], tlg_fix_hidden_particles[], tlg_fix_layer_order[], tlg_fix_mesh_list_leak[],
    tlg_fix_mission_timer[], tlg_fix_nearest_exclude[], tlg_fix_pan_lerp[], tlg_fix_quad_count[],
    tlg_fix_quad_next[], tlg_fix_quad_room[], tlg_fix_ragdoll_chain[], tlg_fix_run_to_item[],
    tlg_fix_run_to_trico[], tlg_fix_second_touch[], tlg_fix_spear_limit[], tlg_fix_spear_triangle[],
    tlg_fix_spring_limit[], tlg_fix_turn_ahead[];

const TlgGameFix tlg_game_fixes[] = {
    /* 67 soldier-pieces: The middle of a bursting soldier's pieces: the largest x and z were searched downwards
     * from a tiny number, so all pieces flew one way */
    {"soldier-pieces", 0x0150dda9, 8, "c5fa1005bff7fd00", "c5fa10051710fe00", NULL, 0},
    {"soldier-pieces", 0x0150df03, 4, "c5fa5dd2", "c5fa5fd2", NULL, 0},
    {"soldier-pieces", 0x0150df11, 4, "c5f25dc0", "c5f25fc0", NULL, 0},
    /* 68 freemove-reverse: Trico's free move along an edge taken backwards: the way was measured along the one
     * direction and walked along the other */
    {"freemove-reverse", 0x01443792, 5, "c4c17a59c3", "c4c13a59c3", NULL, 0},
    {"freemove-reverse", 0x01443797, 5, "c4c17259cc", "c4c13259cc", NULL, 0},
    {"freemove-reverse", 0x014437c1, 5, "c4c16a59cd", "c4c12a59cd", NULL, 0},
    /* 69 bird-gaze: Small birds look at the player within 10 m: the distance was the player's distance from the
     * middle of the world */
    {"bird-gaze", 0x0154be58, 8, "c5f96ed1c5f96ed8", NULL, tlg_fix_bird_gaze_xz, 0},
    {"bird-gaze", 0x0154be7c, 11, "c5f259c941898d48040000", NULL, tlg_fix_bird_gaze_y, 0},
    /* 70 layer-order: Layered effects are sorted by their own material's key, not by the first part's */
    {"layer-order", 0x01e06a66, 10, "498b4f188b85b8feffff", NULL, tlg_fix_layer_order, 0},
    /* 71 generator-release: An enemy generator switched off forgets the object it gives back (it gave it back a
     * second time when deleted) */
    {"generator-release", 0x01bc4a66, 7, "4d8bb788000000", NULL, tlg_fix_generator_release, 0},
    /* 72 eye-cone: The soft limit of Trico's eye cone works on angles beyond the limit (the test was the wrong way
     * round) */
    {"eye-cone", 0x0218ffc9, 4, "c5f82ec3", "c5f82ed8", NULL, 0},
    {"eye-cone", 0x0242e1f9, 4, "c5f82ec3", "c5f82ed8", NULL, 0},
    /* 72 face-pose: Trico's face: the pose for values under -0.5 is blended in (from -0.5 to -1); it never was */
    {"face-pose", 0x02192634, 8, "c5da5d0548273600", "c5da5f0548273600", NULL, 0},
    {"face-pose", 0x0219263c, 9, "c5dac20d3727360001", "c5dac20d372736000b", NULL, 0},
    {"face-pose", 0x024307a4, 8, "c5da5d05409b0c00", "c5da5f05409b0c00", NULL, 0},
    {"face-pose", 0x024307ac, 9, "c5dac20d2f9b0c0001", "c5dac20d2f9b0c000b", NULL, 0},
    /* 72 gaze-ease: A value of Trico's gaze eases in over 0.75 s; it was set to the end after the first step */
    {"gaze-ease", 0x0222ff9f, 6, "c5f82ed87509", NULL, tlg_fix_gaze_ease, 0},
    /* 72 wall-lift: Trico's avoidance of walls: the push fades out with the distance (it was strongest at the far
     * end and jumped at 0) */
    {"wall-lift", 0x021c639f, 6, "0f879b000000", "0f839b000000", NULL, 0},
    {"wall-lift", 0x021c63ef, 4, "c5f25cc0", "0f1f4000", NULL, 0},
    /* 72 foot-ground: The boy's second foot also notices that the ground object changed */
    {"foot-ground", 0x020eef4b, 5, "4139dc7570", NULL, tlg_fix_foot_ground, 0},
    /* 72 call-hands: The boy's two calling hands ease their wrists each for itself */
    {"call-hands", 0x01ff96c1, 8, "c5da592597dcaf04", NULL, tlg_fix_call_hands_read, 0},
    {"call-hands", 0x01ff989e, 8, "c5fa110dbadaaf04", NULL, tlg_fix_call_hands_write, 0},
    /* 72 spring-limit: A swinging part pushed past its limit is held at the limit in its own direction */
    {"spring-limit", 0x0207f870, 50, "c5fa105424f8c5e259c2c5da59cac5d259d2c4c17a58c2c4c17258fbc4c16a58f1c5fa1106c5fa117e04c5fa11760889460c", NULL, tlg_fix_spring_limit, 0},
    /* 72 body-ik-blend: Two values of the boy's body pose that the blend of two poses left out */
    {"body-ik-blend", 0x0205fbb4, 10, "c4c162598424800c0000", NULL, tlg_fix_body_ik_blend, 0},
    {"body-ik-blend", 0x0239ba74, 10, "c4c162598424600c0000", NULL, tlg_fix_body_ik_blend_b, 0},
    /* 72 aim-pitch: The up and down angle of an aimed head: height against distance, not against distance squared */
    {"aim-pitch", 0x0236f90f, 5, "e804e11400", NULL, tlg_fix_aim_pitch, 1},
    {"aim-pitch", 0x01ff462f, 5, "e8e4934c00", NULL, tlg_fix_aim_pitch, 1},
    /* 72 ragdoll-chain: A ragdoll chain is measured on its own bones */
    {"ragdoll-chain", 0x01e27635, 6, "c4c17c1046d0", NULL, tlg_fix_ragdoll_chain, 0},
    /* 72 chain-swing: A hanging chain gets its own swing limit back after a path node (another value was kept) */
    {"chain-swing", 0x0180a759, 7, "418b86c8000000", "418b86cc000000", NULL, 0},
    /* 73 turn-spot: Trico turns to the place that passed the test, not to the last one looked at */
    {"turn-spot", 0x013b526f, 7, "8b842468020000", "4489f80f1f4000", NULL, 0},
    {"turn-spot", 0x013b5287, 2, "ffc8", "6690", NULL, 0},
    /* 73 fork-distance: At a fork of an edge path the first branch counts too */
    {"fork-distance", 0x013bf4ab, 6, "0f8473010000", NULL, tlg_fix_fork_distance, 0},
    /* 73 fork-walk: A walk along edges goes on from the chosen branch, not from the last one looked at */
    {"fork-walk", 0x013c18cf, 7, "488b9dd8feffff", "0f1f8000000000", NULL, 0},
    {"fork-walk", 0x013c1903, 7, "488b8e38020000", NULL, tlg_fix_fork_walk, 0},
    /* 73 edge-choice: The choice of an edge: the angle's limit moves down by 1, not up */
    {"edge-choice", 0x01b38f92, 8, "c5fa58056a789b00", "c5fa58056e789b00", NULL, 0},
    /* 73 run-to-item: The boy running to an item or to Trico: his direction comes from his rotation, not from his
     * place */
    {"run-to-item", 0x0146b6d8, 5, "e8837fffff", NULL, tlg_fix_run_to_item, 1},
    {"run-to-item", 0x0146344d, 5, "e80e020000", NULL, tlg_fix_run_to_trico, 1},
    /* 73 fish-radius: Fish use the size of the nearest area also when it is the first one */
    {"fish-radius", 0x01567e0b, 5, "c4411857e4", NULL, tlg_fix_fish_radius, 0},
    {"fish-radius", 0x01567e2a, 5, "c4411857e4", "0f1f440000", NULL, 0},
    /* 73 nearest-exclude: The nearest object: the first one of several can be left out too */
    {"nearest-exclude", 0x015794da, 6, "c5f855c16690", NULL, tlg_fix_nearest_exclude, 0},
    /* 73 path-length: A planned path gets its own length back, not another path's */
    {"path-length", 0x0142bb37, 7, "498b8540060000", "498b8538060000", NULL, 0},
    /* 73 path-trim: The way back from a path's end adds up each piece, not the last one again and again */
    {"path-trim", 0x014302a0, 5, "c5da586110", "c5da586010", NULL, 0},
    /* 73 gaze-point: The point a creature's search found is the one it then looks at */
    {"gaze-point", 0x01435a3d, 8, "41898424ec070000", NULL, tlg_fix_gaze_point_a, 0},
    {"gaze-point", 0x01435b40, 8, "45898424ec070000", NULL, tlg_fix_gaze_point_b, 0},
    /* 73 turn-ahead: A turn ahead is measured against the first piece of the path */
    {"turn-ahead", 0x0159a1bc, 8, "c5c25cd6c5f82ed0", NULL, tlg_fix_turn_ahead, 0},
    /* 73 curve-check: The curve check knows the radii in front of its window */
    {"curve-check", 0x0159a773, 6, "0f8787000000", "660f1f440000", NULL, 0},
    {"curve-check", 0x0159a7e5, 7, "c5f82e55c4730d", NULL, tlg_fix_curve_check, 0},
    /* 73 circle-crossing: The point where a path meets a circle lies on the circle */
    {"circle-crossing", 0x01b1af7c, 5, "c4c16258ce", "c58a5ccb90", NULL, 0},
    {"circle-crossing", 0x01b1af81, 5, "c4c15a58db", "c5a25cdc90", NULL, 0},
    {"circle-crossing", 0x01b1af86, 5, "c4c14a58e1", "c5b25ce690", NULL, 0},
    {"circle-crossing", 0x01b1afc8, 6, "c4c16a584500", NULL, tlg_fix_circle_way, 0},
    /* 73 area-score: The best and worst direction of an area: the first direction counts too */
    {"area-score", 0x01b292e8, 5, "b901000000", "b900000000", NULL, 0},
    /* 74 height-lerp: The ground height between grid points: the two fractions were swapped */
    {"height-lerp", 0x0198e64c, 9, "c4413857c0c57828d8", NULL, tlg_fix_height_lerp, 0},
    /* 74 colour-alpha: An animated colour's alpha comes from the colour, not from its slope */
    {"colour-alpha", 0x01cc1f69, 8, "488b47504c8b4768", NULL, tlg_fix_colour_alpha, 0},
    {"colour-alpha", 0x01cc20bb, 3, "c1e818", "4489c8", NULL, 0},
    /* 74 contact-second: A collision reports the second body's own kind */
    {"contact-second", 0x01f9852b, 14, "48898550feffff4c899558feffff", NULL, tlg_fix_contact_second, 0},
    /* 74 spear-triangle: A spear sticks in triangles, not also beside them */
    {"spear-triangle", 0x01aa4654, 14, "c5f82e15bcbda4000f879e000000", NULL, tlg_fix_spear_triangle, 0},
    /* 74 spear-limit: Over 20 lying spears the farthest go first, not the first in the list */
    {"spear-limit", 0x01aa3d50, 7, "8d43ff498b0c24", NULL, tlg_fix_spear_limit, 0},
    /* 74 fade-key: A new fade of a music layer replaces the running one */
    {"fade-key", 0x011d1443, 7, "498b8ee8040000", NULL, tlg_fix_fade_key, 0},
    {"fade-key", 0x011d1567, 2, "774b", "eb4b", NULL, 0},
    /* 75 fade-delay: A fade's start delay changes only that fade's step */
    {"fade-delay", 0x011c9ffe, 4, "c5da58e0", "c5e25ce0", NULL, 0},
    {"fade-delay", 0x011ca058, 8, "c5fa10a598feffff", "c5fa10a5a0feffff", NULL, 0},
    /* 75 hidden-particles: A list with no visible particle draws none */
    {"hidden-particles", 0x019f4073, 5, "448b4cc808", NULL, tlg_fix_hidden_particles, 0},
    /* 75 second-touch: Another controller's update no longer clears the first one's second touch */
    {"second-touch", 0x01d2ef17, 49, "66c7867e0c0000000066c74500000066c786800c0000000066c7840e7a0c00000000c686820c0000ffc6840e7c0c0000ff", NULL, tlg_fix_second_touch, 0},
    /* 75 mesh-list-leak: A released physics mesh frees its list too */
    {"mesh-list-leak", 0x01f843a7, 8, "4c89ffe8f9945300", NULL, tlg_fix_mesh_list_leak, 0},
    /* 77 mission-timer: A mission timer started again is not added a second time */
    {"mission-timer", 0x01984aaa, 5, "44896c0108", NULL, tlg_fix_mission_timer, 0},
    /* 77 pan-lerp: The volume between two steps of the left-right table */
    {"pan-lerp", 0x011b54fb, 8, "0fb6c8c1e80629ca", NULL, tlg_fix_pan_lerp, 0},
    /* 77 relocater-names: Six script names are taken out under the spelling they were added with */
    {"relocater-names", 0x025833e1, 4, "52425245", "52425265", NULL, 0},
    {"relocater-names", 0x025833f4, 4, "52425245", "52425265", NULL, 0},
    {"relocater-names", 0x02583409, 4, "52425245", "52425265", NULL, 0},
    {"relocater-names", 0x0258341d, 4, "52425245", "52425265", NULL, 0},
    {"relocater-names", 0x0258342c, 4, "52425245", "52425265", NULL, 0},
    {"relocater-names", 0x02583443, 4, "52425245", "52425265", NULL, 0},
    /* 78 four-sided-face: A four-sided collision face gives both its triangles */
    {"four-sided-face", 0x0128cc41, 6, "89de895c2434", NULL, tlg_fix_quad_room, 0},
    {"four-sided-face", 0x0128cf80, 5, "488b7c2478", NULL, tlg_fix_quad_next, 0},
    {"four-sided-face", 0x0128cf9f, 2, "ffc2", "6690", NULL, 0},
    {"four-sided-face", 0x0128cfab, 5, "448b7c2408", NULL, tlg_fix_quad_count, 0},
    {"four-sided-face", 0x0128cfba, 5, "44037c2434", "0f1f440000", NULL, 0},
};
const unsigned tlg_game_fix_places = sizeof(tlg_game_fixes) / sizeof(tlg_game_fixes[0]);
enum { IMAGE_BASE = 0x1000000, LONGEST = 64 };

static void from_hex(const char *text, unsigned char *out, unsigned length) {
    for (unsigned i = 0; i < length; ++i) {
        unsigned value = 0;
        for (unsigned k = 0; k < 2; ++k) {
            const char c = text[i * 2 + k];
            value = value * 16 + (unsigned)(c <= '9' ? c - '0' : c - 'a' + 10);
        }
        out[i] = (unsigned char)value;
    }
}
static int in_reach(int64_t delta) { return delta >= INT32_MIN && delta <= INT32_MAX; }

size_t tlg_game_fixes_block_size(void) { return (size_t)(tlg_game_fixes_end - tlg_game_fixes_code); }
size_t tlg_game_fixes_code_size(void) { return (size_t)(tlg_game_fixes_data - tlg_game_fixes_code); }

int tlg_game_fixes_apply(unsigned char *image, uint64_t image_size, unsigned char *block, const char *setting,
                         TlgGameFixReport *report) {
    memset(report, 0, sizeof(*report));
    const int64_t low = (int64_t)(uintptr_t)image - (int64_t)(uintptr_t)(block + tlg_game_fixes_block_size());
    const int64_t high = (int64_t)(uintptr_t)(image + image_size) - (int64_t)(uintptr_t)block;
    if (!in_reach(low) || !in_reach(high)) return 0;
    memcpy(block, tlg_game_fixes_code, tlg_game_fixes_block_size());
    for (const uint32_t *at = tlg_game_fixes_relocs; at < tlg_game_fixes_relocs_end; ++at) {
        uint32_t offset;
        memcpy(&offset, block + *at, 4);
        const int32_t relative = (int32_t)((int64_t)(uintptr_t)(image + offset) - (int64_t)(uintptr_t)(block + *at + 4));
        memcpy(block + *at, &relative, 4);
    }
    for (unsigned first = 0, next; first < tlg_game_fix_places; first = next) {
        const char *name = tlg_game_fixes[first].name;
        int fits = 1;
        for (next = first; next < tlg_game_fix_places && !strcmp(tlg_game_fixes[next].name, name); ++next) {
            const TlgGameFix *f = &tlg_game_fixes[next];
            unsigned char bytes[LONGEST];
            const uint64_t offset = f->address - IMAGE_BASE;
            from_hex(f->expected, bytes, f->length);
            fits &= offset + f->length <= image_size && !memcmp(image + offset, bytes, f->length);
        }
        ++report->fixes;
        if (!tlg_game_fix_listed(setting, name)) {
            ++report->off;
            continue;
        }
        if (!fits) {
            ++report->unfit;
            const size_t used = strlen(report->unfit_names);
            snprintf(report->unfit_names + used, sizeof(report->unfit_names) - used, " %s", name);
            continue;
        }
        for (unsigned i = first; i < next; ++i) {
            const TlgGameFix *f = &tlg_game_fixes[i];
            unsigned char bytes[LONGEST], *site = image + (f->address - IMAGE_BASE);
            if (f->bytes) {
                from_hex(f->bytes, bytes, f->length);
            } else {
                const int32_t relative = (int32_t)((block + (f->piece - tlg_game_fixes_code)) - (site + 5));
                memset(bytes, 0x90, f->length);
                bytes[0] = f->call ? 0xe8 : 0xe9;
                memcpy(bytes + 1, &relative, 4);
            }
            memcpy(site, bytes, f->length);
        }
        ++report->on;
    }
    return 1;
}
