/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* GLSL ES source into tokens. A raw scanner finds each token's place in the source; the preprocessor runs the
   directives and expands macros, and what it lets through is classified (which words are keywords depends on the
   version) into g->toks. Macro expansion works on a stack of tokens, g->exp: a use's arguments are expanded, put into
   its body, and the result scanned again with the macro turned off, each step on top of the last; the result is then
   moved down over the steps. A token never copies text: its view is a place in the source, or in g->synth for the
   few values the preprocessor makes (__LINE__, __VERSION__, defined's 0 and 1). */
#include "glslc/internal.h"
#include <stdio.h>
#include <string.h>

#define IF_LIVE    1u /* the group being read is compiled */
#define IF_TAKEN   2u /* a group of this #if was compiled */
#define IF_ELSE    4u /* its #else was seen */
#define IF_DEAD    8u /* the #if is inside a group left out */
#define MAX_PARAMS 64u

/* each byte's classes, one bit each */
enum { C_START = 1, C_IDENT = 2, C_DIGIT = 4, C_HEX = 8, C_SPACE = 16 };
#define C_LETTER (C_START | C_IDENT)
#define C_DEC    (C_IDENT | C_DIGIT | C_HEX)
#define C_HEXL   (C_LETTER | C_HEX)
static const unsigned char classes[256] = {
    ['_'] = C_LETTER, [' '] = C_SPACE, ['\t'] = C_SPACE, ['\r'] = C_SPACE, ['\v'] = C_SPACE, ['\f'] = C_SPACE,
    ['0'] = C_DEC,    ['1'] = C_DEC,   ['2'] = C_DEC,    ['3'] = C_DEC,    ['4'] = C_DEC,    ['5'] = C_DEC,
    ['6'] = C_DEC,    ['7'] = C_DEC,   ['8'] = C_DEC,    ['9'] = C_DEC,    ['a'] = C_HEXL,   ['b'] = C_HEXL,
    ['c'] = C_HEXL,   ['d'] = C_HEXL,  ['e'] = C_HEXL,   ['f'] = C_HEXL,   ['A'] = C_HEXL,   ['B'] = C_HEXL,
    ['C'] = C_HEXL,   ['D'] = C_HEXL,  ['E'] = C_HEXL,   ['F'] = C_HEXL,   ['g'] = C_LETTER, ['h'] = C_LETTER,
    ['i'] = C_LETTER, ['j'] = C_LETTER, ['k'] = C_LETTER, ['l'] = C_LETTER, ['m'] = C_LETTER, ['n'] = C_LETTER,
    ['o'] = C_LETTER, ['p'] = C_LETTER, ['q'] = C_LETTER, ['r'] = C_LETTER, ['s'] = C_LETTER, ['t'] = C_LETTER,
    ['u'] = C_LETTER, ['v'] = C_LETTER, ['w'] = C_LETTER, ['x'] = C_LETTER, ['y'] = C_LETTER, ['z'] = C_LETTER,
    ['G'] = C_LETTER, ['H'] = C_LETTER, ['I'] = C_LETTER, ['J'] = C_LETTER, ['K'] = C_LETTER, ['L'] = C_LETTER,
    ['M'] = C_LETTER, ['N'] = C_LETTER, ['O'] = C_LETTER, ['P'] = C_LETTER, ['Q'] = C_LETTER, ['R'] = C_LETTER,
    ['S'] = C_LETTER, ['T'] = C_LETTER, ['U'] = C_LETTER, ['V'] = C_LETTER, ['W'] = C_LETTER, ['X'] = C_LETTER,
    ['Y'] = C_LETTER, ['Z'] = C_LETTER};
static int ident_start(unsigned c) { return classes[c] & C_START; }
static int ident_char(unsigned c) { return classes[c] & C_IDENT; }
static int digit(unsigned c) { return classes[c] & C_DIGIT; }
static int hex_digit(unsigned c) { return classes[c] & C_HEX; }
/* byte i of the source, 0 past its end: the copy's padding (glslc_open) holds the bytes read ahead of it */
static unsigned at(const Glslc* g, uint32_t i) { return (unsigned char)g->src[i]; }
static int skipping(const Glslc* g) { return g->nifs && !(g->ifs[g->nifs - 1] & IF_LIVE); }
/* an identifier, named yet or not */
static int is_ident(uint32_t kind) { return kind == TK_IDENT || GLSLC_IS_NAME(kind); }

int glslc_parse_int(const char* text, uint32_t len, uint32_t* value) {
    uint64_t v = 0;
    uint32_t i = 0, base = 10;
    if (len >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        base = 16;
        i = 2;
    } else if (len >= 2 && text[0] == '0' && digit((unsigned char)text[1])) {
        base = 8;
        i = 1;
    }
    for (; i < len; i++) {
        unsigned c = (unsigned char)text[i];
        uint32_t d;
        if (c >= '0' && c <= '9') {
            d = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            d = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            d = c - 'A' + 10;
        } else {
            break; /* the u suffix */
        }
        v = v * base + d;
        if (v > 0xffffffffull) return 0;
    }
    *value = (uint32_t)v;
    return 1;
}

/* the length of a line continuation at i (a backslash ending its line), 0 when there is none */
static uint32_t continuation(const Glslc* g, uint32_t i) {
    if (at(g, i) != '\\') return 0;
    if (at(g, i + 1) == '\n') return 2;
    if (at(g, i + 1) == '\r' && at(g, i + 2) == '\n') return 3;
    return 0;
}

static uint32_t number(Glslc* g, uint32_t* pi) {
    uint32_t i = *pi, start = i;
    uint32_t kind = TK_INTCONST;
    if (at(g, i) == '0' && (at(g, i + 1) == 'x' || at(g, i + 1) == 'X')) {
        i += 2;
        if (!hex_digit(at(g, i)) && !skipping(g)) glslc_fail(g, start, "'0x' has no hexadecimal digits after it");
        while (hex_digit(at(g, i))) i++;
    } else {
        while (digit(at(g, i))) i++;
        if (at(g, i) == '.') {
            kind = TK_FLOATCONST;
            i++;
            while (digit(at(g, i))) i++;
        }
        if (at(g, i) == 'e' || at(g, i) == 'E') {
            uint32_t e = i + 1;
            if (at(g, e) == '+' || at(g, e) == '-') e++;
            if (!digit(at(g, e))) {
                if (!skipping(g))
                    glslc_fail(g, start, "the exponent of '%.*s' has no digits", (int)(e - start), g->src + start);
                *pi = e;
                return TK_JUNK;
            }
            kind = TK_FLOATCONST;
            i = e;
            while (digit(at(g, i))) i++;
        }
        if (kind == TK_INTCONST && at(g, start) == '0' && !skipping(g)) {
            for (uint32_t k = start; k < i; k++) {
                if (at(g, k) > '7')
                    glslc_fail(g, start, "'%.*s' starts with 0, so it is octal, and has the digit %c", (int)(i - start),
                               g->src + start, (int)at(g, k));
            }
        }
    }
    if (kind == TK_FLOATCONST && (at(g, i) == 'f' || at(g, i) == 'F')) {
        if (g->vi == GLSLC_V100 && g->desktop_version < 120 && !skipping(g))
            glslc_fail(g, start, "'%.*s': the suffix f needs GLSL ES 3.00 or later%s", (int)(i + 1 - start),
                       g->src + start, g->desktop ? ", or desktop GLSL 1.20" : "");
        i++;
    } else if (kind == TK_INTCONST && (at(g, i) == 'u' || at(g, i) == 'U')) {
        if (g->vi == GLSLC_V100 && !skipping(g))
            glslc_fail(g, start, "'%.*s': the suffix u needs GLSL ES 3.00 or later", (int)(i + 1 - start),
                       g->src + start);
        kind = TK_UINTCONST;
        i++;
    }
    if (ident_char(at(g, i))) {
        while (ident_char(at(g, i))) i++;
        if (!skipping(g)) glslc_fail(g, start, "'%.*s' is not a number", (int)(i - start), g->src + start);
        kind = TK_JUNK;
    }
    *pi = i;
    return kind;
}

/* the characters that are a token on their own, by their code */
static const unsigned char single[128] = {['('] = 1, [')'] = 1, ['['] = 1, [']'] = 1, ['{'] = 1, ['}'] = 1, ['.'] = 1,
                                          [','] = 1, [':'] = 1, [';'] = 1, ['?'] = 1, ['+'] = 1, ['-'] = 1, ['*'] = 1,
                                          ['/'] = 1, ['%'] = 1, ['<'] = 1, ['>'] = 1, ['!'] = 1, ['~'] = 1, ['&'] = 1,
                                          ['|'] = 1, ['^'] = 1, ['='] = 1, ['#'] = 1};

/* the punctuator at *pi, the longest GLSL ES has there: its kind is its characters (internal.h) */
static uint32_t punct(Glslc* g, uint32_t* pi) {
    uint32_t i = *pi;
    unsigned c = at(g, i), d = at(g, i + 1);
    uint32_t two = GLSLC_TK2(c, d);
    if ((two == TK_SHL || two == TK_SHR) && at(g, i + 2) == '=') {
        *pi = i + 3;
        return GLSLC_TK3(c, d, '=');
    }
    switch (two) {
        case TK_LE:
        case TK_GE:
        case TK_EQ:
        case TK_NE:
        case TK_ANDAND:
        case TK_OROR:
        case TK_XORXOR:
        case TK_SHL:
        case TK_SHR:
        case TK_INC:
        case TK_DEC:
        case TK_ADD_ASSIGN:
        case TK_SUB_ASSIGN:
        case TK_MUL_ASSIGN:
        case TK_DIV_ASSIGN:
        case TK_MOD_ASSIGN:
        case TK_AND_ASSIGN:
        case TK_XOR_ASSIGN:
        case TK_OR_ASSIGN:
        case TK_HASHHASH: *pi = i + 2; return two;
        default: break;
    }
    *pi = i + 1;
    if (c < 128 && single[c]) return c;
    if (!skipping(g)) {
        if (c == '\\')
            glslc_fail(g, i, "a backslash is only a line continuation at the end of a line, outside a token");
        if (c >= 0x21 && c < 0x7f) glslc_fail(g, i, "the character '%c' is not in GLSL ES's character set", (int)c);
        glslc_fail(g, i, "the byte 0x%02x is not in GLSL ES's character set", c);
    }
    return TK_JUNK;
}

/* where a // comment whose text starts at i ends: at its line's end (a line feed, or a carriage return with no line
   feed after it), which is left for the scanner; from 3.00 a backslash ending the line continues it on the next.
   memchr finds the line feed, and the carriage returns before it are looked at only there */
static uint32_t line_comment_end(const Glslc* g, uint32_t i) {
    for (;;) {
        const char* lf = (const char*)memchr(g->src + i, '\n', g->src_len - i);
        uint32_t end = lf ? (uint32_t)(lf - g->src) : g->src_len;
        const char* cr = (const char*)memchr(g->src + i, '\r', end - i);
        /* a carriage return before the line feed's own (\r\n) has none after it: the line ends there */
        if (cr && (uint32_t)(cr - g->src) + 1 < end) return (uint32_t)(cr - g->src);
        if (end >= g->src_len || g->vi == GLSLC_V100) return end;
        uint32_t back = cr ? end - 2 : end - 1; /* the backslash a continuation would have */
        if (back < i || back >= end || at(g, back) != '\\') return end;
        i = end + 1; /* continued: the comment goes on after the line feed */
    }
}

/* the star and slash that end a block comment whose text starts at i, NULL when the source has none */
static const char* block_comment_end(const Glslc* g, uint32_t i) {
    const char* p = g->src + i;
    const char* end = g->src + g->src_len;
    while (p < end && (p = (const char*)memchr(p, '*', (size_t)(end - p))) != NULL) {
        if (p[1] == '/' && p + 1 < end) return p;
        p++;
    }
    return NULL;
}

/* the next raw token at g->cur, with GLSLC_TF_BOL when it starts its line. With line_only, a token that starts a
   line is not read (TK_EOF, with GLSLC_TF_BOL): the directive that looks for its own line's end may be an #if that
   leaves out the next line, whose characters must not be looked at */
static void scan(Glslc* g, GlslcToken* t, int line_only) {
    uint32_t i = g->cur;
    uint8_t bol = g->bol;
    while (i < g->src_len) {
        unsigned c = at(g, i);
        if (c == '\n' || (c == '\r' && at(g, i + 1) != '\n')) { /* a carriage return alone ends a line too */
            i++;
            bol = 1;
            continue;
        }
        if (classes[c] & C_SPACE) { /* \r too: a line's end, the line feed after it, is handled above */
            i++;
            continue;
        }
        uint32_t cont = continuation(g, i);
        if (cont) {
            if (g->vi == GLSLC_V100 && !skipping(g))
                glslc_fail(g, i, "a line continuation (a backslash ending a line) needs GLSL ES 3.00 or later");
            i += cont;
            continue;
        }
        if (c == '/' && at(g, i + 1) == '/') {
            i = line_comment_end(g, i + 2);
            continue;
        }
        if (c == '/' && at(g, i + 1) == '*') {
            const char* end = block_comment_end(g, i + 2);
            if (!end) glslc_fail(g, i, "this comment has no */ before the end of the source");
            i = (uint32_t)(end - g->src) + 2;
            continue;
        }
        break;
    }
    t->text.pos = (uint16_t)i;
    t->site = (uint16_t)i;
    t->flags = bol ? GLSLC_TF_BOL : 0;
    t->pad = 0;
    if (i >= g->src_len || (line_only && bol)) {
        t->kind = TK_EOF;
        t->text.len = 0;
        g->cur = i;
        g->bol = bol;
        return;
    }
    uint32_t start = i;
    unsigned c = at(g, i);
    if (ident_start(c)) {
        while (ident_char(at(g, i))) i++;
        t->kind = TK_IDENT;
    } else if (digit(c) || (c == '.' && digit(at(g, i + 1)))) {
        t->kind = number(g, &i);
    } else {
        t->kind = punct(g, &i);
    }
    t->text.len = (uint16_t)(i - start);
    /* a continuation right after a name or number, before more of one, splices them in C: glslc does not */
    uint32_t cont = continuation(g, i);
    if (cont && (is_ident(t->kind) || t->kind == TK_INTCONST || t->kind == TK_FLOATCONST) &&
        ident_char(at(g, i + cont)) && !skipping(g))
        glslc_fail(g, i, "a line continuation inside a name or number is not supported by glslc");
    g->cur = i;
    g->bol = 0;
}

/* the next token of the directive's line; 0 at its end, where the token stays for the next scan */
static int line_next(Glslc* g, GlslcToken* t) {
    uint32_t cur = g->cur;
    uint8_t bol = g->bol;
    scan(g, t, 1);
    if (t->kind == TK_EOF || (t->flags & GLSLC_TF_BOL)) {
        g->cur = cur;
        g->bol = bol;
        return 0;
    }
    return 1;
}

static void skip_line(Glslc* g) {
    GlslcToken t;
    while (line_next(g, &t)) {}
}

static const char* text_of(const Glslc* g, const GlslcToken* t) { return glslc_token_text(g, t); }

static int token_is(const Glslc* g, const GlslcToken* t, const char* word) {
    size_t n = strlen(word);
    return t->text.len == n && !memcmp(text_of(g, t), word, n);
}

static uint32_t synth_add(Glslc* g, const char* text, uint32_t len, uint32_t site) {
    if (g->nsynth + len > SNX_GLSLC_MAX_SYNTH)
        glslc_fail(g, site, "the preprocessor's text (predefined macros, __LINE__'s numbers) needs more than %u bytes",
                   SNX_GLSLC_MAX_SYNTH);
    uint32_t pos = g->nsynth;
    memcpy(g->synth + pos, text, len);
    g->nsynth += len;
    return pos;
}

static GlslcToken synth_number(Glslc* g, uint32_t value, uint32_t site) {
    char text[16];
    int n = snprintf(text, sizeof text, "%u", value);
    GlslcToken t = {{0, 0}, TK_INTCONST, 0, GLSLC_TF_SYNTH, 0};
    t.text.pos = (uint16_t)synth_add(g, text, (uint32_t)n, site);
    t.text.len = (uint16_t)n;
    t.site = (uint16_t)site;
    return t;
}

static const char* macro_name(const Glslc* g, const GlslcMacro* m) { return g->src + m->name.pos; }

static void predefine(Glslc* g, uint32_t n, const char* text, uint32_t len);

/* the name of the text at view (in the synthesized text with synth), made the first time it is read */
static uint32_t intern(Glslc* g, GlslcView view, int synth, uint32_t site) {
    const char* text = (synth ? g->synth : g->src) + view.pos;
    uint32_t h = glslc_hash(text, view.len), bucket = h & (GLSLC_NAME_BUCKETS - 1u);
    for (uint32_t n = g->name_hash[bucket]; n; n = g->names[n].next) {
        const GlslcName* x = &g->names[n];
        const char* xt = ((x->flags & GLSLC_NAME_SYNTH) ? g->synth : g->src) + x->text.pos;
        if (x->text.len == view.len && !memcmp(xt, text, view.len)) return n;
    }
    if (g->nnames >= SNX_GLSLC_MAX_NAMES)
        glslc_fail(g, site, "the shader has more than the %u distinct names glslc takes, predefined macros' included",
                   SNX_GLSLC_MAX_NAMES - 1);
    uint32_t n = g->nnames++;
    GlslcName* x = &g->names[n];
    x->text = view;
    x->next = g->name_hash[bucket];
    x->macro = 0;
    /* its keyword, by the hash it has: found once a name, as it is made */
    const GlslcKeyword* k = glslc_find_keyword_hashed(text, view.len, h);
    x->keyword = k ? (uint16_t)(k - glslc_keywords + 1) : GLSLC_NAME_PLAIN;
    x->sym = 0;
    x->builtin_fn = 0;
    x->builtin_var = 0;
    x->flags = synth ? GLSLC_NAME_SYNTH : 0;
    g->name_hash[bucket] = (uint16_t)n;
    if (!synth) predefine(g, n, text, view.len);
    return n;
}

/* t's name, kept in t for the next asker */
static uint32_t name_of(Glslc* g, GlslcToken* t) {
    if (!GLSLC_IS_NAME(t->kind))
        t->kind = GLSLC_TK_NAME | intern(g, t->text, (t->flags & GLSLC_TF_SYNTH) != 0, t->site);
    return GLSLC_NAME_OF(t->kind);
}


/* the macro identifier t names now, 0 for none */
static uint32_t macro_of(Glslc* g, GlslcToken* t) { return is_ident(t->kind) ? g->names[name_of(g, t)].macro : 0; }

/* a macro for name (g->names), which names it from now on */
static uint32_t new_macro(Glslc* g, uint32_t name_id, GlslcView name, uint8_t flags, uint32_t site) {
    if (g->nmacros >= SNX_GLSLC_MAX_MACROS)
        glslc_fail(g, site,
                   "the shader defines more than the %u macros glslc takes (the predefined ones it reads count)",
                   SNX_GLSLC_MAX_MACROS - 1);
    uint32_t m = g->nmacros++;
    GlslcMacro* mc = &g->macros[m];
    mc->name = name;
    mc->flags = flags;
    mc->first = (uint16_t)g->nmtoks;
    mc->count = 0;
    mc->params = 0;
    mc->pad = 0;
    g->names[name_id].macro = (uint16_t)m;
    return m;
}

static void mtok_push(Glslc* g, const GlslcToken* t) {
    if (g->nmtoks >= SNX_GLSLC_MAX_MACRO_TOKENS)
        glslc_fail(g, t->site, "the macros' parameters and bodies have more than the %u tokens glslc takes",
                   SNX_GLSLC_MAX_MACRO_TOKENS);
    g->mtoks[g->nmtoks++] = *t;
}

/* The predefined macros, made as a shader first reads one's name, which every macro lookup interns: GL_ES,
   __VERSION__, __LINE__, __FILE__, GL_FRAGMENT_PRECISION_HIGH and each extension's name. value is the synthesized
   text's "0" or "1" (glslc_lex puts them first), or -1 for __VERSION__ and __LINE__, which glslc makes as they are
   used */
static const struct {
    const char* name;
    uint8_t len;
    int8_t value;
    uint8_t flags;
} predefined[] = {
    {"GL_ES", 5, 1, 0},     {"__VERSION__", 11, -1, GLSLC_MF_VERSION}, {"__LINE__", 8, -1, GLSLC_MF_LINE},
    {"__FILE__", 8, 0, 0}, {"GL_FRAGMENT_PRECISION_HIGH", 26, 1, 0},
};

/* name n, of text, made a predefined macro where it is one */
static void predefine(Glslc* g, uint32_t n, const char* text, uint32_t len) {
    int value = -2;
    uint8_t flags = 0;
    if (len < 5 || !((text[0] == 'G' && text[1] == 'L' && text[2] == '_') || (text[0] == '_' && text[1] == '_')))
        return;
    for (uint32_t i = 0; i < sizeof predefined / sizeof predefined[0] && value == -2; i++)
        if (predefined[i].len == len && !memcmp(predefined[i].name, text, len))
            value = predefined[i].value, flags = predefined[i].flags;
    for (uint32_t e = 0; e < glslc_extension_count && value == -2; e++)
        if (glslc_extensions[e].len == len && !memcmp(glslc_extensions[e].name, text, len)) value = 1;
    if (value == -2) return;
    if (g->desktop_version && text[0] == 'G') return; /* GL_ES and GL_FRAGMENT_PRECISION_HIGH are GLSL ES's */
    uint32_t m = new_macro(g, n, g->names[n].text, (uint8_t)(flags | GLSLC_MF_PREDEFINED), 0);
    if (value >= 0) {
        GlslcToken t = {{0, 1}, TK_INTCONST, 0, GLSLC_TF_SYNTH, 0};
        t.text.pos = (uint16_t)value; /* g->synth starts with "01" */
        mtok_push(g, &t);
        g->macros[m].count = 1;
    }
}

static void exp_push(Glslc* g, const GlslcToken* t) {
    if (g->nexp >= SNX_GLSLC_MAX_EXPANSION)
        glslc_fail(g, g->exp_site, "a macro use expands to more than the %u tokens glslc takes, with its arguments",
                   SNX_GLSLC_MAX_EXPANSION);
    g->exp[g->nexp++] = *t;
}

static int is_active(const Glslc* g, uint32_t m) {
    for (uint32_t i = 0; i < g->nactive; i++) {
        if (g->active[i] == m) return 1;
    }
    return 0;
}

static uint32_t rescan(Glslc* g, uint32_t lo, uint32_t hi, uint32_t site);

/* Expands macro m, used at exp[i] with its arguments (if it takes some) up to exp[*end); the result is left at the
   top of exp, from the index returned */
static uint32_t expand_one(Glslc* g, uint32_t m, uint32_t i, uint32_t args_end, uint32_t site) {
    const GlslcMacro* mc = &g->macros[m];
    if (mc->flags & GLSLC_MF_LINE) {
        uint32_t line, column, at_ = g->nexp;
        glslc_locate(g, site, &line, &column);
        GlslcToken t = synth_number(g, line, site);
        exp_push(g, &t);
        return at_;
    }
    if (mc->flags & GLSLC_MF_VERSION) {
        uint32_t at_ = g->nexp;
        GlslcToken t = synth_number(g, g->desktop_version ? g->desktop_version : g->version, site);
        exp_push(g, &t);
        return at_;
    }
    uint32_t arg_lo[MAX_PARAMS], arg_hi[MAX_PARAMS], nargs = 0;
    if (mc->flags & GLSLC_MF_FUNCTION) {
        /* exp[i + 1] is '(' and exp[args_end - 1] its ')' */
        uint32_t depth = 0, start = i + 2;
        for (uint32_t k = i + 2; k < args_end; k++) {
            uint32_t kind = g->exp[k].kind;
            int last = k == args_end - 1;
            if (kind == TK_LPAREN) depth++;
            if (kind == TK_RPAREN && !last) depth--;
            if ((kind == TK_COMMA && depth == 0) || last) {
                if (nargs == MAX_PARAMS)
                    glslc_fail(g, g->exp[k].site, "a macro use has more than %u arguments", MAX_PARAMS);
                arg_lo[nargs] = start;
                arg_hi[nargs] = k;
                nargs++;
                start = k + 1;
            }
        }
        if (mc->params == 0 && nargs == 1 && arg_lo[0] == arg_hi[0]) nargs = 0;
        if (nargs != mc->params) {
            glslc_fail(g, g->exp[i].site, "the macro %.*s takes %u argument%s, and is given %u", (int)mc->name.len,
                       macro_name(g, mc), mc->params, mc->params == 1 ? "" : "s", nargs);
        }
    }
    /* each argument expanded, as C does before putting it in the body */
    uint32_t exp_lo[MAX_PARAMS], exp_hi[MAX_PARAMS];
    for (uint32_t a = 0; a < nargs; a++) {
        exp_lo[a] = rescan(g, arg_lo[a], arg_hi[a], site);
        exp_hi[a] = g->nexp;
    }
    uint32_t sub = g->nexp;
    for (uint32_t b = mc->params; b < mc->count; b++) {
        const GlslcToken* t = &g->mtoks[mc->first + b];
        uint32_t p = mc->params;
        if (is_ident(t->kind)) {
            for (p = 0; p < mc->params; p++) {
                const GlslcToken* name = &g->mtoks[mc->first + p];
                if (name->text.len == t->text.len && !memcmp(text_of(g, name), text_of(g, t), t->text.len)) break;
            }
        }
        if (p < mc->params) {
            for (uint32_t k = exp_lo[p]; k < exp_hi[p]; k++) {
                GlslcToken copy = g->exp[k];
                exp_push(g, &copy);
            }
        } else {
            exp_push(g, t);
        }
    }
    if (g->nactive >= SNX_GLSLC_MAX_MACRO_DEPTH)
        glslc_fail(g, site, "macros expand inside each other more than %u deep", SNX_GLSLC_MAX_MACRO_DEPTH);
    g->active[g->nactive++] = (uint16_t)m;
    uint32_t result = rescan(g, sub, g->nexp, site);
    g->nactive--;
    return result;
}

static uint32_t rescan(Glslc* g, uint32_t lo, uint32_t hi, uint32_t site) {
    uint32_t out = g->nexp, w = out;
    for (uint32_t i = lo; i < hi;) {
        GlslcToken* t = &g->exp[i];
        uint32_t m = macro_of(g, t);
        if (!m || is_active(g, m)) {
            GlslcToken copy = *t;
            g->nexp = w;
            exp_push(g, &copy);
            w++;
            i++;
            continue;
        }
        uint32_t end = i + 1;
        if (g->macros[m].flags & GLSLC_MF_FUNCTION) {
            if (i + 1 >= hi || g->exp[i + 1].kind != TK_LPAREN) {
                GlslcToken copy = *t;
                g->nexp = w;
                exp_push(g, &copy);
                w++;
                i++;
                continue;
            }
            uint32_t depth = 0;
            for (end = i + 1; end < hi; end++) {
                if (g->exp[end].kind == TK_LPAREN) depth++;
                if (g->exp[end].kind == TK_RPAREN && --depth == 0) break;
            }
            if (end >= hi)
                glslc_fail(g, t->site, "the macro use %.*s( has no ) in what it can take arguments from",
                           (int)t->text.len, text_of(g, t));
            end++;
        }
        g->nexp = w;
        uint32_t result = expand_one(g, m, i, end, site);
        uint32_t n = g->nexp - result;
        memmove(&g->exp[w], &g->exp[result], n * sizeof(GlslcToken));
        w += n;
        g->nexp = w;
        i = end;
    }
    g->nexp = w;
    return out;
}

/* token t let through the preprocessor: a name's kind its keyword's where the version has it, and the token's kind
   into g->kinds, its text, site and flags into g->toks */
static void put(Glslc* g, GlslcToken* t) {
    uint32_t kind = t->kind;
    if (is_ident(kind)) {
        const GlslcName* x = &g->names[name_of(g, t)];
        kind = t->kind;
        if (x->keyword != GLSLC_NAME_PLAIN) {
            const GlslcKeyword* k = &glslc_keywords[x->keyword - 1];
            uint32_t vm = 1u << g->vi;
            if ((k->kw & vm) || (k->ext && g->ext[k->ext] != GLSLC_BEHAVIOR_DISABLE))
                kind = k->kind;
            else if (k->res & vm)
                kind = TK_RESERVED;
        }
    } else if (kind == TK_HASH || kind == TK_HASHHASH) {
        glslc_fail(g, t->site, "'%.*s' is only a directive at the start of a line", (int)t->text.len, text_of(g, t));
    }
    if (g->ntoks < SNX_GLSLC_MAX_TOKENS) {
        GlslcPlace* p = &g->toks[g->ntoks];
        p->text = t->text;
        p->site = t->site;
        p->flags = (uint8_t)(t->flags & ~GLSLC_TF_BOL);
        p->pad = 0;
        g->kinds[g->ntoks] = kind;
    } else if (g->ntoks == SNX_GLSLC_MAX_TOKENS) {
        g->overflow_site = t->site;
    }
    g->ntoks++;
}

static void settle_version(Glslc* g, uint32_t site) {
    if (g->seen_any) return;
    g->seen_any = 1;
    if (g->stage == SNX_GLSLC_COMPUTE && g->vi < GLSLC_V310) {
        glslc_fail(g, site, "a compute shader needs #version 310 es or later, and this one is GLSL ES %u%s", g->version,
                   g->vi == GLSLC_V100 ? "" : " es");
    }
}

/* the source's macro use at use, with its arguments read from the source, expanded into the tokens */
static void expand_source(Glslc* g, const GlslcToken* use, uint32_t m) {
    g->nexp = 0;
    g->exp_site = use->site;
    exp_push(g, use);
    if (g->macros[m].flags & GLSLC_MF_FUNCTION) {
        uint32_t cur = g->cur;
        uint8_t bol = g->bol;
        GlslcToken t;
        scan(g, &t, 0);
        if (t.kind != TK_LPAREN) {
            g->cur = cur;
            g->bol = bol;
            GlslcToken u = *use;
            put(g, &u);
            return;
        }
        exp_push(g, &t);
        for (uint32_t depth = 1; depth;) {
            scan(g, &t, 0);
            if (t.kind == TK_EOF)
                glslc_fail(g, use->site, "the macro use %.*s( has no ) before the end of the source",
                           (int)use->text.len, text_of(g, use));
            if (t.kind == TK_HASH && (t.flags & GLSLC_TF_BOL))
                glslc_fail(g, t.site, "a directive inside the arguments of macro %.*s", (int)use->text.len,
                           text_of(g, use));
            if (t.kind == TK_LPAREN) depth++;
            if (t.kind == TK_RPAREN) depth--;
            exp_push(g, &t);
        }
    }
    uint32_t result = rescan(g, 0, g->nexp, use->site);
    for (uint32_t i = result; i < g->nexp; i++) {
        GlslcToken t = g->exp[i];
        t.site = use->site;
        put(g, &t);
    }
    g->nexp = 0;
}

/* #if's expression */
typedef struct {
    uint32_t i, end;
} PpCursor;

static int64_t pp_binary(Glslc* g, PpCursor* c, int level, int live);

static const GlslcToken* pp_peek(const Glslc* g, const PpCursor* c) { return c->i < c->end ? &g->exp[c->i] : NULL; }

static int64_t pp_unary(Glslc* g, PpCursor* c, int live, uint32_t site) {
    const GlslcToken* t = pp_peek(g, c);
    if (!t) glslc_fail(g, site, "this #if expression ends where it needs a value");
    if (++g->depth > SNX_GLSLC_MAX_DEPTH)
        glslc_fail(g, t->site, "this #if expression nests more than %u deep", SNX_GLSLC_MAX_DEPTH);
    c->i++;
    int64_t v = 0;
    switch (is_ident(t->kind) ? (uint32_t)TK_IDENT : t->kind) {
        case TK_PLUS: v = pp_unary(g, c, live, site); break;
        case TK_MINUS: v = -pp_unary(g, c, live, site); break;
        case TK_TILDE: v = ~pp_unary(g, c, live, site); break;
        case TK_BANG: v = !pp_unary(g, c, live, site); break;
        case TK_LPAREN: {
            v = pp_binary(g, c, 0, live);
            const GlslcToken* r = pp_peek(g, c);
            if (!r || r->kind != TK_RPAREN) glslc_fail(g, t->site, "this ( of the #if expression has no )");
            c->i++;
            break;
        }
        case TK_INTCONST:
        case TK_UINTCONST: {
            uint32_t u;
            if (!glslc_parse_int(text_of(g, t), t->text.len, &u))
                glslc_fail(g, t->site, "'%.*s' does not fit in 32 bits", (int)t->text.len, text_of(g, t));
            v = u;
            break;
        }
        case TK_IDENT:
            if (live) {
                glslc_fail(g, t->site,
                           "'%.*s' is not a defined macro: a #if in GLSL ES takes defined macros and numbers only",
                           (int)t->text.len, text_of(g, t));
            }
            break;
        default: glslc_fail(g, t->site, "'%.*s' cannot be in a #if expression", (int)t->text.len, text_of(g, t));
    }
    g->depth--;
    return v;
}

static int pp_level(uint32_t kind) {
    switch (kind) {
        case TK_OROR: return 0;
        case TK_ANDAND: return 1;
        case TK_BAR: return 2;
        case TK_CARET: return 3;
        case TK_AMP: return 4;
        case TK_EQ:
        case TK_NE: return 5;
        case TK_LT:
        case TK_GT:
        case TK_LE:
        case TK_GE: return 6;
        case TK_SHL:
        case TK_SHR: return 7;
        case TK_PLUS:
        case TK_MINUS: return 8;
        case TK_STAR:
        case TK_SLASH:
        case TK_PERCENT: return 9;
        default: return -1;
    }
}

static int64_t pp_binary(Glslc* g, PpCursor* c, int level, int live) {
    uint32_t site = c->i < c->end ? g->exp[c->i].site : (c->end ? g->exp[c->end - 1].site : 0);
    if (level > 9) return pp_unary(g, c, live, site);
    int64_t l = pp_binary(g, c, level + 1, live);
    for (;;) {
        const GlslcToken* t = pp_peek(g, c);
        if (!t || pp_level(t->kind) != level) return l;
        c->i++;
        int right_live = live;
        if (t->kind == TK_OROR) right_live = live && !l;
        if (t->kind == TK_ANDAND) right_live = live && l;
        int64_t r = pp_binary(g, c, level + 1, right_live);
        switch (t->kind) {
            case TK_OROR: l = l || r; break;
            case TK_ANDAND: l = l && r; break;
            case TK_BAR: l |= r; break;
            case TK_CARET: l ^= r; break;
            case TK_AMP: l &= r; break;
            case TK_EQ: l = l == r; break;
            case TK_NE: l = l != r; break;
            case TK_LT: l = l < r; break;
            case TK_GT: l = l > r; break;
            case TK_LE: l = l <= r; break;
            case TK_GE: l = l >= r; break;
            case TK_SHL:
            case TK_SHR:
                if (r < 0 || r > 31) {
                    if (live) glslc_fail(g, t->site, "a #if shift by %lld: it takes 0 to 31", (long long)r);
                    l = 0;
                } else {
                    l = t->kind == TK_SHL ? (int64_t)((uint64_t)l << r) : l >> r;
                }
                break;
            case TK_PLUS: l += r; break;
            case TK_MINUS: l -= r; break;
            case TK_STAR: l *= r; break;
            default:
                if (r == 0) {
                    if (live) glslc_fail(g, t->site, "a #if expression divides by zero");
                    l = 0;
                } else {
                    l = t->kind == TK_SLASH ? l / r : l % r;
                }
        }
        /* the arithmetic of a 32-bit int, as the compiler's own constants */
        l = (int64_t)(int32_t)(uint32_t)(uint64_t)l;
    }
}

static int if_expression(Glslc* g, const GlslcToken* directive) {
    g->nexp = 0;
    g->exp_site = directive->site;
    GlslcToken t;
    while (line_next(g, &t)) {
        if (is_ident(t.kind) && token_is(g, &t, "defined")) {
            GlslcToken n, r;
            int paren = 0;
            if (!line_next(g, &n)) glslc_fail(g, t.site, "'defined' needs a macro name after it");
            if (n.kind == TK_LPAREN) {
                paren = 1;
                if (!line_next(g, &n)) glslc_fail(g, t.site, "'defined(' needs a macro name after it");
            }
            if (!is_ident(n.kind))
                glslc_fail(g, n.site, "'defined' takes a macro name, not '%.*s'", (int)n.text.len, text_of(g, &n));
            if (paren && (!line_next(g, &r) || r.kind != TK_RPAREN))
                glslc_fail(g, t.site, "'defined(%.*s' has no )", (int)n.text.len, text_of(g, &n));
            GlslcToken v = {{0, 1}, TK_INTCONST, 0, GLSLC_TF_SYNTH, 0};
            v.text.pos = macro_of(g, &n) ? 1 : 0; /* g->synth starts with "01" */
            v.site = t.site;
            exp_push(g, &v);
            continue;
        }
        exp_push(g, &t);
    }
    if (g->nexp == 0)
        glslc_fail(g, directive->site, "#%.*s needs an expression", (int)directive->text.len, text_of(g, directive));
    PpCursor c;
    c.i = rescan(g, 0, g->nexp, directive->site);
    c.end = g->nexp;
    if (c.i == c.end) glslc_fail(g, directive->site, "this #if expression is empty once its macros are expanded");
    int64_t v = pp_binary(g, &c, 0, 1);
    if (c.i != c.end)
        glslc_fail(g, g->exp[c.i].site, "'%.*s' is left over at the end of the #if expression",
                   (int)g->exp[c.i].text.len, text_of(g, &g->exp[c.i]));
    g->nexp = 0;
    return v != 0;
}

static void push_if(Glslc* g, const GlslcToken* hash, uint32_t flags) {
    if (g->nifs >= SNX_GLSLC_MAX_IF_DEPTH)
        glslc_fail(g, hash->site, "#if, #ifdef and #ifndef nest more than %u deep", SNX_GLSLC_MAX_IF_DEPTH);
    g->ifs[g->nifs++] = flags | ((uint32_t)hash->site << 8);
}

static void no_more(Glslc* g, const GlslcToken* name) {
    GlslcToken t;
    if (line_next(g, &t))
        glslc_fail(g, t.site, "'%.*s' is left over at the end of the #%.*s line", (int)t.text.len, text_of(g, &t),
                   (int)name->text.len, text_of(g, name));
}

static int has_double_underscore(const char* text, uint32_t len) {
    for (uint32_t i = 0; i + 1 < len; i++) {
        if (text[i] == '_' && text[i + 1] == '_') return 1;
    }
    return 0;
}

static void directive_define(Glslc* g, const GlslcToken* hash) {
    GlslcToken name, t;
    if (!line_next(g, &name) || !is_ident(name.kind)) glslc_fail(g, hash->site, "#define needs a macro name");
    const char* text = text_of(g, &name);
    if (name.text.len >= 3 && !memcmp(text, "GL_", 3))
        glslc_fail(g, name.site, "'%.*s': macro names starting with GL_ are reserved", (int)name.text.len, text);
    if (token_is(g, &name, "defined")) glslc_fail(g, name.site, "'defined' cannot be a macro's name");
    uint32_t old = macro_of(g, &name);
    if (old && (g->macros[old].flags & GLSLC_MF_PREDEFINED))
        glslc_fail(g, name.site, "'%.*s' is a predefined macro, which cannot be defined again", (int)name.text.len,
                   text);
    if (has_double_underscore(text, name.text.len)) { /* reserved: an error in 1.00, a warning from 3.00 */
        if (g->vi == GLSLC_V100)
            glslc_fail(g, name.site, "'%.*s': GLSL ES 1.00 reserves names with two underscores in a row",
                       (int)name.text.len, text);
        glslc_warn(g, name.site, "'%.*s': names with two underscores in a row are reserved", (int)name.text.len, text);
    }
    uint32_t first = g->nmtoks, params = 0;
    uint8_t flags = 0;
    int have = line_next(g, &t);
    if (have && t.kind == TK_LPAREN && t.text.pos == name.text.pos + name.text.len) {
        flags |= GLSLC_MF_FUNCTION;
        if (!line_next(g, &t))
            glslc_fail(g, name.site, "the parameters of macro %.*s have no )", (int)name.text.len, text);
        while (t.kind != TK_RPAREN) {
            if (!is_ident(t.kind))
                glslc_fail(g, t.site, "'%.*s' is not a macro parameter's name", (int)t.text.len, text_of(g, &t));
            for (uint32_t p = 0; p < params; p++) {
                const GlslcToken* q = &g->mtoks[first + p];
                if (q->text.len == t.text.len && !memcmp(text_of(g, q), text_of(g, &t), t.text.len))
                    glslc_fail(g, t.site, "macro %.*s has two parameters named %.*s", (int)name.text.len, text,
                               (int)t.text.len, text_of(g, &t));
            }
            if (params == MAX_PARAMS)
                glslc_fail(g, t.site, "macro %.*s has more than the %u parameters glslc takes", (int)name.text.len,
                           text, MAX_PARAMS);
            mtok_push(g, &t);
            params++;
            if (!line_next(g, &t))
                glslc_fail(g, name.site, "the parameters of macro %.*s have no )", (int)name.text.len, text);
            if (t.kind == TK_RPAREN) break;
            if (t.kind != TK_COMMA || !line_next(g, &t))
                glslc_fail(g, t.site, "the parameters of macro %.*s take ',' or ')' here, not '%.*s'",
                           (int)name.text.len, text, (int)t.text.len, text_of(g, &t));
        }
        have = line_next(g, &t);
    }
    while (have) {
        if (t.kind == TK_HASHHASH) glslc_fail(g, t.site, "token pasting (##) is not in GLSL ES");
        if (t.kind == TK_HASH) glslc_fail(g, t.site, "the # operator (stringizing) is not in GLSL ES");
        mtok_push(g, &t);
        have = line_next(g, &t);
    }
    uint32_t count = g->nmtoks - first;
    if (old) {
        const GlslcMacro* m = &g->macros[old];
        int same = m->count == count && m->params == params && (m->flags & GLSLC_MF_FUNCTION) == flags;
        for (uint32_t k = 0; same && k < count; k++) {
            const GlslcToken* a = &g->mtoks[m->first + k];
            const GlslcToken* b = &g->mtoks[first + k];
            same =
                a->kind == b->kind && a->text.len == b->text.len && !memcmp(text_of(g, a), text_of(g, b), a->text.len);
        }
        if (!same)
            glslc_fail(g, name.site, "macro %.*s is defined again with another body: #undef it first",
                       (int)name.text.len, text);
        g->nmtoks = first; /* the same definition again changes nothing */
        return;
    }
    uint32_t m = new_macro(g, GLSLC_NAME_OF(name.kind), name.text, flags, name.site);
    g->macros[m].first = (uint16_t)first;
    g->macros[m].count = (uint16_t)count;
    g->macros[m].params = (uint8_t)params;
}

static void directive_undef(Glslc* g, const GlslcToken* hash, const GlslcToken* directive) {
    GlslcToken name;
    if (!line_next(g, &name) || !is_ident(name.kind)) glslc_fail(g, hash->site, "#undef needs a macro name");
    no_more(g, directive);
    const char* text = text_of(g, &name);
    if (name.text.len >= 3 && !memcmp(text, "GL_", 3))
        glslc_fail(g, name.site, "'%.*s': macro names starting with GL_ are reserved", (int)name.text.len, text);
    uint32_t m = macro_of(g, &name);
    if (m && (g->macros[m].flags & GLSLC_MF_PREDEFINED))
        glslc_fail(g, name.site, "'%.*s' is a predefined macro, which cannot be undefined", (int)name.text.len, text);
    if (m) {
        g->macros[m].flags |= GLSLC_MF_DEAD;
        g->names[GLSLC_NAME_OF(name.kind)].macro = 0;
    }
}

static void directive_version(Glslc* g, const GlslcToken* hash) {
    GlslcToken n, p;
    if (g->seen_any) glslc_fail(g, hash->site, "#version must come before anything but comments and white space");
    if (!line_next(g, &n) || n.kind != TK_INTCONST)
        glslc_fail(g, hash->site, "#version needs a number: 100, 300 es, 310 es or 320 es%s",
                   g->desktop ? ", or desktop GLSL's 110, 120 or 330" : "");
    uint32_t v = 0;
    if (!glslc_parse_int(text_of(g, &n), n.text.len, &v)) v = 0xffffffffu;
    int profile = line_next(g, &p);
    int es = profile && is_ident(p.kind) && token_is(g, &p, "es");
    int core = profile && g->desktop && is_ident(p.kind) && token_is(g, &p, "core");
    if (profile && !es && !core)
        glslc_fail(g, p.site, "'#version %u %.*s': GLSL ES's profile is es%s", v, (int)p.text.len, text_of(g, &p),
                   g->desktop ? ", and desktop GLSL's that glslc takes is core" : "");
    if (profile) {
        GlslcToken x;
        if (line_next(g, &x))
            glslc_fail(g, x.site, "'%.*s' is left over at the end of the #version line", (int)x.text.len,
                       text_of(g, &x));
    }
    g->desktop_version = 0;
    if (g->desktop && (v == 110 || v == 120 || v == 330)) {
        if (es || (core && v != 330))
            glslc_fail(g, p.site, "#version %u takes %s", v, v == 330 ? "core or no profile" : "no profile");
        g->desktop_version = (uint16_t)v;
        v = v == 330 ? 300 : 100;
        es = v == 300;
    } else if (core && (v == 100 || v == 300 || v == 310 || v == 320)) {
        glslc_fail(g, p.site, "#version %u is GLSL ES, whose profile is es: core is desktop GLSL's", v);
    }
    switch (v) {
        case 100:
            if (es) glslc_fail(g, p.site, "#version 100 takes no profile: es is for 300 and later");
            g->vi = GLSLC_V100;
            break;
        case 300:
        case 310:
        case 320:
            if (!es && !g->bare_es_version)
                glslc_fail(g, n.site,
                           "#version %u without es is desktop GLSL, which glslc does not compile: GLSL ES is "
                           "'#version %u es'",
                           v, v);
            g->vi = v == 300 ? GLSLC_V300 : v == 310 ? GLSLC_V310 : GLSLC_V320;
            break;
        default:
            glslc_fail(g, n.site,
                       "#version %.*s is not a GLSL ES version: glslc compiles 100, 300 es, 310 es and 320 es"
                       "%s",
                       (int)n.text.len, text_of(g, &n),
                       g->desktop ? ", and desktop GLSL's 110, 120 and 330 (core)" : "");
    }
    g->version = (uint16_t)v;
    g->explicit_version = 1;
    settle_version(g, hash->site);
}

static void directive_extension(Glslc* g, const GlslcToken* hash, const GlslcToken* directive) {
    GlslcToken name, colon, behavior;
    if (!line_next(g, &name) || !is_ident(name.kind))
        glslc_fail(g, hash->site, "#extension needs a name: #extension name : behavior");
    if (!line_next(g, &colon) || colon.kind != TK_COLON || !line_next(g, &behavior) || !is_ident(behavior.kind))
        glslc_fail(g, name.site, "#extension %.*s needs ': behavior' after it (require, enable, warn or disable)",
                   (int)name.text.len, text_of(g, &name));
    no_more(g, directive);
    uint8_t b;
    if (token_is(g, &behavior, "require")) {
        b = GLSLC_BEHAVIOR_REQUIRE;
    } else if (token_is(g, &behavior, "enable")) {
        b = GLSLC_BEHAVIOR_ENABLE;
    } else if (token_is(g, &behavior, "warn")) {
        b = GLSLC_BEHAVIOR_WARN;
    } else if (token_is(g, &behavior, "disable")) {
        b = GLSLC_BEHAVIOR_DISABLE;
    } else {
        glslc_fail(g, behavior.site, "'%.*s' is not an #extension behavior: require, enable, warn or disable",
                   (int)behavior.text.len, text_of(g, &behavior));
        return;
    }
    if (token_is(g, &name, "all")) {
        if (b == GLSLC_BEHAVIOR_REQUIRE || b == GLSLC_BEHAVIOR_ENABLE)
            glslc_fail(g, behavior.site, "#extension all takes warn or disable, not %.*s", (int)behavior.text.len,
                       text_of(g, &behavior));
        for (uint32_t e = 1; e < GLSLC_EXT_COUNT; e++) g->ext[e] = b;
        return;
    }
    for (uint32_t e = 0; e < glslc_extension_count; e++) {
        const GlslcExtension* x = &glslc_extensions[e];
        if (name.text.len == x->len && !memcmp(text_of(g, &name), x->name, x->len) && (x->vmask & (1u << g->vi))) {
            g->ext[x->feature] = b;
            return;
        }
    }
    if (b == GLSLC_BEHAVIOR_REQUIRE)
        glslc_fail(g, name.site, "the extension %.*s is not one glslc supports", (int)name.text.len, text_of(g, &name));
    if (b != GLSLC_BEHAVIOR_DISABLE)
        glslc_warn(g, name.site, "the extension %.*s is not one glslc supports: nothing it adds is compiled",
                   (int)name.text.len, text_of(g, &name));
}

static void directive_line(Glslc* g, const GlslcToken* hash, const GlslcToken* directive) {
    GlslcToken n, s;
    uint32_t line = 0, source = 0;
    if (!line_next(g, &n) || n.kind != TK_INTCONST || !glslc_parse_int(text_of(g, &n), n.text.len, &line))
        glslc_fail(g, hash->site, "#line needs a line number");
    if (line_next(g, &s) && (s.kind != TK_INTCONST || !glslc_parse_int(text_of(g, &s), s.text.len, &source)))
        glslc_fail(g, s.site, "#line takes a source string number after the line, not '%.*s'", (int)s.text.len,
                   text_of(g, &s));
    no_more(g, directive);
    if (g->nmarks >= SNX_GLSLC_MAX_LINE_MARKS)
        glslc_fail(g, hash->site, "the shader has more than the %u #line directives glslc takes",
                   SNX_GLSLC_MAX_LINE_MARKS);
    uint32_t pos = g->cur;
    while (pos < g->src_len && g->src[pos] != '\n' && g->src[pos] != '\r') pos++;
    if (pos < g->src_len && g->src[pos] == '\r') pos++;
    if (pos < g->src_len && g->src[pos] == '\n') pos++;
    g->marks[g->nmarks].pos = (uint16_t)pos;
    g->marks[g->nmarks].line = line;
    g->nmarks++;
}

static void directive_pragma(Glslc* g) {
    GlslcToken a, b, c, d, e;
    if (line_next(g, &a) && token_is(g, &a, "STDGL") && line_next(g, &b) && token_is(g, &b, "invariant") &&
        line_next(g, &c) && c.kind == TK_LPAREN && line_next(g, &d) && token_is(g, &d, "all") && line_next(g, &e) &&
        e.kind == TK_RPAREN) {
        g->invariant_all = 1;
    }
    skip_line(g); /* the other pragmas change nothing glslc writes, as GLSL ES asks of unknown ones */
}

static void directive(Glslc* g, const GlslcToken* hash) {
    GlslcToken name;
    if (!line_next(g, &name)) {
        if (!skipping(g)) settle_version(g, hash->site);
        return; /* # alone on its line */
    }
    int dead = skipping(g);
    if (is_ident(name.kind) &&
        (token_is(g, &name, "if") || token_is(g, &name, "ifdef") || token_is(g, &name, "ifndef"))) {
        if (dead) {
            skip_line(g);
            push_if(g, hash, IF_DEAD);
            return;
        }
        settle_version(g, hash->site);
        int v;
        if (token_is(g, &name, "if")) {
            v = if_expression(g, &name);
        } else {
            GlslcToken m;
            if (!line_next(g, &m) || !is_ident(m.kind))
                glslc_fail(g, hash->site, "#%.*s needs a macro name", (int)name.text.len, text_of(g, &name));
            no_more(g, &name);
            v = macro_of(g, &m) != 0;
            if (token_is(g, &name, "ifndef")) v = !v;
        }
        push_if(g, hash, v ? IF_LIVE | IF_TAKEN : 0);
        return;
    }
    if (is_ident(name.kind) && (token_is(g, &name, "elif") || token_is(g, &name, "else"))) {
        int is_else = token_is(g, &name, "else");
        if (!g->nifs) glslc_fail(g, hash->site, "#%.*s without #if", (int)name.text.len, text_of(g, &name));
        uint32_t* top = &g->ifs[g->nifs - 1];
        if (*top & IF_ELSE) glslc_fail(g, hash->site, "#%.*s after #else", (int)name.text.len, text_of(g, &name));
        if ((*top & IF_DEAD) || (*top & IF_TAKEN)) {
            skip_line(g);
            *top &= ~IF_LIVE;
        } else if (is_else) {
            no_more(g, &name);
            *top |= IF_LIVE | IF_TAKEN;
        } else if (if_expression(g, &name)) {
            *top |= IF_LIVE | IF_TAKEN;
        }
        if (is_else) *top |= IF_ELSE;
        return;
    }
    if (is_ident(name.kind) && token_is(g, &name, "endif")) {
        if (!g->nifs) glslc_fail(g, hash->site, "#endif without #if");
        if (!dead) no_more(g, &name);
        skip_line(g);
        g->nifs--;
        return;
    }
    if (dead) {
        skip_line(g);
        return;
    }
    if (is_ident(name.kind) && token_is(g, &name, "version")) {
        directive_version(g, hash);
        return;
    }
    settle_version(g, hash->site);
    if (!is_ident(name.kind)) {
        glslc_fail(g, name.site, "'#%.*s' is not a directive", (int)name.text.len, text_of(g, &name));
    } else if (token_is(g, &name, "define")) {
        directive_define(g, hash);
    } else if (token_is(g, &name, "undef")) {
        directive_undef(g, hash, &name);
    } else if (token_is(g, &name, "extension")) {
        directive_extension(g, hash, &name);
    } else if (token_is(g, &name, "line")) {
        directive_line(g, hash, &name);
    } else if (token_is(g, &name, "pragma")) {
        directive_pragma(g);
    } else if (token_is(g, &name, "error")) {
        uint32_t start = name.text.pos + name.text.len, end = start;
        while (end < g->src_len && g->src[end] != '\n' && g->src[end] != '\r') end++;
        while (start < end && (g->src[start] == ' ' || g->src[start] == '\t')) start++;
        while (end > start && (g->src[end - 1] == ' ' || g->src[end - 1] == '\t' || g->src[end - 1] == '\r')) end--;
        glslc_fail(g, hash->site, "#error %.*s", (int)(end - start), g->src + start);
    } else {
        glslc_fail(g, name.site, "'#%.*s' is not a directive", (int)name.text.len, text_of(g, &name));
    }
}

void glslc_lex(Glslc* g) {
    synth_add(g, "01", 2, 0); /* defined's values */
    for (;;) {
        GlslcToken t;
        scan(g, &t, 0);
        if (t.kind == TK_EOF) break;
        if (t.kind == TK_HASH && (t.flags & GLSLC_TF_BOL)) {
            directive(g, &t);
            continue;
        }
        if (skipping(g)) continue;
        settle_version(g, t.site);
        g->seen_code = 1;
        if (is_ident(t.kind)) {
            uint32_t m = macro_of(g, &t);
            if (m) {
                expand_source(g, &t, m);
                continue;
            }
        }
        put(g, &t);
    }
    if (g->nifs) {
        uint32_t site = g->ifs[g->nifs - 1] >> 8;
        glslc_fail(g, site, "this #if has no #endif before the end of the source");
    }
    settle_version(g, g->src_len);
    GlslcToken end = {{0, 0}, TK_EOF, 0, 0, 0};
    end.text.pos = (uint16_t)g->src_len;
    end.site = (uint16_t)g->src_len;
    put(g, &end);
    /* the kinds a look past the end reads */
    for (uint32_t i = 0; i < GLSLC_KIND_PAD && g->ntoks <= SNX_GLSLC_MAX_TOKENS; i++) g->kinds[g->ntoks + i] = TK_EOF;
    if (g->ntoks > SNX_GLSLC_MAX_TOKENS)
        glslc_fail(g, g->overflow_site, "the shader has %u tokens after preprocessing, more than the %u glslc takes",
                   g->ntoks, SNX_GLSLC_MAX_TOKENS);
}
