/* Checks XDL_GetStringCapBandWrapped against the surfaces TTF_RenderText_Blended_Wrapped returns.
 * Usage: ttf-cap-band <Cantarell-VF.otf> <STIXTwoText-Regular.otf> <Padauk-Regular.ttf> <NotoNaskhArabic-VF.ttf> <LiberationMono-Regular.ttf> */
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

// The call fails and sets both rows to 0
static bool Fails(TTF_Font *font, const char *text)
{
    int top = -1;
    int bottom = -1;
    return !XDL_GetStringCapBandWrapped(font, text, 0, 0, &top, &bottom) && top == 0 && bottom == 0;
}

// The call fails for a font without a usable sCapHeight, with that error
static bool FailsWithoutCapHeight(TTF_Font *font, const char *text)
{
    SDL_ClearError();
    return Fails(font, text) && SDL_strcmp(SDL_GetError(), "The font has no cap height") == 0;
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
    if (argc != 6) {
        fprintf(stderr, "usage: ttf-cap-band <Cantarell-VF.otf> <STIXTwoText-Regular.otf> <Padauk-Regular.ttf> <NotoNaskhArabic-VF.ttf> <LiberationMono-Regular.ttf>\n");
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

        check(Fails(font, ""), "Cantarell: empty text fails and sets 0");
        check(XDL_GetStringCapBandWrapped(font, "H", 0, 0, NULL, NULL), "Cantarell: top and bottom may be NULL");

        check(TTF_SetFontOutline(font, 1), "TTF_SetFontOutline(1)");
        check(Fails(font, "H"), "Cantarell: an outline fails and sets 0");
        check(TTF_SetFontOutline(font, 0) && TTF_SetFontSDF(font, true), "TTF_SetFontSDF(true)");
        check(Fails(font, "H"), "Cantarell: SDF rendering fails and sets 0");
        check(TTF_SetFontSDF(font, false) && TTF_SetFontDirection(font, TTF_DIRECTION_TTB), "TTF_SetFontDirection(TTB)");
        check(Fails(font, "H"), "Cantarell: a vertical direction fails and sets 0");
        TTF_CloseFont(font);
    }

    // STIX Two Text: ascent 14 px, a line gap of 250 units, and sCapHeight 657 of 1000 units, 11.83 px at 18 px, rounded up to 12
    font = Open(argv[2]);
    if (font) {
        check(GetBand(font, "H\nH", 0).top == 14 - 12, "STIX Two Text: top is the ascent minus sCapHeight");
        CheckBottom(font, "H\nH", 0, "STIX Two Text: two lines with a line gap");
        TTF_CloseFont(font);
    }

    // Liberation Mono: an OS/2 table of version 3, ascent 15 px, and sCapHeight 1349 of 2048 units, 11.86 px at 18 px, rounded up to 12
    font = Open(argv[5]);
    if (font) {
        check(GetBand(font, "H", 0).top == 15 - 12, "Liberation Mono: an OS/2 table of version 3 gives sCapHeight");
        CheckBottom(font, "H", 0, "Liberation Mono: one line");
        TTF_CloseFont(font);
    }

    // Padauk: an OS/2 table of version 1, which has no sCapHeight, though the font has an "H"
    font = Open(argv[3]);
    if (font) {
        check(FailsWithoutCapHeight(font, "H"), "Padauk: an OS/2 table without sCapHeight fails and sets 0");
        TTF_CloseFont(font);
    }

    // Noto Naskh Arabic: sCapHeight 0 and no "H"
    font = Open(argv[4]);
    if (font) {
        check(FailsWithoutCapHeight(font, "\xD8\xA8"), "Noto Naskh Arabic: sCapHeight 0 fails and sets 0");

        // Cantarell as a fallback has sCapHeight and draws "H", but only the main font's cap height counts
        TTF_Font *fallback = Open(argv[1]);
        if (fallback) {
            check(TTF_AddFallbackFont(font, fallback), "TTF_AddFallbackFont");
            check(FailsWithoutCapHeight(font, "H"), "Noto Naskh Arabic: a fallback font with sCapHeight still fails");
        }
        TTF_CloseFont(font);
        TTF_CloseFont(fallback);
    }

    TTF_Quit();

    if (failures) {
        fprintf(stderr, "%d checks failed\n", failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
