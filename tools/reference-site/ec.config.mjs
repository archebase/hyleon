// Expressive Code configuration for the reference manual.
//
// The manual has ~16,000 code blocks across 540 pages and the published Pages artifact
// (a hard 100 MiB limit) is dominated by repeated HTML. Every highlighted token carries
// two full inline custom properties (`<span style="--0:#d6deeb;--1:#403f53">` — about
// 38 bytes per token span, ~380k spans, ~14 MB across the site). The palette has only
// ~15 distinct colour pairs, so each pair is hoisted into one shared class with a stable
// name, and the span carries the short class name instead.
//
// The class rules live in `src/styles/code-tokens.css` next to the rest of the site CSS
// (imported through `customCss` in astro.config.mjs), so they are shipped once in the
// shared stylesheet instead of being inlined into every page. `scripts/lib/code-tokens.mjs`
// defines the class name and `scripts/generate-code-tokens.mjs` walks the docs with the
// same themes and contrast adjustment to write the rules; `check-content.mjs` keeps the
// stylesheet and the themes in sync.
//
// The copy button's `data-code` payload is stripped here too (see stripCopyPayload).
// Heading anchor icons are compacted separately in scripts/lib/compact-anchor-icons.mjs,
// because they are produced by Starlight's satteri hast pipeline after code rendering.
// The token class name is a single letter assigned by `compactTokenClassNames()`: at about
// 690k spans across the site, one byte of class name is ~0.7 MB of the published artifact.
import { defineEcConfig } from "@astrojs/starlight/expressive-code";
import { compactTokenClassNames, normalizeTokenStyle } from "./scripts/lib/code-tokens.mjs";

/**
 * Convert the inline `--0:...;--1:...` declarations on plain token spans into a class.
 * The class names are one letter each (`compactTokenClassNames()`), assigned in one pass
 * over every style of the page so the names match `src/styles/code-tokens.css`; see
 * `scripts/lib/code-tokens.mjs` for why the name length matters to the artifact budget.
 */
function compactSpans(node, names) {
  if (!node || typeof node !== "object") return;
  if (node.type === "element" && node.tagName === "span") {
    const props = node.properties || {};
    const classes = props.className;
    const style = props.style;
    if ((!classes || classes.length === 0) && typeof style === "string" && style.startsWith("--0:")) {
      const name = names.get(normalizeTokenStyle(style));
      if (name) props.className = [name];
      delete props.style;
    }
  }
  if (Array.isArray(node.children)) {
    for (const child of node.children) compactSpans(child, names);
  }
}

/** Collect every inline token style on the page so the compact name table can be built. */
function collectTokenStyles(node, styles) {
  if (!node || typeof node !== "object") return;
  if (node.type === "element" && node.tagName === "span") {
    const props = node.properties || {};
    const classes = props.className;
    const style = props.style;
    if ((!classes || classes.length === 0) && typeof style === "string" && style.startsWith("--0:")) {
      styles.add(normalizeTokenStyle(style));
    }
  }
  if (Array.isArray(node.children)) {
    for (const child of node.children) collectTokenStyles(child, styles);
  }
}

/**
 * Drop the copy button's `data-code` payload: it duplicates the full source of the block
 * (`\n` encoded as `\x7f`) next to the already-rendered `<pre><code>`, ~3.2 MB across the
 * site. The site's copy-button handler fills `data-code` from the code block text on
 * click (see the inline script in Footer.astro), so the copy action is unchanged.
 */
function stripCopyPayload(node) {
  if (!node || typeof node !== "object") return;
  if (node.type === "element" && node.tagName === "button" && node.properties?.dataCode) {
    delete node.properties.dataCode;
  }
  if (Array.isArray(node.children)) {
    for (const child of node.children) stripCopyPayload(child);
  }
}

export default defineEcConfig({
  plugins: [
    {
      name: "compact-token-styles",
      hooks: {
        postprocessRenderedBlock: ({ renderData }) => {
          // Two passes over the block AST: first collect every token style so each gets
          // the same one-letter class as the shared stylesheet, then replace the styles.
          const styles = new Set();
          collectTokenStyles(renderData.blockAst, styles);
          compactSpans(renderData.blockAst, compactTokenClassNames(styles));
          stripCopyPayload(renderData.blockAst);
          return renderData.blockAst;
        },
      },
    },
  ],
});
