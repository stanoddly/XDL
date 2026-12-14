# Get the cap band of wrapped text

An app that lays out a label by its capitals and baseline, as CSS `text-box-edge: cap alphabetic` does, needs two rows of the surface `TTF_RenderText_*_Wrapped` returns: the top of the capitals on the first line and the last line's baseline. Stock SDL_ttf 3.2 gives neither:

- The renderer moves a line down when one of its glyphs rises above the ascent. Nothing public returns that offset, and the height from `TTF_GetStringSizeWrapped` grows the same way for a glyph above the ascent and for one below the descent.
- The ascent, descent and height are rounded separately, and the underline style can raise the height, so the height minus the descent is not the baseline. Cantarell at 18 px has ascent 18 and height 22.
- SDL_ttf has no cap height.

This patch adds `XDL_GetStringCapBandWrapped(font, text, length, wrap_width, &top, &bottom)` to `SDL3_ttf/XDL_ttf.h`. The band is half-open, `[top, bottom)`. `top` is the first line's cap-height edge, its baseline row minus the cap height, and `bottom` is the first row below the last line's baseline. For example, `"H"` in Cantarell at 18 px gives 5 and 18: the ascent is 18 and the cap height 13.

- It splits the lines with `GetWrappedLines` and finds the offsets of the first and last lines with `TTF_Size_Internal`, the calls the renderer makes, so the two cannot drift apart. The first line moves `top` and the last line moves `bottom`; a line between them changes neither.
- The cap height is `sCapHeight` from the OS/2 table, scaled and rounded up as the ascent is. It follows the CSS definition, so a feature such as `c2sc` set with `XDL_SetFontFeatures` does not change it. For a variable font, FreeType applies the `cpht` adjustment of the font's `MVAR` table, if it has one. The rounded metric can differ by 1 px from the hinted "H" the renderer draws.
- Without `sCapHeight`, in an OS/2 table older than version 2 or with the value 0, or for a font that cannot scale, such as a bitmap font, the cap height is the top of the font's own "H", unshaped. Fallback fonts are not searched, because each has its own ascent. Without "H", the cap height is the ascent. A failure to load "H" fails the call.
- It fails for a font with an outline or SDF rendering, which change where glyphs are drawn, for the vertical directions `TTF_DIRECTION_TTB` and `TTF_DIRECTION_BTT`, which have no line baseline, and for empty text. Text of only `\n` has a width and succeeds, as rendering it does.

## Depends on

`0002-char-spacing`: it adds `SDL3_ttf/XDL_ttf.h`.

## Testing

`tests/satellites/ttf-cap-band` compares `bottom` with the last row of ink on the surface `TTF_RenderText_Blended_Wrapped` returns for the same text, whose last line sits on the baseline without overshoot. It checks `top` against a value worked out by hand from the font's tables. All fonts are at 18 px.

- Cantarell, with `sCapHeight`: one line, three lines, a trailing `\n` that adds no line, lines wrapped at `wrap_width`, and "Ḕ" (U+1E14), which rises 3 px above the ascent, on the first line and on the last. Also that underline keeps the band, that `top` and `bottom` may be NULL, and that empty text, an outline, SDF rendering and a vertical direction fail and set both to 0.
- STIX Two Text, with a line gap of 250 of 1000 units: two lines.
- Padauk, whose OS/2 table is version 1: `top` is the first row of ink of "H".
- Noto Naskh Arabic, with `sCapHeight` 0 and no "H": the cap height is the ascent, also with Cantarell as a fallback font that has both.
