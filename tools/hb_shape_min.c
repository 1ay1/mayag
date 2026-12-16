// hb_shape_min FONT TEXT [--face-index=N] [--script=Xxxx] [--direction=ltr|rtl]
//              [--language=xx] [--features=+a,-b] [--variations=wght=700,...]
//
// A minimal hb-shape for machines that have libharfbuzz but not the
// hb-shape binary: the same --no-glyph-names output at font-units scale
// (gid=cluster[@xo,yo]+advance, clusters are character indices), so it feeds
// tools/hb_capture.sh and tools/hb_compare.sh as HB_SHAPE.
//
//   cc -O1 tools/hb_shape_min.c -o /tmp/hb-shape $(pkg-config --cflags --libs harfbuzz)
#include <hb.h>
#include <hb-ot.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int utf8_decode(const unsigned char* s, unsigned* out) {
    if (s[0] < 0x80) { *out = s[0]; return 1; }
    if ((s[0] & 0xE0) == 0xC0) { *out = ((s[0] & 0x1Fu) << 6) | (s[1] & 0x3Fu); return 2; }
    if ((s[0] & 0xF0) == 0xE0) { *out = ((s[0] & 0x0Fu) << 12) | ((s[1] & 0x3Fu) << 6) | (s[2] & 0x3Fu); return 3; }
    *out = ((s[0] & 0x07u) << 18) | ((s[1] & 0x3Fu) << 12) | ((s[2] & 0x3Fu) << 6) | (s[3] & 0x3Fu);
    return 4;
}

int main(int argc, char** argv) {
    if (argc >= 2 && strcmp(argv[1], "--version") == 0) {
        unsigned a, b, c;
        hb_version(&a, &b, &c);
        printf("hb-shape (hb_shape_min)\n Using HarfBuzz: %u.%u.%u\n", a, b, c);
        return 0;
    }
    if (argc < 3) return 2;
    const char *font_path = NULL, *text = NULL, *script = NULL, *dir = NULL, *lang = NULL, *feats = NULL, *vars = NULL;
    unsigned face_index = 0;
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (strncmp(a, "--face-index=", 13) == 0) face_index = (unsigned)atoi(a + 13);
        else if (strncmp(a, "--script=", 9) == 0) script = a + 9;
        else if (strncmp(a, "--direction=", 12) == 0) dir = a + 12;
        else if (strncmp(a, "--language=", 11) == 0) lang = a + 11;
        else if (strncmp(a, "--features=", 11) == 0) feats = a + 11;
        else if (strncmp(a, "--variations=", 13) == 0) vars = a + 13;
        else if (strncmp(a, "--", 2) == 0) continue;   // --font-size, --no-glyph-names, --bot: ignored
        else if (!font_path) font_path = a;
        else if (!text) text = a;
    }
    if (!font_path || !text) return 2;

    hb_blob_t* blob = hb_blob_create_from_file(font_path);
    hb_face_t* face = hb_face_create(blob, face_index);
    hb_font_t* font = hb_font_create(face);
    const unsigned upem = hb_face_get_upem(face);
    hb_font_set_scale(font, (int)upem, (int)upem);
    hb_ot_font_set_funcs(font);
    if (vars) {
        hb_variation_t v[16];
        unsigned n = 0;
        char* copy = strdup(vars);
        for (char* tok = strtok(copy, ","); tok && n < 16; tok = strtok(NULL, ",")) {
            char* eq = strchr(tok, '=');
            if (!eq) continue;
            *eq = 0;
            v[n].tag = hb_tag_from_string(tok, -1);
            v[n].value = (float)atof(eq + 1);
            ++n;
        }
        hb_font_set_variations(font, v, n);
        free(copy);
    }

    hb_buffer_t* buf = hb_buffer_create();
    const unsigned char* p = (const unsigned char*)text;
    unsigned cp, idx = 0;
    while (*p) {
        p += utf8_decode(p, &cp);
        hb_buffer_add(buf, cp, idx++);
    }
    hb_buffer_set_content_type(buf, HB_BUFFER_CONTENT_TYPE_UNICODE);
    if (script) hb_buffer_set_script(buf, hb_script_from_string(script, -1));
    if (dir) hb_buffer_set_direction(buf, hb_direction_from_string(dir, -1));
    if (lang) hb_buffer_set_language(buf, hb_language_from_string(lang, -1));
    hb_buffer_guess_segment_properties(buf);

    hb_feature_t f[32];
    unsigned nf = 0;
    if (feats) {
        char* copy = strdup(feats);
        for (char* tok = strtok(copy, ","); tok && nf < 32; tok = strtok(NULL, ","))
            if (hb_feature_from_string(tok, -1, &f[nf])) ++nf;
        free(copy);
    }
    hb_shape(font, buf, f, nf);

    unsigned n;
    const hb_glyph_info_t* gi = hb_buffer_get_glyph_infos(buf, &n);
    const hb_glyph_position_t* gp = hb_buffer_get_glyph_positions(buf, &n);
    printf("[");
    for (unsigned i = 0; i < n; ++i) {
        printf("%s%u=%u", i ? "|" : "", gi[i].codepoint, gi[i].cluster);
        if (gp[i].x_offset || gp[i].y_offset) printf("@%d,%d", gp[i].x_offset, gp[i].y_offset);
        printf("+%d", gp[i].x_advance);
    }
    printf("]\n");
    return 0;
}
