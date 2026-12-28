// Sätteri hast plugin that removes the per-heading inline anchor-link SVG.
//
// Starlight wraps every heading as `<div class="sl-heading-wrapper"><h2>…</h2><a
// class="sl-anchor-link" href="#id"><span class="sl-anchor-icon"><svg>…</svg></span>…</a>`
// and the SVG path (~550 bytes) repeats on every heading — ~11,600 headings, ~6 MB of the
// built HTML. The icon is identical everywhere, so the plugin drops the `<svg>` and keeps
// the wrapper span; `custom.css` draws the same glyph with one shared CSS mask, the same
// technique the sidebar caret uses.
//
// The plugin only touches the rendered AST; the source Markdown and the `.mdx` files are
// unchanged. Heading ids, `href`, and the screen-reader label are left as Starlight emits
// them.
export function compactAnchorIcons() {
  return {
    name: "compact-anchor-icons",
    element: {
      filter: ["span"],
      visit(node, ctx) {
        const classes = node.properties?.className ?? node.properties?.class;
        const classList = Array.isArray(classes) ? classes : typeof classes === "string" ? classes.split(/\s+/) : [];
        if (!classList.includes("sl-anchor-icon")) return;
        if (!Array.isArray(node.children)) return;
        const svgIndex = node.children.findIndex(
          (child) => child.type === "element" && child.tagName === "svg",
        );
        if (svgIndex === -1) return;
        ctx.removeChildAt(node, svgIndex);
        ctx.setProperty(node, Array.isArray(classes) ? "className" : "class", [...classList, "has-icon"]);
      },
    },
  };
}
