/* Checks XDL_GetStringCapBandWrapped against the surfaces TTF_RenderText_Blended_Wrapped returns.
 * Usage: ttf-cap-band <Cantarell-VF.otf> <STIXTwoText-Regular.otf> <Padauk-Regular.ttf> <NotoNaskhArabic-VF.ttf> */
#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <SDL3_ttf/XDL_ttf.h>
#include <stdio.h>

static int failures = 0;

static void check(bool condition, const char *what)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

typedef struct Band {
    int top;
    int bottom;
} Band;

static Band GetBand(TTF_Font *font, const char *text, int wrap_width)
{
    Band band = { -1, -1 };
    if (!XDL_GetStringCapBandWrapped(font, text, 0, wrap_width, &band.top, &band.bottom)) {
        fprintf(stderr, "XDL_GetStringCapBandWrapped(\"%s\"): %s\n", text, SDL_GetError());
        ++failures;
    }
    return band;
}

// The first row with ink and the row after the last one
static Band GetInk(TTF_Font *font, const char *text, int wrap_width)
{
    Band ink = { -1, -1 };
    SDL_Color white = { 255, 255, 255, 255 };
    SDL_Surface *surface = TTF_RenderText_Blended_Wrapped(font, text, 0, white, wrap_width);
    if (!surface) {
        fprintf(stderr, "TTF_RenderText_Blended_Wrapped(\"%s\"): %s\n", text, SDL_GetError());
        ++failures;
        return ink;
    }

    for (int y = 0; y < surface->h; ++y) {
        const Uint32 *row = (const Uint32 *)((const Uint8 *)surface->pixels + y * surface->pitch);
        for (int x = 0; x < surface->w; ++x) {
            if (row[x] >> 24) {
                if (ink.top < 0) {
                    ink.top = y;
                }
                ink.bottom = y + 1;
                break;
            }
        }
    }
    SDL_DestroySurface(surface);
    return ink;
}

// The last line's glyphs sit on the baseline without overshoot, so their ink ends where the band does
static void CheckBottom(TTF_Font *font, const char *text, int wrap_width, const char *what)
{
    check(GetBand(font, text, wrap_width).bottom == GetInk(font, text, wrap_width).bottom, what);
}

static TTF_Font *Open(const char *path)
{
    TTF_Font *font = TTF_OpenFont(path, 18.0f);
    if (!font) {
        fprintf(stderr, "TTF_OpenFont(\"%s\"): %s\n", path, SDL_GetError());
        ++failures;
    }
    return font;
}

int main(int argc, char **argv)
{
    if (argc != 5) {
        fprintf(stderr, "usage: ttf-cap-band <Cantarell-VF.otf> <STIXTwoText-Regular.otf> <Padauk-Regular.ttf> <NotoNaskhArabic-VF.ttf>\n");
        return 2;
    }
    if (!TTF_Init()) {
        fprintf(stderr, "TTF_Init: %s\n", SDL_GetError());
        return 1;
    }

    // Cantarell: ascent 18 px, sCapHeight 694 of 1000 units, 12.49 px at 18 px, rounded up to 13. U+1E14 (E with macron and grave) rises 3 px above the ascent.
    TTF_Font *font = Open(argv[1]);
    if (font) {
        const char *risen = "\xE1\xB8\x94";
        Band one = GetBand(font, "H", 0);
        check(one.top == 18 - 13, "Cantarell: top is the ascent minus sCapHeight");
        CheckBottom(font, "H", 0, "Cantarell: one line");
        CheckBottom(font, "H\nH\nH", 0, "Cantarell: three lines");
        check(GetBand(font, "H\nH\nH", 0).top == one.top, "Cantarell: more lines keep the top");

        Band trailing = GetBand(font, "H\n", 0);
        check(trailing.top == one.top && trailing.bottom == one.bottom, "Cantarell: a trailing newline adds no line");

        int wrap_width = 0;
        check(TTF_GetStringSize(font, "HHH", 0, &wrap_width, NULL), "TTF_GetStringSize(\"HHH\")");
        Band wrapped = GetBand(font, "HHH HHH", wrap_width);
        check(wrapped.bottom == one.bottom + TTF_GetFontLineSkip(font), "Cantarell: wrapping at wrap_width adds a line");
        CheckBottom(font, "HHH HHH", wrap_width, "Cantarell: wrapped lines");

        char text[32];
        SDL_snprintf(text, sizeof(text), "%s\nH", risen);
        Band first_risen = GetBand(font, text, 0);
        check(first_risen.top == one.top + 3, "Cantarell: a glyph above the ascent moves the first line down");
        CheckBottom(font, text, 0, "Cantarell: a glyph above the ascent on the first line");
        SDL_snprintf(text, sizeof(text), "H\n%s", risen);
        Band last_risen = GetBand(font, text, 0);
        check(last_risen.top == one.top, "Cantarell: a glyph above the ascent on the last line keeps the top");
        check(last_risen.bottom == GetBand(font, "H\nH", 0).bottom + 3, "Cantarell: a glyph above the ascent moves the last line down");
        CheckBottom(font, text, 0, "Cantarell: a glyph above the ascent on the last line");

        Band plain = GetBand(font, "H\nH", 0);
        TTF_SetFontStyle(font, TTF_STYLE_UNDERLINE);
        Band underlined = GetBand(font, "H\nH", 0);
        TTF_SetFontStyle(font, TTF_STYLE_NORMAL);
        check(underlined.top == plain.top && underlined.bottom == plain.bottom, "Cantarell: underline keeps the band");

        int top = -1;
        int bottom = -1;
        check(!XDL_GetStringCapBandWrapped(font, "", 0, 0, &top, &bottom) && top == 0 && bottom == 0, "Cantarell: empty text fails and sets 0");
        check(XDL_GetStringCapBandWrapped(font, "H", 0, 0, NULL, NULL), "Cantarell: top and bottom may be NULL");

        check(TTF_SetFontOutline(font, 1), "TTF_SetFontOutline(1)");
        top = bottom = -1;
        check(!XDL_GetStringCapBandWrapped(font, "H", 0, 0, &top, &bottom) && top == 0 && bottom == 0, "Cantarell: an outline fails and sets 0");
        check(TTF_SetFontOutline(font, 0) && TTF_SetFontSDF(font, true), "TTF_SetFontSDF(true)");
        top = bottom = -1;
        check(!XDL_GetStringCapBandWrapped(font, "H", 0, 0, &top, &bottom) && top == 0 && bottom == 0, "Cantarell: SDF rendering fails and sets 0");
        check(TTF_SetFontSDF(font, false) && TTF_SetFontDirection(font, TTF_DIRECTION_TTB), "TTF_SetFontDirection(TTB)");
        top = bottom = -1;
        check(!XDL_GetStringCapBandWrapped(font, "H", 0, 0, &top, &bottom) && top == 0 && bottom == 0, "Cantarell: a vertical direction fails and sets 0");
        TTF_CloseFont(font);
    }

    // STIX Two Text: ascent 14 px, a line gap of 250 units, and sCapHeight 657 of 1000 units, 11.83 px at 18 px, rounded up to 12
    font = Open(argv[2]);
    if (font) {
        check(GetBand(font, "H\nH", 0).top == 14 - 12, "STIX Two Text: top is the ascent minus sCapHeight");
        CheckBottom(font, "H\nH", 0, "STIX Two Text: two lines with a line gap");
        TTF_CloseFont(font);
    }

    // Padauk: an OS/2 table of version 1, which has no sCapHeight, so the top is the top of "H"
    font = Open(argv[3]);
    if (font) {
        check(GetBand(font, "H", 0).top == GetInk(font, "H", 0).top, "Padauk: top is the top of H");
        CheckBottom(font, "H\nH", 0, "Padauk: two lines");
        TTF_CloseFont(font);
    }

    // Noto Naskh Arabic: sCapHeight 0 and no "H", so the cap height is the ascent and the top is the first line's top
    font = Open(argv[4]);
    if (font) {
        const char *beh = "\xD8\xA8";
        Band band = GetBand(font, beh, 0);
        check(band.top == 0, "Noto Naskh Arabic: without sCapHeight and H, top is the line's top");
        check(band.bottom == TTF_GetFontAscent(font), "Noto Naskh Arabic: bottom is the baseline");

        // Cantarell as a fallback draws "H", but has its own ascent, so the cap height stays the main font's ascent
        TTF_Font *fallback = Open(argv[1]);
        if (fallback) {
            check(TTF_AddFallbackFont(font, fallback), "TTF_AddFallbackFont");
            Band with_fallback = GetBand(font, beh, 0);
            check(with_fallback.top == band.top && with_fallback.bottom == band.bottom, "Noto Naskh Arabic: a fallback font with sCapHeight and H changes nothing");
            TTF_CloseFont(font);
            TTF_CloseFont(fallback);
        } else {
            TTF_CloseFont(font);
        }
    }

    TTF_Quit();

    if (failures) {
        fprintf(stderr, "%d checks failed\n", failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
