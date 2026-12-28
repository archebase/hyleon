// Shared helpers for the compact syntax-highlighting token classes.
//
// Every highlighted token in a code block is rendered with an inline style declaring
// the two theme colours (`--0` for the dark theme, `--1` for the light theme). There are
// only ~15 distinct colour pairs in the two bundled themes, so ec.config.mjs replaces the
// style with a class whose name is derived from the style string. The class rules are
// stored in `src/styles/code-tokens.css` (shipped once in the shared stylesheet) and are
// kept in sync with the themes by `scripts/generate-code-tokens.mjs`.
import crypto from "node:crypto";

/**
 * Canonical form of a token style string: `--0:<color>;--1:<color>` in lower case.
 * Shiki returns theme colours upper-cased in some paths and the theme's `fg` fallback
 * lower-cased, so both sides normalise before hashing.
 */
export function normalizeTokenStyle(style) {
  return style
    .split(";")
    .map((part) => part.trim())
    .filter(Boolean)
    .map((part) => {
      const [name, ...rest] = part.split(":");
      return `${name.trim().toLowerCase()}:${rest.join(":").trim().toLowerCase()}`;
    })
    .join(";");
}

/**
 * Long class name used as the fallback past the compact alphabet: a hash of the
 * normalised style so two different styles never share a class.
 */
export function tokenClassName(style) {
  return "e" + crypto.createHash("sha1").update(normalizeTokenStyle(style)).digest("base64url").slice(0, 5);
}

/**
 * Compact class names for a set of token styles: a single letter for the first 52 distinct
 * styles (a–z, A–Z, 0–9), sorted by the normalised style string so the assignment is stable
 * across builds. The built HTML repeats the class name on every token span (about 690k
 * spans), and the published Pages artifact has a hard 100 MiB limit, so one letter instead
 * of the six-character hash saves ~3.3 MB. Falls back to `tokenClassName()` for anything
 * past the alphabet (the palette is far below 62 pairs).
 */
const TOKEN_CLASS_ALPHABET = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";

export function compactTokenClassNames(styles) {
  const names = new Map();
  let index = 0;
  for (const style of [...styles].map(normalizeTokenStyle).sort()) {
    names.set(style, index < TOKEN_CLASS_ALPHABET.length ? TOKEN_CLASS_ALPHABET[index] : tokenClassName(style));
    index += 1;
  }
  return names;
}
